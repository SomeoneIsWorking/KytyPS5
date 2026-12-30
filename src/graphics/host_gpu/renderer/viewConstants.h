#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_VIEWCONSTANTS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_VIEWCONSTANTS_H_

namespace Libs::Graphics {

struct PreparedBindings;

// The game's per-view constants among the buffers bound to a stage, or null: a perspective projection
// (16 floats, row vectors), the camera's own place (16 floats: the inverse of the view matrix), then the
// inverse projection. In guest memory.
[[nodiscard]] const float* FindViewConstants(const PreparedBindings& stage);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_VIEWCONSTANTS_H_
