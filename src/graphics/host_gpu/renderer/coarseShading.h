#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_

#include "graphics/host_gpu/vulkanCommon.h"

namespace Libs::Graphics {

struct GraphicContext;
struct RenderDepthInfo;

// Transparent layers over the scene (dust, smoke, haze) shaded once per 2x2 pixels. Their edges
// against solid objects stay sharp: depth is still tested per pixel. Not exact.
//
// KYTY_COARSE_TRANSPARENTS (Live::Switch, while it was set at start):
//   unset  off, and the device and the pipelines are made without shading rates;
//   0      off, can be turned on while the game runs;
//   1      blended draws that have a depth target and leave it unwritten, and the costly surfaces.
namespace CoarseShading {

// Whether the device is to have pipeline shading rates.
[[nodiscard]] bool Requested();

// Whether the pixel shader is that of a surface shaded coarsely even where it writes depth: Astro
// Bot's walls of sand, with about 300 texture reads a pixel.
[[nodiscard]] bool IsCostlySurface(uint64_t pixel_shader_hash);
// Counts one more pixel shader among them. Before its pipelines are made.
void AddCostlySurface(uint64_t pixel_shader_hash);

// Whether a pipeline takes its shading rate from the draw.
[[nodiscard]] bool PipelineTakesRate(const GraphicContext& graphics, bool blends, bool costly_surface,
                                     uint32_t color_count, bool with_depth);

// The rate of a draw whose pipeline takes one.
[[nodiscard]] vk::Extent2D DrawRate(const RenderDepthInfo& depth, bool costly_surface);

} // namespace CoarseShading
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COARSESHADING_H_
