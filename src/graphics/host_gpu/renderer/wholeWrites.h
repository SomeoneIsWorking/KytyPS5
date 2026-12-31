#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WHOLEWRITES_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WHOLEWRITES_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <cstdint>

namespace Libs::Graphics {

// Compute shaders known to write every texel of their one storage image and to read none of it:
// what its memory holds need not be loaded before them. By hash, each read instruction by
// instruction. KYTY_SKIP_OVERWRITTEN_LOADS=0 (Live::Switch, default on): the image is loaded all
// the same.
class WholeWrites {
public:
	WholeWrites() = delete;

	// Whether a dispatch of so many workgroups reaches every texel of an image of this size.
	[[nodiscard]] static bool Covers(uint64_t                       compute_shader_hash,
	                                 const std::array<uint32_t, 3>& groups, vk::Extent2D image);
	// Counts one more shader among them, whose workgroups write squares of so many texels a side.
	static void AddShader(uint64_t compute_shader_hash, uint32_t texels);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WHOLEWRITES_H_
