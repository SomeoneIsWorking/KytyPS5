#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALESWITCH_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALESWITCH_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Libs::Graphics::Fsr {

// Whether FSR draws the game's temporal upscale (fsrUpscale.h), by the frame number in the pass's
// constants: the game changes its jitter and output size with a frame, which is drawn here later.
class UpscaleSwitch {
public:
	// Before the first frame.
	static void Start(bool on) {
		std::scoped_lock lock(s_mutex);
		s_before = on;
		s_count  = 0;
		s_wanted.store(on, std::memory_order_release);
	}
	// Before the device is made: another upscaler has the pass.
	static void TakenOver() { s_taken_over.store(true, std::memory_order_release); }
	// Any thread: FSR cannot run, the game's pass draws every frame from now on.
	static void Refuse() {
		TakenOver();
		Start(false);
		s_expected.store(false, std::memory_order_release);
	}
	// Any thread. False from the time another upscaler has the pass or FSR cannot run.
	[[nodiscard]] static bool Available() { return !s_taken_over.load(std::memory_order_acquire); }

	// Any thread: frames with it are about to be made, so what the pass needs of a frame is followed already.
	// False: another upscaler has the pass, or the device cannot.
	static bool Expect(bool on) {
		if (s_taken_over.load(std::memory_order_acquire)) {
			return false;
		}
		s_expected.store(on, std::memory_order_release);
		return true;
	}
	// Any thread, before the commands of `frame` arrive. False as for Expect.
	static bool From(uint32_t frame, bool on) {
		if (s_taken_over.load(std::memory_order_acquire)) {
			return false;
		}
		std::scoped_lock lock(s_mutex);
		if (s_count == s_changes.size()) {
			s_before = s_changes.front().on;
			std::move(s_changes.begin() + 1, s_changes.end(), s_changes.begin());
			--s_count;
		}
		s_changes[s_count++] = {frame, on};
		if (on) {
			s_wanted.store(true, std::memory_order_release);
		}
		return true;
	}

	// Render thread, at the pass.
	[[nodiscard]] static bool On(uint32_t frame) {
		std::scoped_lock lock(s_mutex);
		bool             on = s_before;
		size_t           at = 0;
		for (; at < s_count && Reached(frame, s_changes[at].frame); ++at) {
			on = s_changes[at].on;
		}
		if (at == s_count) {
			s_wanted.store(on, std::memory_order_release);
		}
		return on;
	}
	// Whether a frame that is still to be drawn may need FSR.
	[[nodiscard]] static bool Wanted() {
		return s_wanted.load(std::memory_order_acquire) || s_expected.load(std::memory_order_acquire);
	}

private:
	struct Change {
		uint32_t frame;
		bool     on;
	};
	// The number wraps.
	static bool Reached(uint32_t frame, uint32_t change) { return static_cast<int32_t>(frame - change) >= 0; }

	inline static constinit std::mutex            s_mutex;
	inline static constinit std::array<Change, 8> s_changes {}; // more than there are frames under way
	inline static constinit size_t                s_count  = 0;
	inline static constinit bool                  s_before = false;
	inline static constinit std::atomic<bool>     s_wanted {false};
	inline static constinit std::atomic<bool>     s_expected {false};
	inline static constinit std::atomic<bool>     s_taken_over {false};
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRUPSCALESWITCH_H_
