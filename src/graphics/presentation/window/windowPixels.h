#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWPIXELS_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWPIXELS_H_

#include <atomic>
#include <cstdint>

namespace Libs::Graphics {

// The game window's drawable size, for threads other than the window's.
class WindowPixels {
public:
	struct Size {
		uint32_t width;
		uint32_t height;
	};
	static void Set(Size size) { s_size.store(size, std::memory_order_relaxed); }
	// 0x0 before there is a window; a minimized one keeps its size.
	[[nodiscard]] static Size Get() { return s_size.load(std::memory_order_relaxed); }

private:
	inline static std::atomic<Size> s_size {};
	static_assert(std::atomic<Size>::is_always_lock_free);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWPIXELS_H_
