#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRINPUTS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRINPUTS_H_

#include "graphics/host_gpu/renderer/ffxCamera.h"
#include "graphics/host_gpu/renderer/frameGen.h"

#include <cstdint>
#include <optional>
#include <vulkan/vulkan_core.h>

// The inputs FSR frame generation needs from each rendered frame, copied at the game's temporal
// upscale pass (render thread) into a small ring of images, and read by the present thread when
// the frame is shown. The game's render size changes while playing (dynamic resolution), so the
// images only grow and a smaller frame uses their top-left part. A replaced image is kept for the
// life of the process: a submitted command buffer may still read it.
namespace Libs::Graphics::Fsr {

struct FrameInput {
	uint64_t        frame = 0;
	uint32_t        width = 0, height = 0;             // the part in use (the frame's render size)
	uint32_t        image_width = 0, image_height = 0; // the images' size
	VkFormat        motion_format = VK_FORMAT_UNDEFINED;
	VkImage         depth         = VK_NULL_HANDLE; // R32_SFLOAT
	VkImage         motion        = VK_NULL_HANDLE;
	float           jitter[2] {}; // input pixels
	float           frame_ms = 16.7f;
	Ffx::CameraView camera;
};

class FrameInputs {
public:
	FrameInputs() = delete;

	// Render thread: copies `frame`'s depth and motion vectors (both in their layouts, left in them)
	// into its slot. The first upscale pass of a frame is the one kept.
	static bool Tag(VkCommandBuffer cmd, uint64_t frame, const FrameGen::ImageInput& depth,
	                const FrameGen::ImageInput& motion, const float jitter_uv[2], uint32_t width, uint32_t height);
	// The inputs of `frame`, if its slot still holds them.
	[[nodiscard]] static std::optional<FrameInput> Find(uint64_t frame);
	// No frame of before is found any more.
	static void Forget();
	// Frames tagged since the previous call.
	[[nodiscard]] static uint64_t TakeTagCount();
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRINPUTS_H_
