#include "hybrid/kytyGpuOptions.h"

#include "graphics/host_gpu/renderer/contactShadows.h"
#include "graphics/host_gpu/renderer/frameGenSwitch.h"
#include "graphics/host_gpu/renderer/fsrUpscaleSwitch.h"
#include "graphics/presentation/window/fullscreen.h"
#include "graphics/presentation/window/windowPixels.h"
#include "hybrid/padMotionRelay.h"

#include <atomic>

namespace {

class OptionListener {
public:
	static void Set(KytyGpuOptionListener listener) {
		s_listener.store(listener, std::memory_order_release);
		Libs::Graphics::Fullscreen::Listen(
		    [](bool fullscreen) { Tell(KYTY_GPU_OPTION_FULLSCREEN, fullscreen ? 1 : 0); });
	}

private:
	static void Tell(uint32_t option, uint32_t value) {
		if (const auto listener = s_listener.load(std::memory_order_acquire); listener != nullptr) {
			listener(option, value);
		}
	}

	inline static std::atomic<KytyGpuOptionListener> s_listener {nullptr};
};

} // namespace

extern "C" int KytyGpuSetOption(uint32_t option, uint32_t value) {
	switch (option) {
		case KYTY_GPU_OPTION_MOTION_CONTROLS: Hybrid::PadMotionRelay::Enable(value != 0); return 1;
		case KYTY_GPU_OPTION_FULLSCREEN: Libs::Graphics::Fullscreen::Request(value != 0); return 1;
		case KYTY_GPU_OPTION_CONTACT_SHADOWS: Libs::Graphics::ContactShadows::Draw(value != 0); return 1;
		case KYTY_GPU_OPTION_FRAME_GENERATION: return Libs::Graphics::Fsr::FrameGenSwitch::Request(value != 0) ? 1 : 0;
#if KYTY_FFX
		case KYTY_GPU_OPTION_FSR_UPSCALING: return Libs::Graphics::Fsr::UpscaleSwitch::Expect(value != 0) ? 1 : 0;
#endif
		default: return 0;
	}
}

extern "C" int KytyGpuOptionAvailable(uint32_t option) {
	switch (option) {
		case KYTY_GPU_OPTION_MOTION_CONTROLS:
		case KYTY_GPU_OPTION_FULLSCREEN:
		case KYTY_GPU_OPTION_CONTACT_SHADOWS: return 1;
#if KYTY_FFX
		case KYTY_GPU_OPTION_FRAME_GENERATION: return Libs::Graphics::Fsr::FrameGenSwitch::Available() ? 1 : 0;
		case KYTY_GPU_OPTION_FSR_UPSCALING: return Libs::Graphics::Fsr::UpscaleSwitch::Available() ? 1 : 0;
#endif
		default: return 0;
	}
}

extern "C" int KytyGpuUpscaleFrom(uint32_t frame, uint32_t on) {
#if KYTY_FFX
	return Libs::Graphics::Fsr::UpscaleSwitch::From(frame, on != 0) ? 1 : 0;
#else
	(void)frame;
	(void)on;
	return 0;
#endif
}

extern "C" int KytyGpuWindowSize(uint32_t* width, uint32_t* height) {
	const auto size = Libs::Graphics::WindowPixels::Get();
	if (size.width == 0) {
		return 0;
	}
	*width  = size.width;
	*height = size.height;
	return 1;
}

extern "C" void KytyGpuListenOptions(KytyGpuOptionListener listener) {
	OptionListener::Set(listener);
}
