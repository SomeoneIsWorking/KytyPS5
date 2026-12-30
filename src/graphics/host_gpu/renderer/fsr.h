#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_

#include "graphics/host_gpu/renderer/frameGen.h"
#include "graphics/host_gpu/renderer/frameGenSwitch.h"

#include <cstdint>
#include <vulkan/vulkan_core.h>

// AMD FSR 3.1 frame generation (frame interpolation and optical flow), built from source with the
// renderer (3rdparty/FidelityFX-SDK, our fork; KYTY_FFX) and called directly: no runtime library is
// loaded and AMD's frame-interpolation swapchain is not used.
//
// FrameGenSwitch (ASTROHYBRID_FSRFG=1 at start, off with ASTROHYBRID_DLSSG=1; the game's options menu
// later): one generated frame per rendered frame, on Kyty's own swapchain. Off, it holds only its
// small copies of the inputs, and the device is the same either way.
//  - The frame hooks are DLSS-G's (frameGen.h forwards them here): the camera from the game's
//    per-view constants (ffxCamera.h), and at the game's temporal upscale pass the depth and motion
//    vectors, copied into a small ring of images (fsrInputs.h).
//  - The presenter (swapchain.cpp) calls Generate with each new game frame it is about to show.
//    On the present thread, in the presenter's command buffer, FSR prepares that frame's depth and
//    motion vectors and interpolates between the previous presented frame and this one into an
//    image of the size the picture is presented at (a game frame of another size is first scaled to
//    it, as its present would; one already at that size is used as it is) in the frame's format
//    with storage usage. The presenter queues that image and then the game frame on a FIFO
//    swapchain (FIFO while frame generation is on): each is shown for one vblank and the
//    full queue holds the next flip, so 30 rendered frames fill 60 Hz evenly.
//  - The whole composited frame is interpolated, HUD included: no HUD-less input, so world-anchored
//    UI moves with the world in generated frames instead of being held from the real frame.
//  - A frame without inputs (loading screens, menus drawn without the upscale pass) or without the
//    game's camera for that frame (the logo and the title run the upscale pass without one) is
//    shown alone, without the presenter scaling it (CanGenerate).
//  - A descriptor set FSR cannot allocate while running turns frame generation off.
//  Statistics: fsrStats.h.

namespace Libs::Graphics::Fsr {

[[nodiscard]] bool FrameGenRequested();

// Present thread: what FrameGenSwitch::Follow does. Off: the commands that generated are complete.
bool ChangeFrameGen(bool on);

// Frame generation (frameGen.h forwards these when FrameGenRequested()).
[[nodiscard]] bool     FrameGenActive();
void                   RenderSubmitted(uint64_t frame);
[[nodiscard]] uint64_t CurrentFrame();
// After every present of the window (generated or not).
void                   PresentEnd();
[[nodiscard]] double   ShownPerGameFrame();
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
// Present thread, before preparing `real`: whether `frame` has inputs and a format FSR takes (counted
// as not generated when false).
[[nodiscard]] bool CanGenerate(uint64_t frame, VkFormat format);
// Present thread. `frame` is the game frame `real` shows. True: the frame between the previous one
// and `real` is recorded into `output` (same size and format, storage usage, in GENERAL before and
// after). The presenter alternates between two outputs and waits for the commands that last used one
// before passing it again; FSR's retired contexts are freed on that guarantee.
bool Generate(VkCommandBuffer cmd, uint64_t frame, const PresentImage& real, VkImage output);

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSR_H_
