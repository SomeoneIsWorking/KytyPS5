#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_DRAWLEAVEOUT_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_DRAWLEAVEOUT_H_

// A replay without some passes' indexed draws (KYTY_CP_REPLAY_LEAVE_OUT, kytyGpuCpReplay.cpp): the
// parser drops them before the draw's op exists, which shows what they cost the command processor.
// Only a replay sets it.

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Libs::Graphics {

namespace HW {
class Context;
} // namespace HW

namespace CpCapture {

class DrawLeaveOut {
public:
	// Draws with a depth target of this size and this many colour targets they may write.
	struct Pass {
		uint32_t colors = 0;
		uint32_t width  = 0;
		uint32_t height = 0;

		bool operator==(const Pass&) const = default;
	};

	// "<colours>@<width>x<height>,..."; nothing when the text is not such a list.
	[[nodiscard]] static std::optional<std::vector<Pass>> Parse(const std::string& text);
	// Before the first submission.
	void Set(const std::vector<Pass>& passes);

	// The draw with these registers is left out; `count` adds it to the pass's total.
	[[nodiscard]] bool Drops(const HW::Context& registers, bool count) {
		return m_on.load(std::memory_order_relaxed) && Matches(registers, count);
	}
	// One line per pass with the draws left out.
	void Print() const;

private:
	struct Entry {
		Pass                  pass;
		std::atomic<uint64_t> draws {0};
	};

	[[nodiscard]] bool Matches(const HW::Context& registers, bool count);

	std::vector<Entry> m_entries;
	std::atomic<bool>  m_on {false};
};

inline DrawLeaveOut g_draw_leave_out;

} // namespace CpCapture
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_DRAWLEAVEOUT_H_
