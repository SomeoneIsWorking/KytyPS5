#include "graphics/host_gpu/renderer/fsrUpscale.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxCamera.h"
#include "graphics/host_gpu/renderer/ffxDevice.h"
#include "graphics/host_gpu/renderer/ffxDeviceFunctions.h"
#include "graphics/host_gpu/renderer/fsrUpscaleSwitch.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>

#if KYTY_FFX
#include <ffx_upscale.h>
#endif

namespace Libs::Graphics::Fsr {

#if !KYTY_FFX

bool Upscaler::Upscale(VkCommandBuffer, const UpscaleInput&, const Defer&) {
	return false;
}
void Upscaler::Release(const Defer&) {}
UpscaleReport Upscaler::Last() {
	return {};
}

#else

namespace {

inline constexpr size_t SLOT_COUNT = 4;

// One context for one output size: the game runs the pass at more than one output size around level
// changes, and each context keeps its own history.
struct Slot {
	ffxContext context      = nullptr;
	uint32_t   output_width = 0, output_height = 0;
	bool       hdr          = false;
	uint32_t   last_frame   = 0;
	int64_t    last_ns      = 0;
	uint64_t   last_use     = 0;
};

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

bool IsFloatFormat(VkFormat format) {
	switch (format) {
		case VK_FORMAT_R16G16B16A16_SFLOAT:
		case VK_FORMAT_R32G32B32A32_SFLOAT:
		case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
		case VK_FORMAT_R16G16B16_SFLOAT: return true;
		default: return false;
	}
}

// Render thread only.
class UpscaleState {
public:
	inline static std::array<Slot, SLOT_COUNT> slots {};
	inline static uint64_t                     use_counter         = 0;
	inline static bool                         failed              = false; // the game's pass runs from now on
	inline static uint32_t                     descriptor_failures = 0;
	inline static uint32_t                     jitter_reports      = 0;
	// The depth copy FSR reads.
	inline static VkImage        depth        = VK_NULL_HANDLE;
	inline static VkDeviceMemory depth_memory = VK_NULL_HANDLE;
	inline static uint32_t       depth_width = 0, depth_height = 0;
	inline static UpscaleReport  report;

	// The depth copy at least this size; a replaced image is freed once the commands using it completed.
	static bool PrepareDepth(uint32_t width, uint32_t height, const Defer& defer) {
		if (depth != VK_NULL_HANDLE && depth_width >= width && depth_height >= height) {
			return true;
		}
		const uint32_t image_width  = std::max(width, depth_width);
		const uint32_t image_height = std::max(height, depth_height);
		RetireDepth(defer);
		if (!Ffx::Device::CreateImage(VK_FORMAT_R32_SFLOAT, image_width, image_height, depth, depth_memory)) {
			depth = VK_NULL_HANDLE;
			Log::WriteToConsoleAndLog(
			    fmt::sprintf("FSR: cannot create the %ux%u depth copy\n", image_width, image_height));
			return false;
		}
		depth_width  = image_width;
		depth_height = image_height;
		return true;
	}

	static void RetireDepth(const Defer& defer) {
		if (depth != VK_NULL_HANDLE) {
			defer([device = Ffx::Device::Handle(), image = depth, memory = depth_memory]() {
				VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyImage(device, image, nullptr);
				VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, memory, nullptr);
			});
		}
		depth       = VK_NULL_HANDLE;
		depth_width = depth_height = 0;
	}

	static void Retire(Slot& slot, const Defer& defer) {
		if (slot.context != nullptr) {
			defer([context = slot.context]() mutable { (void)ffxDestroyContext(&context, nullptr); });
		}
		slot = Slot {};
	}

	static void Fail(const std::string& reason) {
		failed = true;
		UpscaleSwitch::Refuse();
		Log::WriteToConsoleAndLog(fmt::sprintf("FSR: %s: the game's pass runs from now on\n", reason));
	}

