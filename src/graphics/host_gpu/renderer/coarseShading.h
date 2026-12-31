#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

namespace Libs::Graphics {

struct GraphicContext;
struct RenderDepthInfo;

// Draws shaded once per 2x2 pixels. Not exact.
//
// Transparent layers over the scene (dust, smoke, haze): their edges against solid objects stay sharp,
// depth is still tested per pixel.
// KYTY_COARSE_TRANSPARENTS (Live::Switch, while it was set at start):
//   unset  off, and the device and the pipelines are made without shading rates;
//   0      off, can be turned on while the game runs;
//   1      blended draws that have a depth target and leave it unwritten, and the costly surfaces.
//
// The game's output pass, which draws the finished 3840x2160 picture: a window of half that size or
// smaller shows one of its pixels for each 2x2, so it is shaded as if drawn at the window's size.
// KYTY_COARSE_OUTPUT (Live::Switch, while either was set at start): unset or 0 off, 1 on.
namespace CoarseShading {

// Whether the device is to have pipeline shading rates.
[[nodiscard]] bool Requested();

enum class Kind : uint8_t {
	Other,
	// Shaded coarsely even where it writes depth: Astro Bot's walls of sand, with about 300 texture
	// reads a pixel.
	CostlySurface,
	OutputPass,
};
// What the pixel shader draws.
[[nodiscard]] Kind KindOf(uint64_t pixel_shader_hash);
// Counts one more pixel shader among those of a kind. Before its pipelines are made.
void AddShader(uint64_t pixel_shader_hash, Kind kind);

// Whether a pipeline takes its shading rate from the draw.
[[nodiscard]] bool PipelineTakesRate(const GraphicContext& graphics, Kind kind, bool blends, uint32_t color_count,
                                     bool with_depth);

// The rate of a draw into a target of this size, whose pipeline takes one.
[[nodiscard]] vk::Extent2D DrawRate(const RenderDepthInfo& depth, Kind kind, vk::Extent2D target);

} // namespace CoarseShading
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_
