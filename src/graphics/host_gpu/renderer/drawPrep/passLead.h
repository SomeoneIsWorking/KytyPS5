// KYTY_CP_GAP_STATS=1 with KYTY_CP_PASS_STATS=1: whether a depth-only pass or the G-buffer could be
// committed by a second thread. Per target size and count: the draws that could go there and why
// the others could not, how long a draw is prepared, parsed and admitted before its commit, and
// whether the constants it reads changed between its preparation and its commit. Printed with the
// CpGaps line (CpLead). Also whether a pass's draws, built into one block by other threads, would
// be ready when the command processor reaches it (CpBlock).
#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_PASSLEAD_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_PASSLEAD_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Libs::Graphics::PassLead {

// The largest CPU-dirty read copied into the stream buffer (BufferCache::CACHING_PAGESIZE).
inline constexpr uint64_t SmallRange = 16384;

// Why a draw stays with the command processor.
enum class Back : uint8_t {
	None,
	Indirect,    // its arguments are known only at its turn
	NoPlan,      // no worker prepared it, or its pipeline does not exist yet
	Rejected,    // the preparation did not hold at the commit
	Writes,      // a shader writes a buffer
	ByAddress,   // a shader reads memory by address
	ChipWritten, // a CPU-dirty range the GPU wrote as well
	LargeDirty,  // a CPU-dirty range above SmallRange
	NoBuffer,    // no buffer covers a range that is not stream-copied
	Count
};
inline constexpr size_t   BackCount = static_cast<size_t>(Back::Count);
[[nodiscard]] const char* BackName(Back back) noexcept;

// A read range as the caches have it at the commit.
struct RangeState {
	uint64_t size       = 0;
	bool     cpu_dirty  = false;
	bool     gpu_dirty  = false;
	bool     has_buffer = false;
};
[[nodiscard]] constexpr Back ClassifyRange(const RangeState& range) noexcept {
	if (range.cpu_dirty) {
		if (range.gpu_dirty) {
			return Back::ChipWritten;
		}
		return range.size <= SmallRange ? Back::None : Back::LargeDirty;
	}
	return range.has_buffer ? Back::None : Back::NoBuffer;
}

struct GuestRange {
	uint64_t address = 0;
	uint64_t size    = 0;
};
using ReadGuest = bool (*)(uint64_t address, void* data, uint64_t size);
// One hash per range of at most SmallRange bytes; 0 for a larger, empty or unreadable one.
void HashRanges(std::span<const GuestRange> ranges, ReadGuest read, std::vector<uint64_t>& hashes);

struct ConstantCheck {
	uint32_t checked = 0; // ranges hashed both times
	uint32_t changed = 0;
};
[[nodiscard]] ConstantCheck CompareHashes(std::span<const uint64_t> before,
                                          std::span<const uint64_t> after) noexcept;

// Depth-only passes, and the G-buffer by its number of targets.
inline constexpr uint32_t    GBufferColors = 5;
[[nodiscard]] constexpr bool CountedPass(bool with_depth, uint32_t colors) noexcept {
	return with_depth && (colors == 0 || colors == GBufferColors);
}

struct PassKey {
	uint32_t width  = 0;
	uint32_t height = 0;
	uint32_t colors = 0;

	bool operator==(const PassKey&) const = default;
};

// A draw's times (steady clock, ns).
struct Times {
	uint64_t admitted = 0; // the game handed its submission over
	uint64_t parsed   = 0; // published to the preparation window
	uint64_t prepared = 0; // the preparation is done: the first moment a commit could start
	uint64_t started  = 0; // the commit
	uint64_t ended    = 0;
	// The end of the parser's last wait for the command processor before the draw: a parser no
	// window holds up gets here no earlier.
	uint64_t unblocked  = 0;
	uint64_t prepare_ns = 0; // the preparing thread's time
};

