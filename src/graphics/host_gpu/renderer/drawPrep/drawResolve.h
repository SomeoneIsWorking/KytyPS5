#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWRESOLVE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWRESOLVE_H_

#include "graphics/host_gpu/coherenceLog.h"

#include <atomic>
#include <cstdint>

// Draw resolution (docs/DRAW-RESOLVE.md, stage 2): the DrawPrep worker that
// planned a draw's bindings also looks up the buffer covering each V# range
// (BufferCache::FindBufferShared), with Coherence::g_structure_log's generation read first, and
// the range's MemoryTracker::CleanSignature. The command processor takes a looked-up buffer in
// FindBuffers where the structure log shows no buffer registered or unregistered over the range
// since that generation, and binds it for a read binding in RebindBuffers where, besides, the
// range's signature still equals the clean one (BufferCache::ObtainResolvedRead); anything else
// runs the normal lookup at the same point. Each binding is certified where its normal lookup would run, so
// lookups of earlier bindings that create or join buffers are seen.
// KYTY_DRAW_RESOLVE_VERIFY=1|exit: the normal lookup runs as well and decides; a different buffer,
// offset or descriptor is a mismatch (logged, counted; exit stops).
namespace Libs::Graphics {

class BufferCache;
struct GraphicContext;

namespace DrawPrep {

struct BindingPlan;
struct BufferResolution;
struct PreparedDraw;
struct BindingPlanContext;

// 0 off, 1 count/log, 2 exit on the first mismatch.
[[nodiscard]] int ResolveVerifyMode();

// Process-wide totals (relaxed; the worker counts lookups, the command processor the rest).
struct ResolveTotals {
	std::atomic<uint64_t> looked_up {0};        // ranges a worker looked up
	std::atomic<uint64_t> found {0};            // of those, covered by a registered buffer
	std::atomic<uint64_t> find_taken {0};       // FindBuffers used the worker's buffer
	std::atomic<uint64_t> read_taken {0};       // RebindBuffers bound it
	std::atomic<uint64_t> structure_stale {0};  // the structure log met the range
	std::atomic<uint64_t> read_unclean {0};     // not seen clean, or touched since: normal lookup
	std::atomic<uint64_t> verify_checks {0};
	std::atomic<uint64_t> verify_mismatches {0};
	std::atomic<uint64_t> verify_raced {0}; // a CPU fault after the resolved check: not compared
	// Verify mode, of read_unclean: no clean signature from the worker, or one that moved since;
	// and those with no CPU-dirty page at the command processor (region-serial false positives).
	std::atomic<uint64_t> unclean_unseen {0};
	std::atomic<uint64_t> unclean_moved {0};
	std::atomic<uint64_t> unclean_clean {0};
};
[[nodiscard]] ResolveTotals& GetResolveTotals();

// Preparing thread, after ComputeBindingPlan: looks up the plan's ranges, and builds the plain
// read bindings' descriptors and offset adjustments (stage 3), from `prepared`'s programs
// (DrawPrep#k threads only; elsewhere the plan keeps no resolution).
void ResolveBuffers(const BindingPlanContext& context, const PreparedDraw& prepared,
                    BindingPlan& plan);
// KYTY_DRAW_RESOLVE_PAYLOAD (stage 3 development switch, default on).
[[nodiscard]] bool ResolvePayloadEnabled();
// A DrawPrep#k thread that is ending.
void LeaveResolveWorker();

// Command processor: no buffer was registered or unregistered over `range` since the resolution's
// structure generation. Counts a stale answer.
[[nodiscard]] bool ResolutionHolds(BufferResolution& resolution, Coherence::Range range);

// A verify-mode mismatch for the binding of guest [address, address + size): counted, the first 32
// printed ("DrawResolveVerify: ..."), and fatal with KYTY_DRAW_RESOLVE_VERIFY=exit.
void ReportResolveMismatch(const char* item, uint64_t address, uint64_t size);
// "DrawResolve adoption: ..." with the totals (the CP replay prints it at idle).
void ReportResolveTotals();
// Command processor, after each commit: "DrawResolve adoption 10s: ..." every 10 s.
void PrintResolveSummary();

} // namespace DrawPrep
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWRESOLVE_H_