	// The slot for this output size; its context takes any render size up to the output size.
	static Slot* PrepareSlot(const UpscaleInput& in, bool hdr, const Defer& defer) {
		for (auto& candidate: slots) {
			if (candidate.context != nullptr && candidate.output_width == in.output.width &&
			    candidate.output_height == in.output.height && candidate.hdr == hdr) {
				return &candidate;
			}
		}
		// An empty slot, else the one used longest ago.
		Slot* slot = slots.data();
		for (auto& candidate: slots) {
			if (candidate.context == nullptr || (slot->context != nullptr && candidate.last_use < slot->last_use)) {
				slot = &candidate;
			}
		}
		const uint32_t max_width  = in.output.width;
		const uint32_t max_height = in.output.height;
		Retire(*slot, defer);
		const auto&                 options = Config::GetFsrOptions();
		const Ffx::Backend          backend;
		ffxCreateContextDescUpscale create {};
		create.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		create.header.pNext   = const_cast<ffxApiHeader*>(&backend.backend.header);
		create.flags          = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
		               FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION | (hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
		               (options.depth_inverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u);
		create.maxRenderSize  = {max_width, max_height};
		create.maxUpscaleSize = {in.output.width, in.output.height};
		create.fpMessage      = &Ffx::Message;
		const uint32_t failures_before = Ffx::DeviceFunctions::DescriptorFailures();
		ffxContext     context         = nullptr;
		auto           result          = ffxCreateContext(&context, &create.header, nullptr);
		if (result == FFX_API_RETURN_OK && Ffx::DeviceFunctions::DescriptorFailures() != failures_before) {
			// Created without all of its descriptor sets: its dispatches would hang the GPU.
			(void)ffxDestroyContext(&context, nullptr);
			result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
		}
		if (result != FFX_API_RETURN_OK) {
			Fail(fmt::sprintf("upscaler context creation failed (%u) for %ux%u -> %ux%u", static_cast<unsigned>(result),
			                  max_width, max_height, in.output.width, in.output.height));
			return nullptr;
		}
		descriptor_failures     = Ffx::DeviceFunctions::DescriptorFailures();
		slot->context           = context;
		slot->output_width      = in.output.width;
		slot->output_height     = in.output.height;
		slot->hdr               = hdr;
		// The provider's own version (the API header's is FFX_UPSCALER_VERSION).
		uint64_t                version_count = 1;
		uint64_t                version_id    = 0;
		const char*             version_name  = nullptr;
		ffxQueryDescGetVersions versions {};
		versions.header.type    = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		versions.device         = const_cast<VkDeviceContext*>(&backend.backend.deviceContext);
		versions.outputCount    = &version_count;
		versions.versionIds     = &version_id;
		versions.versionNames   = &version_name;
		if (ffxQuery(nullptr, &versions.header) != FFX_API_RETURN_OK || version_name == nullptr) {
			version_name = "?";
		}
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR: upscaler %s created, render up to %ux%u -> %ux%u, colour format %d%s, output format %d, depth "
		    "inverted %d, jitter sign %+.0f, sharpness %.2f; FSR descriptor sets %u\n",
		    version_name, max_width, max_height, in.output.width, in.output.height, static_cast<int>(in.color.format),
		    hdr ? " (HDR)" : "", static_cast<int>(in.output.format), options.depth_inverted ? 1 : 0,
		    options.jitter_sign, options.sharpness, Ffx::DeviceFunctions::SetsLive()));
		return slot;
	}
};

} // namespace

