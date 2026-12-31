#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_

#include <cstdint>
#include <span>

namespace Libs::Graphics {

class CommandBuffer;
class CommandScheduler;
struct GraphicContext;
class Image;

// The depth of the solid objects for tools, before water and other see-through surfaces are drawn.
// KYTY_SCENE_DEPTH=<path>: once `<path>.request` exists, the depth when drawing into three or more colour
// targets next stops is written to <path>: width and height (uint32), then the rows from the top, a float a
// pixel as the depth buffer holds it. The request is removed as the copy is recorded.
// KYTY_SCENE_TARGETS=<path>,<n>: the n-th time such drawing stops, its depth and its colour targets are written to
// <path>.depth and <path>.<slot>: width, height, VkFormat and bytes a pixel (uint32 each), then the rows. The same
// recorded frames drawn by two builds are compared with it.
// KYTY_SCENE_IMAGES=<guest address>,... (hexadecimal): the images there are written at the same moment, to
// <path>.<address>-<VkFormat>-<width>. The passes after the solid objects have left the frame before in them.
class SceneDepth {
public:
	SceneDepth() = delete;

	[[nodiscard]] static bool Requested();
	// Whether the request file existed; it is removed.
	[[nodiscard]] static bool TakeRequest();
	[[nodiscard]] static bool TargetsWanted();
	// Whether this end of drawing solid objects is the one asked for.
	[[nodiscard]] static bool TakeTargetsTurn();
	[[nodiscard]] static std::span<const uint64_t> TargetImages();
	static void RecordTarget(CommandBuffer& buffer, CommandScheduler& scheduler,
	                         GraphicContext& graphics, Image& image, const char* name);
	// Outside a rendering; `depth` keeps its layout.
	static void Record(CommandBuffer& buffer, CommandScheduler& scheduler, GraphicContext& graphics,
	                   Image& depth);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTH_H_
