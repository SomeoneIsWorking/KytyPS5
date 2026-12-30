#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_INDEXCLAMP_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_INDEXCLAMP_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Libs::Graphics {

class CommandBuffer;
class RenderContext;
class StreamBuffer;

// The index count of native indirect indexed draws, clamped on the GPU (KYTY_NATIVE_INDEX_CLAMP).
//
// A DrawIndexedIndirect whose argument records a shader wrote takes the native path
// (CommandProcessor::TryDrawIndirectNative -> RenderExecutor::DrawIndirectNative), which used to
// hand the guest's records to vkCmdDrawIndexed{Indirect,IndirectCount} unchanged. The CPU path
// clamps each record's index count to INDEX_BUFFER_SIZE (the start index is not clamped), as the
// PS5 does in hardware, so a record with a count far past the bound index range draws at most
// INDEX_BUFFER_SIZE indices there. Natively such a record ran a draw of up to 4 G indices, which
// can keep the gfx ring busy until the kernel's timeout resets it (issue 0009: amdgpu "ring
// gfx_0.0.0 timeout" with no VM fault, the breadcrumbs naming a native DrawIndex).
//
// Here a helper compute dispatch copies the draw's records (those the draw reads: max_count, or
// min(*count, max_count) for a count buffer) into a host slot with count = min(count,
// INDEX_BUFFER_SIZE), right before the draw, and the draw reads the slot (stride RecordBytes)
// instead; a count buffer stays the guest's. Clamp() is the C++ twin of the shader
// (gpu_index_clamp.comp).
//
// The slot also counts the records that drew (instances and indices nonzero), how many of those
// were clamped and the largest count among them. A completion check adds them to GetTotals(), and
// MaybeLog() prints one line every 10 s while native indexed draws happen:
//   NativeIndexClamp 10s: N native indexed draws, R records drawn, M records clamped (largest
//   count C, INDEX_BUFFER_SIZE S)
// N: native indexed draws recorded in the window (KYTY_NATIVE_INDEX_CLAMP on); R: records that
// drew; M: records whose count exceeded their draw's INDEX_BUFFER_SIZE (the old native path drew
// those past the bound range); C/S: the largest count of the window's records and its draw's
// INDEX_BUFFER_SIZE (C > S means a clamp happened). The counts of a window are those whose
// recording completed in it. The first 16 clamped records are also logged one by one
// ("NativeIndexClamp: clamped ...").
//
// KYTY_NATIVE_INDEX_CLAMP (Live::Switch):
//   unset | 1 | on  clamp (default: the unclamped draw can hang the GPU);
//   0               off: the guest's records are drawn as they are (the old behaviour).
// A draw with more than MaxRecords records takes the CPU path when the clamp is on.
namespace NativeIndexClamp {

[[nodiscard]] bool Enabled();

// Slot layout (dwords): a header of HeaderDwords {records drawn, records clamped, largest count,
// generation, first clamped record (UINT32_MAX: none), its count before the clamp, 0, 0}, then
// max_count records of RecordDwords (DrawIndexedIndirectArgs, count clamped).
inline constexpr uint32_t HeaderDwords          = 8;
inline constexpr uint32_t DrawnWord             = 0;
inline constexpr uint32_t ClampedWord           = 1;
inline constexpr uint32_t LargestWord           = 2;
inline constexpr uint32_t GenerationWord        = 3;
inline constexpr uint32_t FirstClampedWord      = 4;
inline constexpr uint32_t FirstClampedCountWord = 5;
inline constexpr uint32_t RecordDwords          = 5;
inline constexpr uint32_t RecordBytes           = RecordDwords * 4;
inline constexpr uint32_t HeaderBytes           = HeaderDwords * 4;
inline constexpr uint32_t MaxRecords            = 4096;

[[nodiscard]] constexpr uint64_t SlotBytes(uint32_t max_count) {
	return HeaderBytes + uint64_t {max_count} * RecordBytes;
}

struct Inputs {
	uint32_t stride_dwords     = RecordDwords; // guest record stride
	uint32_t max_count         = 1;
	bool     has_count         = false; // drawIndexedIndirectCount: the count is min(*count, max)
	uint32_t index_buffer_size = 0;     // INDEX_BUFFER_SIZE in indices (nonzero)
};

struct Result {
	std::vector<uint32_t> records; // the records the draw reads, count clamped (RecordDwords each)
	uint32_t              drawn   = 0; // records with instances and indices
	uint32_t              clamped = 0; // of those, count > INDEX_BUFFER_SIZE
	uint32_t              largest = 0; // largest count of the drawn records (before the clamp)
	uint32_t              first_clamped       = UINT32_MAX;
	uint32_t              first_clamped_count = 0;

	bool operator==(const Result&) const = default;
};

// The clamp of the records at `args` (words from the first record; `count` is the count buffer's
// value when inputs.has_count), as the CPU path (CommandProcessor::DrawIndirect) clamps them.
[[nodiscard]] Result Clamp(const Inputs& inputs, std::span<const uint32_t> args, uint32_t count);

// Process-wide outcomes since start (tests and the 10 s line read them).
struct Totals {
	std::atomic<uint64_t> draws {0};    // native indexed draws recorded through the clamp
	std::atomic<uint64_t> declined {0}; // more than MaxRecords records: the CPU path drew them
	std::atomic<uint64_t> checks {0};   // completion checks run
	std::atomic<uint64_t> drawn {0};
	std::atomic<uint64_t> clamped {0};
	std::atomic<uint64_t> stale {0};
};
[[nodiscard]] Totals& GetTotals();

// Prints the 10 s line when a window with native indexed draws has ended. Called by the GPU thread
// (Record) and the completion checks.
void MaybeLog();

// Owned by the RenderExecutor; GPU thread except the completion checks.
class Converter {
public:
	explicit Converter(RenderContext& context);
	~Converter();
	Converter(const Converter&)            = delete;
	Converter& operator=(const Converter&) = delete;

	struct Slot {
		vk::Buffer buffer     = nullptr;
		uint64_t   offset     = 0; // bytes, in `buffer`
		uint32_t   max_count  = 0;
		uint32_t   generation = 0;

		[[nodiscard]] uint64_t RecordsOffset() const { return offset + HeaderBytes; }
	};

	// Preparation phase: may submit the recording (ring wrap), like any stream allocation.
	[[nodiscard]] Slot Reserve(uint32_t max_count);
	// Ends the active rendering instance and records the clamp of the records at
	// (args, args_offset) (count at (count, count_offset) when inputs.has_count) into `slot`,
	// ordered after every earlier write (the batched barrier the dispatch flushes) and before the
	// draw's indirect reads and a host read (requested, recorded at the draw's BeginRendering).
	// Queues the completion check; args_addr only names the draw in the log.
	void Record(CommandBuffer& buffer, const Slot& slot, const Inputs& inputs, vk::Buffer args,
	            uint64_t args_offset, vk::Buffer count, uint64_t count_offset, uint64_t args_addr);

	// Tests: the slot's words once its recording has completed.
	[[nodiscard]] std::vector<uint32_t> ReadSlot(const Slot& slot) const;

private:
	void Initialize();
	void Check(const Slot& slot, const Inputs& inputs, uint64_t args_addr);

	RenderContext&                m_context;
	vk::DescriptorSetLayout       m_descriptors = nullptr;
	vk::PipelineLayout            m_layout      = nullptr;
	vk::Pipeline                  m_pipeline    = nullptr;
	std::unique_ptr<StreamBuffer> m_ring;
	uint32_t                      m_generation = 0;
};

} // namespace NativeIndexClamp
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_INDEXCLAMP_H_
