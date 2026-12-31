#include "graphics/host_gpu/renderer/drawPrep/drawLead.h"

#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/drawPrep/bindingPlan.h"
#include "graphics/host_gpu/renderer/drawPrep/cpGaps.h"
#include "graphics/host_gpu/renderer/drawPrep/drawPrep.h"
#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "kernel/memory.h"

#include <algorithm>

namespace Libs::Graphics::DrawPrep {

static_assert(PassLead::SmallRange == BufferCache::CACHING_PAGESIZE);

namespace {

using PassLead::Back;

bool DepthOnly(const BindingPlan& plan) {
	return plan.valid && plan.pipeline != nullptr && plan.targets.with_depth &&
	       plan.targets.color_count == 0;
}

void AppendRanges(const StagePlan& stage, std::vector<PassLead::GuestRange>& ranges) {
	for (const auto& range: stage.ranges) {
		ranges.push_back({range.address, range.size});
	}
}

// The shader buffers of both stages; false when the plan does not know them.
bool ShaderRanges(const BindingPlan& plan, std::vector<PassLead::GuestRange>& ranges) {
	ranges.clear();
	if (!plan.vertex.ranges_valid || (plan.pixel_active && !plan.pixel.ranges_valid)) {
		return false;
	}
	AppendRanges(plan.vertex, ranges);
	if (plan.pixel_active) {
		AppendRanges(plan.pixel, ranges);
	}
	return true;
}

Back ClassifyProgram(const ShaderRecompiler::IR::CompiledShaderInfo& program) {
	const auto& info = program.info;
	if (info.bda_writes ||
	    std::ranges::any_of(info.buffers, [](const auto& b) { return b.written; }) ||
	    std::ranges::any_of(info.images, [](const auto& i) { return i.written; })) {
		return Back::Writes;
	}
	return info.uses_dma ? Back::ByAddress : Back::None;
}

// Counts the range; the reason it holds the draw back, if any.
Back ClassifyRead(const BufferCache& cache, PassLead::GuestRange range,
                  PassLead::DrawSample& sample) {
	if (range.address == 0 || range.size == 0) {
		return Back::None;
	}
	MemoryTracker::DirtyState dirty;
	if (!cache.Tracker().QueryDirtyRelaxed(range.address, range.size, dirty)) {
		dirty = {.cpu = true, .gpu = false}; // a region not tracked yet starts CPU-dirty
	}
	BufferId   id;
	const auto back = PassLead::ClassifyRange(
	    {.size       = range.size,
		 .cpu_dirty  = dirty.cpu,
		 .gpu_dirty  = dirty.gpu,
		 .has_buffer = cache.FindBufferShared(range.address, range.size, id) != nullptr});
	if (back == Back::None) {
		(dirty.cpu ? sample.copied : sample.clean)++;
	}
	return back;
}

uint64_t IndexBytes(const DrawIndexArgs& args) {
	uint64_t count = args.index_count;
	for (const auto& range: args.ranges) {
		count = std::max<uint64_t>(count, uint64_t {range.first_index} + range.index_count);
	}
	return count * IndexElementSize(args.index_type_and_size);
}

} // namespace

bool LeadEnabled() noexcept {
	return CpGaps::Enabled() && CpGaps::PassStatsEnabled();
}

uint64_t LeadNow() noexcept {
	return CpGaps::SteadyNs();
}

void NoteLeadPrepared(const BindingPlan& plan, uint64_t start, LeadNote& note) {
	note.prepared   = LeadNow();
	note.prepare_ns = note.prepared - start;
	note.constants.clear();
	static thread_local std::vector<PassLead::GuestRange> ranges;
	if (DepthOnly(plan) && ShaderRanges(plan, ranges)) {
		PassLead::HashRanges(ranges, LibKernel::Memory::TryReadBackingDirect, note.constants);
	}
}

PassLead::DrawSample ObserveLead(const BufferCache& cache, const PreparedDraw& prepared,
                                 const BindingPlan& plan, const DrawIndexArgs* indices,
                                 const LeadNote& note) {
	PassLead::DrawSample sample;
	sample.times = {.admitted   = note.admitted,
	                .parsed     = note.parsed,
	                .prepared   = note.prepared,
	                .unblocked  = note.unblocked,
	                .prepare_ns = note.prepare_ns};
	sample.back  = Back::NoPlan;
	static thread_local std::vector<PassLead::GuestRange> ranges;
	if (DepthOnly(plan) && plan.vertex_ranges.valid && ShaderRanges(plan, ranges)) {
		static thread_local std::vector<uint64_t> constants;
		PassLead::HashRanges(ranges, LibKernel::Memory::TryReadBackingDirect, constants);
		sample.constants = PassLead::CompareHashes(note.constants, constants);

		const auto& vertex = *prepared.vertex_info.stage.program;
		sample.back        = ClassifyProgram(vertex);
		sample.textured    = !vertex.info.images.empty();
		if (plan.pixel_active) {
			const auto& pixel = *prepared.pixel_info.stage.program;
			sample.back       = sample.back != Back::None ? sample.back : ClassifyProgram(pixel);
			sample.textured   = sample.textured || !pixel.info.images.empty();
		}
		for (uint32_t i = 0; i < plan.vertex_ranges.merged_count; i++) {
			const auto& merged = plan.vertex_ranges.merged[i];
			ranges.push_back({merged.base_address, merged.requested_end - merged.base_address});
		}
		if (indices != nullptr) {
			ranges.push_back(
			    {reinterpret_cast<uint64_t>(indices->index_addr), IndexBytes(*indices)});
		}
		for (const auto& range: ranges) {
			const auto back = ClassifyRead(cache, range, sample);
			sample.back     = sample.back != Back::None ? sample.back : back;
		}
	}
	sample.times.started = LeadNow();
	return sample;
}

void FinishLead(PassLead::DrawSample& sample, bool plan_used) {
	auto*       state = CpGaps::t_state;
	const auto* pass  = CpGaps::CurrentDrawPassSample();
	// Depth-only passes, and the G-buffer by its number of targets.
	constexpr uint32_t GBufferColors = 5;
	if (state == nullptr || pass == nullptr || pass->key.width == 0 ||
	    (pass->key.colors != 0 && pass->key.colors != GBufferColors) ||
	    pass->key.depth_format == 0) {
		return;
	}
	sample.key         = {pass->key.width, pass->key.height, pass->key.colors};
	sample.times.ended = LeadNow();
	if (sample.back != Back::Indirect && sample.back != Back::NoPlan && !plan_used) {
		sample.back = Back::Rejected;
	}
	state->lead.Add(sample);
}

} // namespace Libs::Graphics::DrawPrep
