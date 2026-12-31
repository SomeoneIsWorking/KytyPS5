// Options changed while the game runs (hybrid/kytyGpuOptions.h): the motion sensors switched while the
// relay reads the pad, and the window's fullscreen state between the options menu, F11 and the desktop.

#include "graphics/host_gpu/renderer/contactShadows.h"
#include "graphics/host_gpu/renderer/frameGenSwitch.h"
#include "graphics/host_gpu/renderer/fsrDeviceNeeds.h"
#include "graphics/host_gpu/renderer/fsrUpscaleSwitch.h"
#include "graphics/presentation/window/fullscreen.h"
#include "hybrid/kytyGpuOptions.h"
#include "hybrid/padMotionRelay.h"
#include "libs/padData.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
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

// The present thread's side of the switch, a frame at a time while the menu's row changes.
void FrameGeneration() {
	using Switch       = Libs::Graphics::Fsr::FrameGenSwitch;
	const auto request = [](uint32_t value) { return KytyGpuSetOption(KYTY_GPU_OPTION_FRAME_GENERATION, value) == 1; };
	std::vector<bool> changes;
	bool              can_generate = true;
	const auto        frame        = [&] {
		(void)Switch::Follow([&](bool on) {
			Check(!Switch::Active(), "no frame is made while it changes over");
			changes.push_back(on);
			return !on || can_generate;
		});
		return Switch::Active();
	};
	Check(!frame() && changes.empty(), "off at start");
	const auto available = [] { return KytyGpuOptionAvailable(KYTY_GPU_OPTION_FRAME_GENERATION) == 1; };
	Check(available(), "the menu offers it");
	Check(request(1) && !Switch::Active(), "a frame being shown is left alone");
	Check(frame() && frame() && changes == std::vector<bool> {true}, "on from the next, set up once");
	(void)request(0);
	Check(!frame() && !frame() && changes == std::vector<bool>({true, false}), "and off");
	(void)request(1);
	(void)request(0);
	Check(!frame() && changes.size() == 2, "there and back between two frames is nothing");

	(void)request(1);
	(void)frame();
	Switch::Fail();
	Check(!frame() && !Switch::Requested(), "failed, it stays off");
	Check(!available(), "and the menu says so");
	can_generate = false;
	(void)request(1);
	Check(!frame() && !Switch::Requested() && !available(), "so does one that cannot be set up");
	can_generate = true;
	(void)request(1);
	Check(frame() && available(), "set up after all, it is offered again");
	Switch::SetUp(false);
	Check(frame() && !available(), "a display it cannot be set up for");
	Switch::SetUp(true);
	(void)request(0);
	Check(!frame() && available(), "does not stand in the way of the next");
	Switch::TakenOver();
	Check(!request(1) && !Switch::Requested() && !available(), "DLSS-G keeps its presents");
}

// The game is up to three frames ahead of the renderer: each frame is drawn as the game made it,
// whenever the change comes.
void Upscaling() {
	using Switch = Libs::Graphics::Fsr::UpscaleSwitch;
	for (const uint32_t first: {0u, 0x7ffffff0u, 0xfffffff0u}) { // the number wraps
		Switch::Start(false);
		std::vector<bool> made;
		uint32_t          drawn = 0;
		bool              on    = false;
		const auto        draw  = [&] {
			const bool wanted = made[drawn];
			Check(!wanted || Switch::Wanted(), "a frame's targets are followed before its upscale");
			Check(Switch::On(first + drawn) == wanted, "a frame is upscaled as it was made");
			++drawn;
		};
		for (uint32_t frame = 0; frame < 200; ++frame) {
			if (frame % 7 == 3 || frame % 11 == 4) {
				on = !on;
				Check(KytyGpuUpscaleFrom(first + frame, on ? 1 : 0) == 1, "the renderer can change it");
			}
			made.push_back(on);
			while (made.size() - drawn > frame % 4) {
				draw();
			}
		}
		while (drawn < made.size()) {
			draw();
		}
		Check(Switch::Wanted() == on, "off, nothing is followed any more");
	}
	Switch::Start(false);
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_FSR_UPSCALING, 1) == 1 && !Switch::On(400) && Switch::Wanted(),
	      "chosen, the frames before its first one are followed");
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_FSR_UPSCALING, 0) == 1 && !Switch::Wanted(), "off again");
	Switch::Start(true);
	Check(Switch::Wanted() && Switch::On(5), "on from the first frame");
	Check(KytyGpuOptionAvailable(KYTY_GPU_OPTION_FSR_UPSCALING) == 1, "the menu offers it");
	Switch::TakenOver();
	Check(KytyGpuOptionAvailable(KYTY_GPU_OPTION_FSR_UPSCALING) == 0, "not beside DLSS");
	Check(KytyGpuUpscaleFrom(6, 0) == 0 && KytyGpuSetOption(KYTY_GPU_OPTION_FSR_UPSCALING, 0) == 0 && Switch::On(6), "DLSS keeps the pass");
}

