#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_

#include <cstdint>

namespace Libs::Graphics {

class CommandBuffer;
class CommandScheduler;
struct GraphicContext;
class Image;

// The depth of the solid objects for tools, before water and other see-through surfaces are drawn.
// KYTY_SCENE_DEPTH=<path>: once `<path>.request` exists, the depth when drawing into three or more colour
// targets next stops is written to <path>: width and height (uint32), then the rows from the top, a float a
// pixel as the depth buffer holds it. The request is removed as the copy is recorded.
class SceneDepth {
public:
	SceneDepth() = delete;

	[[nodiscard]] static bool Requested();
	// Render thread, each draw's colour targets: true when the solid objects' drawing just stopped and
	// Record is due.
	[[nodiscard]] static bool Due(uint32_t color_targets);
	// Outside a rendering; `depth` keeps its layout.
	static void Record(CommandBuffer& buffer, CommandScheduler& scheduler, GraphicContext& graphics,
	                   Image& depth);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_