// The threads that build a block: the preparing ones side by side, then one that builds the draws
// in order.
struct BlockThreads {
	uint32_t preparing = 1;    // all of them, the parked ones too: a block's draws come at once
	uint32_t build_ns  = 5000; // a draw, an estimate
};
// A frame's pass as one block. The lead is the time from the moment the block could be started to
// the pass's first commit.
struct BlockFrame {
	int64_t lead_ns    = 0;
	int64_t prepare_ns = 0; // until all draws are prepared
	int64_t build_ns   = 0; // the one thread's time for all draws
	int64_t span_ns    = 0; // the command processor's time from the pass's first commit to its last

	[[nodiscard]] constexpr int64_t Need() const noexcept {
		return prepare_ns > build_ns ? prepare_ns : build_ns;
	}
};
// The largest part of the pass (0 to 1) whose block is ready once the command processor has
// committed the rest of it. The same threads prepare that rest, and do so first.
[[nodiscard]] double ReadyPart(const BlockFrame& frame) noexcept;

struct DrawSample {
	PassKey       key;
	Times         times;
	Back          back     = Back::None;
	bool          textured = false;
	uint32_t      clean    = 0; // ranges bound from a buffer
	uint32_t      copied   = 0; // small CPU-dirty ranges
	ConstantCheck constants;
};

// The GPU thread's account. Frames without a draw of a pass do not count for that pass.
class Ledger {
public:
	void Add(const DrawSample& sample);
	void AddOwnTime(uint64_t ns) noexcept { m_own_ns += ns; }
	void EndFrame();
	void SetBlockThreads(const BlockThreads& threads) noexcept { m_threads = threads; }
	// One line per pass since the last call, which it forgets.
	[[nodiscard]] std::vector<std::string> TakeLines();

private:
	struct Pending {
		Times times;
		Back  back     = Back::None;
		bool  textured = false;
	};
	// Per frame, for CpBlock.
	struct Block {
		BlockFrame admitted; // from the game's submission
		BlockFrame open;     // from the last wait of the parser or the submission
		BlockFrame parsed;   // from the parsing of the first draw as it is today
		int64_t    prepare_ns = 0;
		uint32_t   waits      = 0; // of the parser for the command processor, after the first draw
	};
	struct Lead {
		int64_t sum   = 0;
		int64_t least = INT64_MAX;

		void Add(int64_t value) noexcept {
			sum += value;
			least = value < least ? value : least;
		}
	};
	struct Pass {
		PassKey                         key;
		std::vector<Pending>            frame; // the open frame's draws, in order
		uint64_t                        frames        = 0;
		uint64_t                        draws         = 0;
		uint64_t                        commit_ns     = 0;
		std::array<uint64_t, BackCount> back          = {};
		uint64_t                        textured      = 0; // of the draws with Back::None
		uint64_t                        clean         = 0;
		uint64_t                        copied        = 0;
		uint64_t                        checked       = 0;
		uint64_t                        changed       = 0;
		uint64_t                        changed_draws = 0;
		uint64_t                        age_ns        = 0; // preparation to commit, all draws
		Lead                            prepared;          // of a frame's first draw
		Lead                            parsed;
		Lead                            admitted;
		int64_t                         tail_ns        = 0; // first commit to the last preparation
		int64_t                         saved_ns       = 0;
		int64_t                         saved_plain_ns = 0;
		std::vector<Block>              blocks;
	};
	static constexpr size_t MaxPasses = 8;

	// What the command processor would save in the frame with the eligible draws on a second
	// thread: that thread starts a draw once it is prepared, and the command processor waits at
	// the pass's first draw until the last one is committed.
	[[nodiscard]] static int64_t Saved(std::span<const Pending> draws, bool with_textures) noexcept;
	[[nodiscard]] Block          BlockOf(std::span<const Pending> draws) const noexcept;
	[[nodiscard]] std::string    BlockLine(const Pass& pass) const;

	std::vector<Pass> m_passes;
	uint64_t          m_own_ns = 0; // the counter's own time on this thread
	uint64_t          m_frames = 0;
	BlockThreads      m_threads;
};

} // namespace Libs::Graphics::PassLead

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_PASSLEAD_H_