void ContactShadowPass() {
	using Libs::Graphics::ContactShadows;
	const auto left_out = [] { return ContactShadows::LeavesOut(ContactShadows::ShaderHash); };
	Check(!left_out() && KytyGpuOptionAvailable(KYTY_GPU_OPTION_CONTACT_SHADOWS) == 1, "drawn at start");
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_CONTACT_SHADOWS, 0) == 1 && left_out(), "left out");
	Check(!ContactShadows::LeavesOut(ContactShadows::ShaderHash + 1), "and no other pass");
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_CONTACT_SHADOWS, 1) == 1 && !left_out(), "drawn again");
}

// A start with both on, on a device that cannot run FSR.
void DeviceWithoutFsr() {
	using Upscale  = Libs::Graphics::Fsr::UpscaleSwitch;
	using Generate = Libs::Graphics::Fsr::FrameGenSwitch;
	Upscale::Start(true);
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_FSR_UPSCALING, 1) == 1 && Generate::Request(true), "both asked for");
	Check(!Libs::Graphics::Fsr::DeviceNeeds::Check(true) && Upscale::On(0) && Generate::Requested(), "a device that can leaves both");
	Check(Libs::Graphics::Fsr::DeviceNeeds::Check(false), "one that cannot is worth a line in the log");
	const auto off = [] {
		Check(!Upscale::On(0) && !Upscale::On(500) && !Upscale::Wanted(), "the game's pass draws every frame");
		Check(!Generate::Follow([](bool) { return true; }) && !Generate::Active(), "and no frame is generated");
	};
	off();
	Check(KytyGpuOptionAvailable(KYTY_GPU_OPTION_FSR_UPSCALING) == 0 &&
	          KytyGpuOptionAvailable(KYTY_GPU_OPTION_FRAME_GENERATION) == 0,
	      "the menu offers neither");
	Check(KytyGpuSetOption(KYTY_GPU_OPTION_FSR_UPSCALING, 1) == 0 && KytyGpuUpscaleFrom(400, 1) == 0 &&
	          KytyGpuSetOption(KYTY_GPU_OPTION_FRAME_GENERATION, 1) == 0,
	      "the menu is told that it cannot");
	off();
}

} // namespace

// --device-without-fsr: apart, since a refusal holds to the end of the process.
int main(int argc, char** argv) {
	if (argc == 2 && std::string_view(argv[1]) == "--device-without-fsr") {
		DeviceWithoutFsr();
		std::printf("LiveOptionTests: passed\n");
		return 0;
	}
	MotionSensors(true);
	MotionSensors(false);
	FullscreenState();
	FrameGeneration();
	Upscaling();
	ContactShadowPass();
	Check(KytyGpuSetOption(999, 1) == 0 && KytyGpuOptionAvailable(999) == 0, "an option the renderer does not have");
	std::printf("LiveOptionTests: passed\n");
	return 0;
}
