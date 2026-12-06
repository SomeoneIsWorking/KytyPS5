#include "graphics/host_gpu/renderer/ffxCamera.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace Libs::Graphics::Ffx {

namespace {

class CameraRecord {
public:
	inline static std::mutex            mutex;
	inline static std::atomic<bool>     wanted {true};
	inline static bool                  valid = false;
	inline static std::array<float, 16> projection {};
	inline static std::array<float, 16> view {};
};

} // namespace

bool Camera::Wanted() {
	return Device::Requested() && CameraRecord::wanted.load(std::memory_order_acquire);
}

void Camera::Set(const float* constants) {
	if (!Wanted()) {
		return;
	}
	std::scoped_lock lock(CameraRecord::mutex);
	std::memcpy(CameraRecord::projection.data(), constants, sizeof(CameraRecord::projection));
	std::memcpy(CameraRecord::view.data(), constants + 16, sizeof(CameraRecord::view));
	if (!CameraRecord::valid) {
		const auto& p = CameraRecord::projection;
		Log::WriteToConsoleAndLog(fmt::sprintf("FSR: camera projection m[5]=%.5f m[10]=%.6f m[14]=%.6f m[11]=%.1f\n",
		                                       p[5], p[10], p[14], p[11]));
	}
	CameraRecord::valid = true;
	CameraRecord::wanted.store(false, std::memory_order_release);
}

void Camera::NewFrame() {
	CameraRecord::wanted.store(true, std::memory_order_release);
}

CameraView Camera::Take() {
	CameraView camera;
	std::scoped_lock lock(CameraRecord::mutex);
	if (CameraRecord::valid) {
		const auto& p = CameraRecord::projection;
		const auto& v = CameraRecord::view;
		const float a = p[10];
		const float b = p[14];
		const float near_plane = a != 0.0f ? std::fabs(b / a) : camera.near_plane;
		const float far_plane  = a + 1.0f != 0.0f ? std::fabs(b / (a + 1.0f)) : camera.far_plane;
		if (std::isfinite(near_plane) && std::isfinite(far_plane) && near_plane > 0.0f && far_plane > 0.0f) {
			camera.near_plane = std::min(near_plane, far_plane);
			camera.far_plane  = std::max(near_plane, far_plane);
		}
		if (p[5] > 0.0f) {
			camera.fov_vertical = 2.0f * std::atan(1.0f / p[5]);
		}
		// The inverse of a rotation and translation: its rows are the camera's axes and position.
		for (int i = 0; i < 3; i++) {
			camera.right[i]    = v[i * 4 + 0];
			camera.up[i]       = v[i * 4 + 1];
			camera.forward[i]  = -v[i * 4 + 2];
			camera.position[i] = -(v[12] * v[i * 4 + 0] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]);
		}
		camera.jitter_ndc[0] = p[8];
		camera.jitter_ndc[1] = p[9];
		camera.game          = !CameraRecord::wanted.load(std::memory_order_acquire);
	}
	return camera;
}

} // namespace Libs::Graphics::Ffx