bool Upscaler::Upscale(VkCommandBuffer cmd, const UpscaleInput& in, const Defer& defer) {
	using S = UpscaleState;
	if (S::failed || cmd == VK_NULL_HANDLE || in.render_width > in.output.width ||
	    in.render_height > in.output.height || !Ffx::Device::DepthSupported(in.depth.format) ||
	    ffxApiGetSurfaceFormatVK(in.color.format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
	    ffxApiGetSurfaceFormatVK(in.motion.format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
	    ffxApiGetSurfaceFormatVK(in.output.format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
		return false;
	}
	if (Ffx::DeviceFunctions::DescriptorFailures() != S::descriptor_failures) {
		// A context missing a descriptor set hangs the GPU in its next dispatch.
		S::Fail("an FSR descriptor set allocation failed");
		return false;
	}
	const bool hdr  = IsFloatFormat(in.color.format);
	Slot*      slot = S::PrepareSlot(in, hdr, defer);
	if (slot == nullptr || !S::PrepareDepth(in.render_width, in.render_height, defer) ||
	    !Ffx::Device::CopyDepth(cmd, in.depth, S::depth, in.render_width, in.render_height)) {
		return false;
	}
	const auto& options = Config::GetFsrOptions();
	const auto  camera  = Ffx::Camera::Take();
	const auto  now     = NowNs();
	const float jitter[2] {options.jitter_sign * in.jitter_uv[0] * static_cast<float>(in.render_width),
	                       options.jitter_sign * in.jitter_uv[1] * static_cast<float>(in.render_height)};
	if (S::jitter_reports < 4) {
		// FSR offsets clip space by (2 jitter.x / width, -2 jitter.y / height); with row vectors and
		// w = -z that is m[8] -= 2 jitter.x / width, m[9] += 2 jitter.y / height.
		S::jitter_reports++;
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR: jitter %.4f %.4f px (pass UV %.6f %.6f); projection offset %.6f %.6f, FSR expects %.6f %.6f\n",
		    jitter[0], jitter[1], in.jitter_uv[0], in.jitter_uv[1], camera.jitter_ndc[0], camera.jitter_ndc[1],
		    -2.0 * jitter[0] / in.render_width, 2.0 * jitter[1] / in.render_height));
	}

	ffxDispatchDescUpscale dispatch {};
	dispatch.header.type   = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	dispatch.commandList   = cmd;
	dispatch.color         = Ffx::Resource(in.color.image, ffxApiGetSurfaceFormatVK(in.color.format), in.color.width,
	                                       in.color.height, FFX_API_RESOURCE_USAGE_READ_ONLY,
	                                       FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.depth         = Ffx::Resource(S::depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, S::depth_width, S::depth_height,
	                                       FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.motionVectors = Ffx::Resource(in.motion.image, ffxApiGetSurfaceFormatVK(in.motion.format),
	                                       in.motion.width, in.motion.height, FFX_API_RESOURCE_USAGE_READ_ONLY,
	                                       FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.output        = Ffx::Resource(in.output.image, ffxApiGetSurfaceFormatVK(in.output.format),
	                                       in.output.width, in.output.height, FFX_API_RESOURCE_USAGE_UAV,
	                                       FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	dispatch.jitterOffset      = {jitter[0], jitter[1]};
	dispatch.motionVectorScale = {-static_cast<float>(in.render_width), -static_cast<float>(in.render_height)};
	dispatch.renderSize        = {in.render_width, in.render_height};
	dispatch.upscaleSize       = {in.output.width, in.output.height};
	dispatch.enableSharpening  = options.sharpness > 0.0f;
	dispatch.sharpness         = options.sharpness;
	dispatch.frameTimeDelta =
	    slot->last_ns != 0 ? std::clamp(static_cast<float>(now - slot->last_ns) / 1.0e6f, 1.0f, 100.0f) : 16.7f;
	dispatch.preExposure             = 1.0f;
	dispatch.reset                   = slot->last_frame == 0 || in.frame != slot->last_frame + 1;
	dispatch.cameraNear              = camera.near_plane;
	dispatch.cameraFar               = camera.far_plane;
	dispatch.cameraFovAngleVertical  = camera.fov_vertical;
	dispatch.viewSpaceToMetersFactor = 1.0f;
	slot->last_frame                 = in.frame;
	slot->last_ns                    = now;
	slot->last_use                   = ++S::use_counter;
	if (const auto result = ffxDispatch(&slot->context, &dispatch.header); result != FFX_API_RETURN_OK) {
		Log::WriteToConsoleAndLog(fmt::sprintf("FSR: upscale dispatch failed (%u)\n", static_cast<unsigned>(result)));
		slot->last_frame = 0;
		return false;
	}
	S::report = {true, in.render_width, in.render_height, in.output.width, in.output.height, {jitter[0], jitter[1]}};
	return true;
}

void Upscaler::Release(const Defer& defer) {
	using S = UpscaleState;
	if (std::ranges::none_of(S::slots, [](const Slot& slot) { return slot.context != nullptr; })) {
		return;
	}
	for (auto& slot: S::slots) {
		S::Retire(slot, defer);
	}
	S::RetireDepth(defer);
	Log::WriteToConsoleAndLog("FSR: upscaling is off, its memory is freed\n");
}

UpscaleReport Upscaler::Last() {
	return UpscaleState::report;
}

#endif

} // namespace Libs::Graphics::Fsr
