// The engine's side of the CpLead lines (passLead.h): what a depth-only draw's slot carries from
// its parsing to its commit, and the classification of its reads at the commit.
#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWLEAD_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWLEAD_H_

#include "graphics/host_gpu/renderer/drawPrep/passLead.h"

#include <cstdint>
#include <vector>

namespace Libs::Graphics {
class BufferCache;
struct DrawIndexArgs;

namespace DrawPrep {

struct BindingPlan;
struct PreparedDraw;

// Written by the thread that owns the slot at the time.
struct LeadNote {
	uint64_t              admitted   = 0;
	uint64_t              parsed     = 0;
	uint64_t              prepared   = 0;
	uint64_t              unblocked  = 0; // the parser's last wait for the GPU thread ended
	uint64_t              prepare_ns = 0;
	std::vector<uint64_t> constants; // per shader buffer (vertex, then pixel stage)
};

[[nodiscard]] bool     LeadEnabled() noexcept;
[[nodiscard]] uint64_t LeadNow() noexcept;

// The preparing thread, once the slot's plan is complete; it began at `start`.
void NoteLeadPrepared(const BindingPlan& plan, uint64_t start, LeadNote& note);

// GPU thread, before the commit: reads the tracker, the page table and guest memory only.
// `indices` is null for a draw without an index buffer.
[[nodiscard]] PassLead::DrawSample ObserveLead(const BufferCache&   cache,
                                               const PreparedDraw&  prepared,
                                               const BindingPlan&   plan,
                                               const DrawIndexArgs* indices, const LeadNote& note);
// GPU thread, inside the commit's CpGaps scope once the draw is recorded.
void FinishLead(PassLead::DrawSample& sample, bool plan_used);

} // namespace DrawPrep
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWLEAD_H_
