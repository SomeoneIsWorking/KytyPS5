#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRDEVICENEEDS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRDEVICENEEDS_H_

#include "graphics/host_gpu/renderer/frameGenSwitch.h"
#include "graphics/host_gpu/renderer/fsrUpscaleSwitch.h"

namespace Libs::Graphics::Fsr {

// What FSR's shaders need of the device beyond what the renderer itself requires.
class DeviceNeeds {
public:
	DeviceNeeds() = delete;

	// Before the first frame. The shaders leave their images' formats open: without
	// shaderStorageImageReadWithoutFormat upscaling and frame generation stay off. Whether one of them was asked for.
	static bool Check(bool reads_without_format) {
		if (reads_without_format) {
			return false;
		}
		const bool asked = UpscaleSwitch::Wanted() || FrameGenSwitch::Requested();
		UpscaleSwitch::Refuse();
		FrameGenSwitch::Refuse();
		return asked;
	}
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRDEVICENEEDS_H_
