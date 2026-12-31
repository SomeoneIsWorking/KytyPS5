#include "graphics/host_gpu/renderer/fsr.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxDevice.h"
#include "graphics/host_gpu/renderer/ffxDeviceFunctions.h"
#include "graphics/host_gpu/renderer/fsrInputs.h"
#include "graphics/host_gpu/renderer/fsrStats.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#if KYTY_FFX
#include <ffx_framegeneration.h>
#endif

namespace Libs::Graphics::Fsr {

bool FrameGenRequested() {
	return FrameGenSwitch::Requested();
}

#if !KYTY_FFX

bool ChangeFrameGen(bool) {
	Log::WriteToConsoleAndLog("FSR FG: not built in (KYTY_FFX)\n");
	return false;
}
bool FrameGenActive() {
	return false;
}
void RenderSubmitted(uint64_t) {}
uint64_t CurrentFrame() {
	return 0;
}
void   PresentEnd() {}
double ShownPerGameFrame() {
	return 1.0;
}
bool TagFrame(VkCommandBuffer, const FrameGen::ImageInput&, const FrameGen::ImageInput&, const float*, uint32_t,
              uint32_t) {
	return false;
}
bool CanGenerate(uint64_t, VkFormat) {
	return false;
}
bool Generate(VkCommandBuffer, uint64_t, const PresentImage&, VkImage) {
	return false;
}

#else

namespace {

// A frame generation context and what it was created for.
struct Context {
	ffxContext context = nullptr;
	uint32_t   display_width = 0, display_height = 0;
	uint32_t   max_render_width = 0, max_render_height = 0;
	VkFormat   format = VK_FORMAT_UNDEFINED;
	bool       hdr    = false;
};

// A replaced context, freed once the commands that used it are complete (fsr.h: Generate).
struct RetiredContext {
	ffxContext context     = nullptr;
	uint32_t   generations = 0; // Generate calls until it is freed
};

inline constexpr uint32_t RETIRE_GENERATIONS = 2; // the presenter's output pairs

class FrameGeneration {
public:
	inline static std::atomic<uint64_t> cp_frame {0};
	inline static std::atomic<double>   shown_ratio {1.0};
	// Present thread (mutex).
	inline static std::mutex                  mutex;
	inline static Context                     current;
	inline static std::vector<RetiredContext> retired;
	inline static bool                        failed = false; // context creation failed for this display
	inline static uint32_t                    descriptor_failures = 0; // DeviceFunctions' count with the context

	static void FreeRetired() {
		for (auto it = retired.begin(); it != retired.end();) {
			if (it->generations == 0) {
				(void)ffxDestroyContext(&it->context, nullptr);
				it = retired.erase(it);
			} else {
				it->generations--;
				++it;
			}
		}
	}

	// The context for this display and render size. One for another display or a smaller render size is
	// retired; submitted commands may still use it.
	static bool Ensure(const PresentImage& real, uint32_t render_width, uint32_t render_height) {
		const bool same_display = current.display_width == real.width && current.display_height == real.height &&
		                          current.format == real.format && current.hdr == real.hdr;
		if (current.context != nullptr && same_display && current.max_render_width >= render_width &&
		    current.max_render_height >= render_height) {
			return true;
		}
		if (failed && same_display) {
			return false;
		}
		if (current.context != nullptr) {
			retired.push_back({current.context, RETIRE_GENERATIONS});
			current.context = nullptr;
		}
		Context next;
		next.display_width     = real.width;
		next.display_height    = real.height;
		next.format            = real.format;
		next.hdr               = real.hdr;
		next.max_render_width  = std::max({render_width, real.width, same_display ? current.max_render_width : 0u});
		next.max_render_height = std::max({render_height, real.height, same_display ? current.max_render_height : 0u});

		const auto&                                options = Config::GetFsrOptions();
		const Ffx::Backend                         backend;
		ffxCreateContextDescFrameGenerationVersion version {};
		version.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
		version.header.pNext = const_cast<ffxApiHeader*>(&backend.backend.header);
		version.version      = FFX_FRAMEGENERATION_VERSION;
		ffxCreateContextDescFrameGeneration desc {};
		desc.header.type      = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		desc.header.pNext     = &version.header;
		desc.flags            = FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
		             (options.depth_inverted ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
		             (real.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
		             (options.frame_generation_debug ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0u);
		desc.displaySize      = {real.width, real.height};
		desc.maxRenderSize    = {next.max_render_width, next.max_render_height};
		desc.backBufferFormat = ffxApiGetSurfaceFormatVK(real.format);
		const uint32_t failures_before = Ffx::DeviceFunctions::DescriptorFailures();
		auto           result          = ffxCreateContext(&next.context, &desc.header, nullptr);
		if (result == FFX_API_RETURN_OK && Ffx::DeviceFunctions::DescriptorFailures() != failures_before) {
			// Created without all of its descriptor sets: its dispatches would hang the GPU.
			(void)ffxDestroyContext(&next.context, nullptr);
			result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
		}
		if (result != FFX_API_RETURN_OK) {
			failed       = true;
			FrameGenSwitch::SetUp(false);
			next.context = nullptr;
			current      = next;
			Log::WriteToConsoleAndLog(fmt::sprintf(
			    "FSR FG: context creation failed (%u) for display %ux%u (format %d), render up to %ux%u: off for this "
			    "display\n",
			    static_cast<unsigned>(result), real.width, real.height, static_cast<int>(real.format),
			    next.max_render_width, next.max_render_height));
			return false;
		}
		failed              = false;
		FrameGenSwitch::SetUp(true);
		current             = next;
		descriptor_failures = Ffx::DeviceFunctions::DescriptorFailures();
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR FG: context created, display %ux%u (format %d%s), render up to %ux%u; FSR descriptor sets %u "
		    "(largest layout %u descriptors)\n",
		    real.width, real.height, static_cast<int>(real.format), real.hdr ? ", HDR" : "", next.max_render_width,
		    next.max_render_height, Ffx::DeviceFunctions::SetsLive(), Ffx::DeviceFunctions::LargestLayout()));
		return true;
	}

