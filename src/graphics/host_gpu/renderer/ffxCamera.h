#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_

// The game camera FSR is told about, from the game's per-view constants (frameGen.cpp finds them:
// the projection, then the view matrix, row-major with row vectors). One camera per rendered frame:
// the frame's first view, wanted again at each reserved guest flip (the game draws views of the same
// frame after its temporal upscale pass).
namespace Libs::Graphics::Ffx {

struct CameraView {
	float near_plane = 0.1f, far_plane = 1000.0f, fov_vertical = 1.0f;
	float position[3] {}, up[3] {0, 1, 0}, right[3] {1, 0, 0}, forward[3] {0, 0, -1};
	float jitter_ndc[2] {}; // the projection's jitter terms m[8], m[9]
	bool  game = false;     // set by the game for this frame, not defaults or an older frame's
};

class Camera {
public:
	Camera() = delete;

	// Render thread, per draw with view constants: whether to pass them to Set.
	[[nodiscard]] static bool Wanted();
	static void               Set(const float* constants);
	// A guest flip was reserved: the next view set is the next frame's.
	static void NewFrame();
	// The frame's camera (defaults before any; `game` when set since the last NewFrame).
	[[nodiscard]] static CameraView Take();
};

} // namespace Libs::Graphics::Ffx

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_
