// Options changed while the game runs (hybrid/kytyGpuOptions.h): the motion sensors switched while the
// relay reads the pad, and the window's fullscreen state between the options menu, F11 and the desktop.

#include "graphics/presentation/window/fullscreen.h"
#include "hybrid/kytyGpuOptions.h"
#include "hybrid/padMotionRelay.h"
#include "libs/padData.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "LiveOptionTests: failed: %s\n", text);
		std::fflush(stderr);
		std::abort();
	}
}

// The pad's tilt about x as the host's pad library has it, from what the relay publishes every 4 ms.
class Host {
public:
	// The pad is held at `tilt`; it has a gyroscope or reports its orientation only.
	bool Step(float tilt, bool gyroscope) {
		constexpr float seconds = 0.004f;
		m_now += std::chrono::milliseconds(4);
		Libs::Controller::PadData data {};
		data.orientation_x      = std::sin(tilt / 2);
		data.orientation_w      = std::cos(tilt / 2);
		data.acceleration_y     = std::cos(tilt);
		data.acceleration_z     = std::sin(tilt);
		data.angular_velocity_x = gyroscope ? (tilt - m_pad) / seconds : 0.0f;
		m_pad                   = tilt;
		const auto motion       = m_relay.Next(data, m_now);
		if (motion) {
			tilted += motion->angular_velocity[0] * seconds;
			gravity_y = motion->acceleration[1];
			gravity_z = motion->acceleration[2];
		}
		return motion.has_value();
	}
	float tilted    = 0;
	float gravity_y = 0;
	float gravity_z = 0;

private:
	Hybrid::PadMotionRelay                m_relay;
	std::chrono::steady_clock::time_point m_now;
	float                                 m_pad = 0;
};

void MotionSensors(bool gyroscope) {
	Host host;
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_MOTION_CONTROLS, 0) == 1, "the renderer has the option");
	Check(!host.Step(0.2f, gyroscope), "nothing reaches the game while the sensors are off");

	(void)KytyGpuSetOption(KYTY_GPU_OPTION_MOTION_CONTROLS, 1);
	(void)host.Step(0.2f, gyroscope);
	for (int step = 1; step <= 100; ++step) {
		(void)host.Step(0.2f + 0.01f * static_cast<float>(step), gyroscope);
	}
	Check(std::fabs(host.tilted - 1.0f) < 0.02f, "switched on, the game follows the pad");
	Check(host.gravity_z > 5.0f, "and its weight");

	// Off while the pad is still held tilted.
	(void)KytyGpuSetOption(KYTY_GPU_OPTION_MOTION_CONTROLS, 0);
	int steps = 0;
	while (host.Step(1.2f, gyroscope)) {
		Check(++steps < 250, "the pad comes to rest within a second");
	}
	Check(std::fabs(host.tilted) < 0.02f, "switched off, the game's pad is level");
	Check(host.gravity_z == 0.0f && host.gravity_y > 9.0f, "and at rest");

	(void)KytyGpuSetOption(KYTY_GPU_OPTION_MOTION_CONTROLS, 1);
	Check(host.Step(1.2f, gyroscope) && std::fabs(host.tilted) < 0.02f, "switched on again without a jump");
	(void)KytyGpuSetOption(KYTY_GPU_OPTION_MOTION_CONTROLS, 0);
}

// A window that follows after a while, as a desktop's does.
struct Window {
	inline static std::vector<bool> asked;
	inline static std::vector<uint32_t> told;

	static void Follow() {
		const auto changes = std::move(asked);
		asked.clear();
		for (const bool fullscreen: changes) {
			Libs::Graphics::Fullscreen::Changed(fullscreen);
		}
	}
};

void FullscreenState() {
	using Libs::Graphics::Fullscreen;
	const auto request = [](uint32_t value) { (void)KytyGpuSetOption(KYTY_GPU_OPTION_FULLSCREEN, value); };
	KytyGpuListenOptions([](uint32_t option, uint32_t value) {
		Check(option == KYTY_GPU_OPTION_FULLSCREEN, "the option that changed");
		Window::told.push_back(value);
	});
	request(1);
	Fullscreen::Attach([](bool fullscreen) { Window::asked.push_back(fullscreen); }, false);
	Check(Window::asked == std::vector<bool> {true}, "asked before there is a window");
	Window::Follow();
	Check(Window::told.empty(), "the menu is not told of its own change");

	Fullscreen::Toggle();
	Window::Follow();
	Check(Window::told == std::vector<uint32_t> {0}, "F11 reaches the menu");
	request(0);
	Check(Window::asked.empty(), "a value the window has asks nothing");

	Fullscreen::Changed(true);
	Check(Window::told == std::vector<uint32_t>({0, 1}), "so does the desktop's change");

	// F11 and at once the row, the window follows both later.
	Fullscreen::Toggle();
	request(1);
	Window::Follow();
	Fullscreen::Toggle();
	Check(Window::asked == std::vector<bool> {false}, "the last change wins, and F11 leaves it");
	Window::Follow();
	Check(Window::told.back() == 0, "and is told");
	Fullscreen::Detach();
	request(1);
	Check(Window::asked.empty(), "a window that is gone is left alone");
}

} // namespace

int main() {
	MotionSensors(true);
	MotionSensors(false);
	FullscreenState();
	Check(KytyGpuSetOption(999, 1) == 0, "an option the renderer does not have");
	std::printf("LiveOptionTests: passed\n");
	return 0;
}
