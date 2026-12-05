#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_

// The game camera FSR is told about, from the game's per-view constants (frameGen.cpp finds them:
// the projection, then the view matrix, row-major with row vectors). One camera per rendered frame:
// after a frame's inputs take it, the next frame's first view is wanted.
namespace Libs::Graphics::Ffx {

struct CameraView {
	float near_plane = 0.1f, far_plane = 1000.0f, fov_vertical = 1.0f;
	float position[3] {}, up[3] {0, 1, 0}, right[3] {1, 0, 0}, forward[3] {0, 0, -1};
	float jitter_ndc[2] {}; // the projection's jitter terms m[8], m[9]
};

class Camera {
public:
	Camera() = delete;

	// Render thread, per draw with view constants: whether to pass them to Set.
	[[nodiscard]] static bool Wanted();
	static void               Set(const float* constants);
	// The last camera set (defaults before any); the next frame's is wanted from now.
	[[nodiscard]] static CameraView Take();
};

} // namespace Libs::Graphics::Ffx

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXCAMERA_H_
