// AMD FSR 3.1 upscaling at the game's temporal upscale pass (fsrUpscale.h), included by dlss.cpp,
// which owns the pass detection, the depth pairs and the pass constants' layout (dlss.h).

namespace {

class FsrPassStats {
public:
	inline static uint64_t                                                   evaluations = 0;
	inline static std::array<uint64_t, static_cast<size_t>(Fallback::Count)> fallbacks {};
	inline static int64_t                                                    print_ns = 0;

	// One "FSR 10s:" line every 10 s.
	static void Summary() {
		const auto now = NowNs();
		if (print_ns == 0) {
			print_ns = now;
			return;
		}
		if (now - print_ns < 10'000'000'000LL) {
			return;
		}
		print_ns = now;
		std::string text;
		for (size_t i = 0; i < fallbacks.size(); i++) {
			if (fallbacks[i] != 0) {
				text += " " + std::string(FALLBACK_NAMES[i]) + "=" + std::to_string(fallbacks[i]);
			}
		}
		const auto last = Fsr::Upscaler::Last();
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR 10s: upscaler %s, evaluations %llu (%ux%u -> %ux%u, jitter %.3f %.3f px) | game pass kept:%s\n",
		    last.created ? "on" : "not created", static_cast<unsigned long long>(evaluations), last.render_width,
		    last.render_height, last.output_width, last.output_height, last.jitter_px[0], last.jitter_px[1],
		    text.empty() ? " none" : text));
		evaluations = 0;
		fallbacks   = {};
	}

	static bool Fail(Fallback reason) {
		fallbacks[static_cast<size_t>(reason)]++;
		Summary();
		return false;
	}
};

FrameGen::ImageInput FsrInput(const Image& image, VkImageLayout layout) {
	FrameGen::ImageInput in;
	in.image  = static_cast<VkImage>(image.backing.image);
	in.format = static_cast<VkFormat>(image.backing.format);
	in.layout = layout;
	in.width  = image.info.extent.width;
	in.height = image.info.extent.height;
	in.usage  = static_cast<uint32_t>(static_cast<VkImageUsageFlags>(image.backing.usage));
	in.flags  = static_cast<uint32_t>(static_cast<VkImageCreateFlags>(image.backing.flags));
	return in;
}

} // namespace

bool RenderExecutor::TryFsrUpscale(CommandBuffer& buffer, PreparedBindings& pixel, ImageId output) {
	if (!Fsr::UpscaleRequested() || pixel.runtime == nullptr || !*pixel.runtime) {
		return false;
	}
	if (pixel.runtime->program->shader_hash != Get().pass_hash) {
		return false;
	}
#if !KYTY_FFX
	(void)buffer;
	(void)output;
	return FsrPassStats::Fail(Fallback::NotBuiltIn);
#else
	if (pixel.images.size() < 2 || !output || pixel.buffer_sources.empty() ||
	    pixel.buffer_sources[0].address == 0 || pixel.buffer_sources[0].size < 56) {
		return FsrPassStats::Fail(Fallback::Bindings);
	}
	// The pass constants (dlss.h): current jitter (UV), output size, input size, frame counter, motion vectors used.
	const auto*       cb = reinterpret_cast<const uint32_t*>(pixel.buffer_sources[0].address);
	Fsr::UpscaleInput in;
	std::memcpy(in.jitter_uv, cb, sizeof(in.jitter_uv));
	const uint32_t out_w = cb[4];
	const uint32_t out_h = cb[5];
	in.render_width      = cb[6];
	in.render_height     = cb[7];
	in.frame             = cb[11];
	if (cb[13] == 0) {
		return FsrPassStats::Fail(Fallback::NoMotionVectors);
	}
	auto&      cache    = m_context.GetTextureCache();
	const auto mv_id    = pixel.images[0].image_id;
	const auto color_id = pixel.images[1].image_id;
	const auto depth_id = UpscalerDepthFor(mv_id);
	if (!depth_id || cache.m_slot_images.try_get(depth_id) == nullptr) {
		return FsrPassStats::Fail(Fallback::NoDepth);
	}
	auto&      mv     = cache.GetImage(mv_id);
	auto&      color  = cache.GetImage(color_id);
	auto&      depth  = cache.GetImage(depth_id);
	auto&      out    = cache.GetImage(output);
	const auto covers = [](const Image& image, uint32_t w, uint32_t h) {
		return image.info.extent.width >= w && image.info.extent.height >= h && image.backing.image != nullptr &&
		       image.info.samples == 1;
	};
	if (!covers(mv, in.render_width, in.render_height) || !covers(color, in.render_width, in.render_height) ||
	    !covers(depth, in.render_width, in.render_height) || !depth.info.IsDepth() ||
	    out.info.extent.width != out_w || out.info.extent.height != out_h || !covers(out, out_w, out_h) ||
	    !(out.backing.usage & vk::ImageUsageFlagBits::eStorage) || in.render_width > out_w ||
	    in.render_height > out_h) {
		return FsrPassStats::Fail(Fallback::Sizes);
	}

	buffer.EndRendering();
	const auto cmd = buffer.Handle();
	mv.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {}, cmd);
	color.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {}, cmd);
	depth.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {}, cmd);
	out.Transit(vk::ImageLayout::eGeneral,
	            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite, {}, cmd);
	in.motion            = FsrInput(mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	in.color             = FsrInput(color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	in.depth             = FsrInput(depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	in.output            = FsrInput(out, VK_IMAGE_LAYOUT_GENERAL);
	auto&      scheduler = m_context.GetCommandScheduler();
	const bool done      = Fsr::Upscaler::Upscale(static_cast<VkCommandBuffer>(cmd), in,
	                                              [&scheduler](Common::UniqueFunction<void>&& operation) {
                                                 scheduler.DeferOperation(std::move(operation));
                                             });
	// FSR's dispatches bind their own pipelines and descriptor sets.
	buffer.ForgetBoundState();
	if (!done) {
		return FsrPassStats::Fail(Fallback::EvaluateFailed);
	}
	out.NoteContentWrite();
	cache.CommitGpuWrite(out);
	FsrPassStats::evaluations++;
	FsrPassStats::Summary();
	return true;
#endif
}
