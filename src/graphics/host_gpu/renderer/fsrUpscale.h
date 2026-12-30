#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALE_H_

#include "graphics/host_gpu/renderer/frameGen.h"

#include "common/uniqueFunction.h"

#include <cstdint>
#include <functional>
#include <vulkan/vulkan_core.h>

// AMD FSR 3.1 upscaling in place of the game's temporal upscale pass (TaaLite, dlss.h), built from
// source with the renderer (3rdparty/FidelityFX-SDK, KYTY_FFX) and called directly.
//
// UpscaleSwitch (ASTROHYBRID_FSR=1 at start, the game's options menu later; DLSS keeps the pass): at the pass
// (fsr.inc, RenderExecutor::TryFsrUpscale) FSR reads the pass's colour, the G-buffer depth (as an R32F
// copy) and motion vectors, and writes the pass's output target; the game's pass is not drawn. The
// output stays the pass's (2432x1368); the final output pass scales it to the screen and composites
// the HUD. Composes with frame generation (fsr.h), which interpolates the presented frames.
//  - Jitter: the pass constants' current jitter (UV) in input pixels, times Config jitter_sign (1).
//  - Motion vectors: UV, previous to current, jitter included, scaled by minus the input size, with
//    FSR's jitter cancellation.
//  - Camera: the game's per-view constants (ffxCamera.h). Exposure: FSR's auto exposure. Reactive and
//    transparency masks: none (the pass has none).
//  - History: one context per output size; a gap in the pass's frame counter resets it.
//  - A render size larger than the output (the game's top resolution levels) keeps the game's pass.
//  - A descriptor set FSR cannot allocate turns upscaling off; the game's pass runs from then on.
// Config::FsrOptions::sharpness (ASTROHYBRID_FSR_SHARPNESS=0..1, default 0: no RCAS).
namespace Libs::Graphics::Fsr {

struct UpscaleInput {
	FrameGen::ImageInput color;  // SHADER_READ_ONLY_OPTIMAL
	FrameGen::ImageInput motion; // SHADER_READ_ONLY_OPTIMAL
	FrameGen::ImageInput depth;  // in depth.layout, left in it
	FrameGen::ImageInput output; // GENERAL, storage usage
	uint32_t             render_width  = 0;
	uint32_t             render_height = 0;
	float                jitter_uv[2] {};
	uint32_t             frame = 0; // the pass's frame counter
};

// Runs `operation` once the commands recorded so far have completed.
using Defer = std::function<void(Common::UniqueFunction<void>&&)>;

// The context in use and its sizes.
struct UpscaleReport {
	bool     created = false;
	uint32_t render_width = 0, render_height = 0, output_width = 0, output_height = 0;
	float    jitter_px[2] {};
};

class Upscaler {
public:
	Upscaler() = delete;

	// Render thread. True: the upscale is recorded into `cmd` and the output written.
	static bool                        Upscale(VkCommandBuffer cmd, const UpscaleInput& input, const Defer& defer);
	// Render thread, with upscaling off: the contexts and the depth copy go once the commands using them completed.
	static void                        Release(const Defer& defer);
	[[nodiscard]] static UpscaleReport Last();
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALE_H_
