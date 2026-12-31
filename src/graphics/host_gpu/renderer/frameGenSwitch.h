#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FRAMEGENSWITCH_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FRAMEGENSWITCH_H_

#include <atomic>

namespace Libs::Graphics::Fsr {

// Whether FSR makes frames (fsr.h). Asked for by the environment at start and by the game's options
// menu later; the present thread follows between two game frames.
class FrameGenSwitch {
public:
	// Any thread. False: another feature has the presents (TakenOver) or the device cannot (Refuse), nothing changes.
	static bool Request(bool on) {
		if (s_taken_over.load(std::memory_order_acquire)) {
			return false;
		}
		s_requested.store(on, std::memory_order_release);
		return true;
	}
	// Before the device is made: DLSS-G or the low latency mode counts and paces the presents in its own way.
	static void               TakenOver() { s_taken_over.store(true, std::memory_order_release); }
	// Before the first present: this device cannot run FSR.
	static void Refuse() {
		TakenOver();
		s_requested.store(false, std::memory_order_release);
	}
	// Any thread. False while another feature has the presents or frames cannot be made (Fail, SetUp).
	[[nodiscard]] static bool Available() {
		return !s_taken_over.load(std::memory_order_acquire) && !s_failed.load(std::memory_order_acquire);
	}
	// Present thread: whether FSR could be set up for the display there is now.
	static void               SetUp(bool ready) { s_failed.store(!ready, std::memory_order_release); }
	[[nodiscard]] static bool Requested() { return s_requested.load(std::memory_order_acquire); }
	[[nodiscard]] static bool Active() { return s_active.load(std::memory_order_acquire); }

	// Present thread. Whether it has to change over: `change(on)` with the frames of before finished,
	// false when frames cannot be made.
	template <typename Change>
	static bool Follow(const Change& change) {
		const bool on = Requested();
		if (on == Active()) {
			return false;
		}
		if (!on) {
			s_active.store(false, std::memory_order_release);
		}
		if (!change(on)) {
			Fail(on);
		} else if (on) {
			SetUp(true);
			s_active.store(true, std::memory_order_release);
		}
		return true;
	}
	// Frames can no longer be made: off until it is asked for again.
	static void Fail(bool asked = true) {
		if (asked) {
			SetUp(false);
		}
		s_active.store(false, std::memory_order_release);
		(void)s_requested.compare_exchange_strong(asked, false);
	}

private:
	inline static constinit std::atomic<bool> s_requested {false};
	inline static constinit std::atomic<bool> s_active {false};
	inline static constinit std::atomic<bool> s_taken_over {false};
	inline static constinit std::atomic<bool> s_failed {false};
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FRAMEGENSWITCH_H_