	// A descriptor set FSR could not allocate after the context was made: its next dispatch could hang
	// the GPU, so frame generation turns off.
	static bool LostDescriptors() {
		const uint32_t failures = Ffx::DeviceFunctions::DescriptorFailures();
		if (current.context == nullptr || failures == descriptor_failures) {
			return false;
		}
		FrameGenSwitch::Fail();
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR FG: %u descriptor set allocation(s) failed while running; frame generation off\n",
		    failures - descriptor_failures));
		return true;
	}

	static void Free() {
		for (auto& old: retired) {
			(void)ffxDestroyContext(&old.context, nullptr);
		}
		retired.clear();
		if (current.context != nullptr) {
			(void)ffxDestroyContext(&current.context, nullptr);
		}
		current = {};
		failed  = false;
	}

	static void NoteShown(double shown) {
		const double old = shown_ratio.load(std::memory_order_relaxed);
		shown_ratio.store(old + (shown - old) * 0.1, std::memory_order_relaxed);
	}
};

} // namespace

bool ChangeFrameGen(bool on) {
	std::scoped_lock lock(FrameGeneration::mutex);
	if (!on) {
		PresentStats::Finish();
		FrameGeneration::Free();
		Log::WriteToConsoleAndLog("FSR FG: frame generation off\n");
		return true;
	}
	// The copies of before it was last off are of an old picture.
	FrameInputs::Forget();
	const auto&                 options = Config::GetFsrOptions();
	ffxConfigureDescGlobalDebug debug {};
	debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
	debug.effectId    = FFX_API_EFFECT_ID_FRAMEGENERATION;
	debug.fpMessage   = &Ffx::Message;
	debug.debugLevel  = options.frame_generation_debug ? FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE
	                                                   : FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
	(void)ffxConfigure(nullptr, &debug.header);
	Log::WriteToConsoleAndLog(fmt::sprintf(
	    "FSR FG: frame generation on (FSR frame generation API %u.%u.%u built in, depth inverted %d, jitter sign %+.0f, "
	    "%zu device extensions)\n",
	    FFX_FRAMEGENERATION_VERSION_MAJOR, FFX_FRAMEGENERATION_VERSION_MINOR, FFX_FRAMEGENERATION_VERSION_PATCH,
	    options.depth_inverted ? 1 : 0, options.jitter_sign, Ffx::Device::EnabledExtensionCount()));
	return true;
}

bool FrameGenActive() {
	return FrameGenSwitch::Active();
}

void RenderSubmitted(uint64_t frame) {
	FrameGeneration::cp_frame.store(frame, std::memory_order_release);
}

uint64_t CurrentFrame() {
	return FrameGeneration::cp_frame.load(std::memory_order_acquire) + 1;
}

void PresentEnd() {
	PresentStats::PresentEnd();
}

double ShownPerGameFrame() {
	return FrameGenActive() ? FrameGeneration::shown_ratio.load(std::memory_order_relaxed) : 1.0;
}

