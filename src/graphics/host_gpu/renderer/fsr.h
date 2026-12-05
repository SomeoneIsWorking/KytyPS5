#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_

#include "graphics/host_gpu/renderer/frameGen.h"

#include <cstdint>
#include <vulkan/vulkan_core.h>

// AMD FSR 3.1 frame generation (frame interpolation and optical flow), built from source with the
// renderer (3rdparty/FidelityFX-SDK, our fork; KYTY_FFX_FRAMEGEN) and called directly: no runtime
// library is loaded and AMD's frame-interpolation swapchain is not used.
//
// ASTROHYBRID_FSRFG=1 (default 0; off with ASTROHYBRID_DLSSG=1): one generated frame per rendered
// frame, on Kyty's own swapchain.
//  - The frame hooks are DLSS-G's (frameGen.h forwards them here): the camera from the game's
//    per-view constants, and at the game's temporal upscale pass the depth and motion vectors,
//    copied into a small ring of images owned by this module (the depth copy is R32F, so any D32
//    format works). The copies keep the largest render size seen; FSR is told the part in use.
//  - The presenter (swapchain.cpp) calls Generate with each new game frame it is about to show.
//    On the present thread, in the presenter's command buffer, FSR prepares that frame's depth and
//    motion vectors and interpolates between the previous presented frame and this one into an
//    image of the size the picture is presented at (the presenter scales the game frame to it
//    first, as its present would) in the frame's format with storage usage. The presenter shows that
//    image at once and its pacer thread shows the game frame at RealFrameDue, so the guest's flip
//    never waits for it: two presents per rendered frame, evenly spaced at half the measured
//    interval between rendered frames.
//  - The whole composited frame is interpolated, HUD included: no HUD-less input, so world-anchored
//    UI moves with the world in generated frames instead of being held from the real frame.
//  - A frame without inputs (loading screens, menus drawn without the upscale pass) is shown alone.
//  Options: ASTROHYBRID_FSRFG_DEBUG=1 draws FSR's debug view; ASTROHYBRID_FSR_DEPTH_INVERTED=1|0 (default:
//  ASTROHYBRID_DLSS_DEPTH_INVERTED, else 0) and ASTROHYBRID_DLSS_JITTER_SIGN as for DLSS.
//  One "[quote removed]" console line every 10 s: presents, rendered and generated frames, the
//  intervals between presents and the video memory in use.

namespace Libs::Graphics::Fsr {

[[nodiscard]] bool FrameGenRequested();

// Device creation, right after vkCreateDevice: what was enabled (FSR's backend picks its shader
// variants from it).
void OnDeviceCreated(VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info);
void OnDeviceReady(VkPhysicalDevice physical_device, VkDevice device);

// Frame generation (frameGen.h forwards these when FrameGenRequested()).
[[nodiscard]] bool     FrameGenActive();
void                   RenderSubmitted(uint64_t frame);
[[nodiscard]] uint64_t CurrentFrame();
// After every present of the window (generated or not).
void                   PresentEnd();
[[nodiscard]] double   ShownPerGameFrame();
[[nodiscard]] bool     CameraWanted();
void                   SetCamera(const float* constants);
bool TagFrame(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, const FrameGen::ImageInput& motion,
              const float jitter_uv[2], uint32_t width, uint32_t height);

// The presenter's frame about to be shown: in SHADER_READ_ONLY_OPTIMAL, left in it.
struct PresentImage {
	VkImage  image   = VK_NULL_HANDLE;
	VkFormat format  = VK_FORMAT_UNDEFINED;
	uint32_t width   = 0;
	uint32_t height  = 0;
	bool     hdr     = false;
};
// Present thread. `frame` is the game frame `real` shows. True: the frame between the previous one
// and `real` is recorded into `output` (same size and format, storage usage, in GENERAL before and
// after). The presenter alternates between two outputs and waits for the commands that last used one
// before passing it again; FSR's retired contexts are freed on that guarantee.
bool Generate(VkCommandBuffer cmd, uint64_t frame, const PresentImage& real, VkImage output);
// After Generate: the steady-clock time (ns) the presenter's pacer is to present the real frame,
// half a rendered interval after it reached Generate.
[[nodiscard]] int64_t RealFrameDue();

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_