bool TagFrame(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, const FrameGen::ImageInput& motion,
              const float jitter_uv[2], uint32_t width, uint32_t height) {
	if (!FrameGenActive() || cmd == VK_NULL_HANDLE ||
	    ffxApiGetSurfaceFormatVK(motion.format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
		return false;
	}
	return FrameInputs::Tag(cmd, CurrentFrame(), depth, motion, jitter_uv, width, height);
}

namespace {

// Why a frame with these inputs and this format cannot be generated (Skip::Count: it can).
Skip InputSkip(const std::optional<FrameInput>& input, VkFormat format) {
	if (!input.has_value()) {
		return Skip::NoInputs;
	}
	if (!input->camera.game) {
		// FSR needs the frame's camera; the title and logo have none (450 ms per generate there).
		return Skip::NoCamera;
	}
	if (ffxApiGetSurfaceFormatVK(format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
		return Skip::Format;
	}
	return Skip::Count;
}

} // namespace

bool CanGenerate(uint64_t frame, VkFormat format) {
	if (!FrameGenActive()) {
		return false;
	}
	const Skip skip = InputSkip(FrameInputs::Find(frame), format);
	if (skip == Skip::Count) {
		return true;
	}
	PresentStats::Rendered();
	PresentStats::Skipped(skip);
	FrameGeneration::NoteShown(1.0);
	return false;
}

bool Generate(VkCommandBuffer cmd, uint64_t frame, const PresentImage& real, VkImage output) {
	if (!FrameGenActive() || cmd == VK_NULL_HANDLE || frame == 0 || real.image == VK_NULL_HANDLE ||
	    output == VK_NULL_HANDLE) {
		return false;
	}
	using G = FrameGeneration;
	std::scoped_lock lock(G::mutex);
	G::FreeRetired();
	PresentStats::Rendered();
	if (G::LostDescriptors()) {
		return false;
	}
	const auto input = FrameInputs::Find(frame);
	Skip       skip  = InputSkip(input, real.format);
	if (skip == Skip::Count && !G::Ensure(real, input->width, input->height)) {
		skip = Skip::NoContext;
	}
	if (skip == Skip::Count) {
		const auto&                     options = Config::GetFsrOptions();
		const auto&                     camera  = input->camera;
		ffxConfigureDescFrameGeneration config {};
		config.header.type            = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
		config.frameGenerationEnabled = true;
		config.flags                  = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY |
		               (options.frame_generation_debug ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW : 0u);
		config.generationRect = {0, 0, static_cast<int32_t>(real.width), static_cast<int32_t>(real.height)};
		config.frameID        = frame;
		ffxDispatchDescFrameGenerationPrepareV2 prepare {};
		std::memcpy(prepare.cameraPosition, camera.position, sizeof(prepare.cameraPosition));
		std::memcpy(prepare.cameraUp, camera.up, sizeof(prepare.cameraUp));
		std::memcpy(prepare.cameraRight, camera.right, sizeof(prepare.cameraRight));
		std::memcpy(prepare.cameraForward, camera.forward, sizeof(prepare.cameraForward));
		prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
		// A gap in the frame IDs (a frame without inputs) resets the generation by itself.
		prepare.reset                   = false;
		prepare.frameID                 = frame;
		prepare.flags                   = config.flags;
		prepare.commandList             = cmd;
		prepare.renderSize              = {input->width, input->height};
		prepare.jitterOffset            = {input->jitter[0], input->jitter[1]};
		prepare.motionVectorScale       = {-static_cast<float>(input->width), -static_cast<float>(input->height)};
		prepare.frameTimeDelta          = input->frame_ms;
		prepare.cameraNear              = camera.near_plane;
		prepare.cameraFar               = camera.far_plane;
		prepare.cameraFovAngleVertical  = camera.fov_vertical;
		prepare.viewSpaceToMetersFactor = 1.0f;
		prepare.depth = Ffx::Resource(input->depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, input->image_width,
		                              input->image_height, FFX_API_RESOURCE_USAGE_READ_ONLY,
		                              FFX_API_RESOURCE_STATE_COMPUTE_READ);
		prepare.motionVectors = Ffx::Resource(input->motion, ffxApiGetSurfaceFormatVK(input->motion_format),
		                                      input->image_width, input->image_height, FFX_API_RESOURCE_USAGE_READ_ONLY,
		                                      FFX_API_RESOURCE_STATE_COMPUTE_READ);
		ffxDispatchDescFrameGeneration dispatch {};
		dispatch.header.type  = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
		dispatch.commandList  = cmd;
		dispatch.presentColor = Ffx::Resource(real.image, ffxApiGetSurfaceFormatVK(real.format), real.width, real.height,
		                                      FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.outputs[0]   = Ffx::Resource(output, ffxApiGetSurfaceFormatVK(real.format), real.width, real.height,
		                                      FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		dispatch.numGeneratedFrames         = 1;
		dispatch.reset                      = false;
		dispatch.backbufferTransferFunction = real.hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
		                                               : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
		dispatch.minMaxLuminance[0] = 0.0f;
		dispatch.minMaxLuminance[1] = 1000.0f;
		dispatch.generationRect     = config.generationRect;
		dispatch.frameID            = frame;
		const char* failed_call     = nullptr;
		auto        result          = ffxConfigure(&G::current.context, &config.header);
		if (result != FFX_API_RETURN_OK) {
			failed_call = "configure";
			skip        = Skip::Prepare;
		} else if (result = ffxDispatch(&G::current.context, &prepare.header); result != FFX_API_RETURN_OK) {
			failed_call = "prepare";
			skip        = Skip::Prepare;
		} else if (result = ffxDispatch(&G::current.context, &dispatch.header); result != FFX_API_RETURN_OK) {
			failed_call = "dispatch";
			skip        = Skip::Dispatch;
		}
		if (failed_call != nullptr) {
			Log::WriteToConsoleAndLog(
			    fmt::sprintf("FSR FG: frame generation %s failed (%u)\n", failed_call, static_cast<unsigned>(result)));
		}
	}
	G::NoteShown(skip == Skip::Count ? 2.0 : 1.0);
	if (skip != Skip::Count) {
		PresentStats::Skipped(skip);
		return false;
	}
	PresentStats::Generated(frame);
	return true;
}

#endif

} // namespace Libs::Graphics::Fsr
