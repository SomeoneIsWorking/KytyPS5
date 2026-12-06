#include "graphics/host_gpu/renderer/drawPrep/drawResolve.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/paceLog.h"
#include "common/readerEpochs.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/drawPrep/bindingPlan.h"
#include "graphics/host_gpu/renderer/drawPrep/drawPrep.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/shader/recompiler/ir/passes/BindingLayout.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

namespace Libs::Graphics::DrawPrep {

namespace {

ResolveTotals g_totals;

// The DrawPrep#k thread's reader slot in the buffer cache's epochs (registered on first use, and
// again for a new epochs instance).
thread_local Common::ReaderEpochs* t_epochs    = nullptr;
thread_local uint64_t              t_epochs_id = 0;
thread_local uint32_t              t_slot      = Common::ReaderEpochs::NoSlot;

bool EnterReader(Common::ReaderEpochs& epochs) {
	if (t_epochs_id != epochs.Id()) {
		t_slot      = epochs.Register();
		t_epochs    = &epochs;
		t_epochs_id = epochs.Id();
	}
	return t_slot != Common::ReaderEpochs::NoSlot;
}

// KYTY_DRAW_RESOLVE_PAYLOAD=0: the command processor builds resolved read descriptors itself
// (stage 3 development switch, for the bench comparison).
bool PayloadEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	return Common::Once(enabled_once, [] {
		       const auto* value = std::getenv("KYTY_DRAW_RESOLVE_PAYLOAD");
		       return int64_t {value == nullptr || std::strcmp(value, "0") != 0 ? 1 : 0};
	       }) != 0;
}

// Stage 3: binding i's descriptor and offset adjustment from `buffer`, the adjustment packed where
// RebindBuffers packs it.
void ResolveRead(const GraphicContext& graphics, const ShaderRecompiler::IR::BindingLayout& layout,
                 const Buffer& buffer, const StagePlan::Range& range, uint32_t i,
                 bool uniform_view, StagePlan& stage) {
	auto&      read  = stage.buffer_reads[i];
	const auto dword = layout.memory_offset_dword + i / 4u;
	if ((stage.shader_data_valid && dword >= stage.shader_data.size()) ||
	    !ReadBindingDescriptor(graphics, buffer, range.address, range.size, uniform_view,
	                           read.descriptor, read.offset)) {
		return;
	}
	if (stage.shader_data_valid) {
		stage.shader_data[dword] |= read.offset << ((i % 4u) * 8u);
	}
	stage.buffer_reads_mask |= uint64_t {1} << i;
}

void ResolveStage(const BufferCache& cache, const GraphicContext& graphics,
                  const ShaderRecompiler::IR::CompiledShaderInfo& program, uint64_t read_limit,
                  bool payload, StagePlan& stage, BufferResolution& resolution) {
	stage.buffer_ids.assign(stage.ranges.size(), {});
	stage.buffer_clean.assign(stage.ranges.size(), 0);
	stage.buffer_reads_mask = 0;
	payload = payload && program.info.buffers.size() == stage.ranges.size();
	if (payload) {
		stage.buffer_reads.resize(stage.ranges.size());
	}
	const auto* uniform_binding = ShaderRecompiler::IR::FindBinding(
	    program.bindings, ShaderRecompiler::IR::DescriptorBindingKind::UniformBuffers);
	// Sorted (BindingLayout), walked beside the ranges as RebindBuffers does.
	const std::span<const uint32_t> uniform_indices =
	    uniform_binding != nullptr ? std::span<const uint32_t>(uniform_binding->resources)
	                               : std::span<const uint32_t>();
	size_t   next_uniform = 0;
	uint64_t looked_up    = 0;
	uint64_t found        = 0;
	for (uint32_t i = 0; i < stage.ranges.size(); i++) {
		const auto& range = stage.ranges[i];
		const bool  uniform_view =
		    next_uniform < uniform_indices.size() && uniform_indices[next_uniform] == i;
		next_uniform += uniform_view ? 1u : 0u;
		// Null bindings, and ranges FindBuffers would clamp first, stay with it.
		if (range.address == 0 || range.size == 0 || range.size > read_limit) {
			continue;
		}
		looked_up++;
		BufferId    id;
		const auto* buffer = cache.FindBufferShared(range.address, range.size, id);
		if (buffer == nullptr) {
			continue;
		}
		found++;
		stage.buffer_ids[i]   = id;
		stage.buffer_clean[i] = cache.Tracker().CleanSignature(range.address, range.size);
		resolution.ranges.push_back(Coherence::MakeRange(range.address, range.size));
		if (payload && i < 64u && IsPlainReadBinding(program.info.buffers[i])) {
			ResolveRead(graphics, program.bindings, *buffer, range, i, uniform_view, stage);
		}
	}
	g_totals.looked_up.fetch_add(looked_up, std::memory_order_relaxed);
	g_totals.found.fetch_add(found, std::memory_order_relaxed);
}

} // namespace

int ResolveVerifyMode() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<int>(Common::Once(mode_once, [] {
		const auto* value = std::getenv("KYTY_DRAW_RESOLVE_VERIFY");
		if (value == nullptr || *value == '\0' || std::strcmp(value, "0") == 0) {
			return int64_t {0};
		}
		return int64_t {std::strcmp(value, "exit") == 0 ? 2 : 1};
	}));
}

ResolveTotals& GetResolveTotals() {
	return g_totals;
}

bool ResolvePayloadEnabled() {
	return PayloadEnabled();
}

void ResolveBuffers(const BindingPlanContext& context, const PreparedDraw& prepared,
                    BindingPlan& plan) {
	auto& resolution = plan.buffers;
	resolution.Reset();
	if (!plan.valid || context.buffers == nullptr || !plan.vertex.ranges_valid ||
	    (plan.pixel_active && !plan.pixel.ranges_valid)) {
		return;
	}
	const auto& cache = *context.buffers;
	if (!EnterReader(cache.Readers())) {
		return;
	}
	const auto                        read_limit = UnboundedReadLimit(*context.graphics);
	const Common::ReaderEpochs::Scope scope(*t_epochs, t_slot);
	// Before the first lookup: every change of the page table after it is in the log past it.
	resolution.structure_generation = Coherence::g_structure_log.Generation();
	const bool payload = PayloadEnabled();
	ResolveStage(cache, *context.graphics, *prepared.vertex_info.stage.program, read_limit, payload,
	             plan.vertex, resolution);
	if (plan.pixel_active) {
		ResolveStage(cache, *context.graphics, *prepared.pixel_info.stage.program, read_limit,
		             payload, plan.pixel, resolution);
	}
	auto& ranges = resolution.ranges;
	std::sort(ranges.begin(), ranges.end(),
	          [](const Coherence::Range& a, const Coherence::Range& b) { return a.begin < b.begin; });
	size_t merged = 0;
	for (const auto& range: ranges) {
		if (merged != 0 && range.begin <= ranges[merged - 1].end) {
			ranges[merged - 1].end = std::max(ranges[merged - 1].end, range.end);
		} else {
			ranges[merged++] = range;
		}
	}
	ranges.resize(merged);
	resolution.certified    = resolution.structure_generation;
	resolution.ranges_clean = true;
	resolution.valid        = true;
}

void LeaveResolveWorker() {
	if (t_epochs != nullptr && t_slot != Common::ReaderEpochs::NoSlot) {
		t_epochs->Unregister(t_slot);
	}
	t_epochs    = nullptr;
	t_epochs_id = 0;
	t_slot      = Common::ReaderEpochs::NoSlot;
}

bool ResolutionHolds(BufferResolution& resolution, Coherence::Range range) {
	const auto& log = Coherence::g_structure_log;
	const auto  now = log.Generation();
	// Usually nothing was logged since the last certification, or nothing over any range.
	if (resolution.ranges_clean && now > resolution.certified) {
		if (log.Check(resolution.certified, now, resolution.ranges, true).result ==
		    Coherence::CheckResult::Clean) {
			resolution.certified = now;
		} else {
			resolution.ranges_clean = false;
		}
	}
	const bool holds =
	    resolution.ranges_clean ||
	    log.Check(resolution.structure_generation, now, std::span {&range, 1}).result ==
	        Coherence::CheckResult::Clean;
	if (!holds) {
		g_totals.structure_stale.fetch_add(1, std::memory_order_relaxed);
	}
	return holds;
}

void ReportResolveMismatch(const char* item, uint64_t address, uint64_t size) {
	g_totals.verify_mismatches.fetch_add(1, std::memory_order_relaxed);
	static std::atomic<uint32_t> printed {0};
	if (printed.fetch_add(1, std::memory_order_relaxed) < 32) {
		std::printf("DrawResolveVerify: the resolved %s differs from the normal lookup's (guest 0x%" PRIx64
		            " size 0x%" PRIx64 ")\n",
		            item, address, size);
	}
	if (ResolveVerifyMode() == 2) {
		EXIT("DrawResolveVerify: the resolved %s differs from the normal lookup's\n", item);
	}
}

namespace {

struct ResolveCounts {
	uint64_t looked_up = 0, found = 0, find_taken = 0, read_taken = 0, structure_stale = 0,
	         read_unclean = 0, verify_checks = 0, verify_mismatches = 0, verify_raced = 0,
	         unclean_unseen = 0, unclean_moved = 0, unclean_clean = 0;
};

ResolveCounts LoadTotals() {
	const auto load = [](const std::atomic<uint64_t>& value) {
		return value.load(std::memory_order_relaxed);
	};
	return {load(g_totals.looked_up),     load(g_totals.found),
	        load(g_totals.find_taken),    load(g_totals.read_taken),
	        load(g_totals.structure_stale), load(g_totals.read_unclean),
	        load(g_totals.verify_checks), load(g_totals.verify_mismatches),
	        load(g_totals.verify_raced),    load(g_totals.unclean_unseen),
	        load(g_totals.unclean_moved),   load(g_totals.unclean_clean)};
}

void PrintCounts(const char* label, const ResolveCounts& now, const ResolveCounts& since) {
	std::printf("DrawResolve adoption%s: %" PRIu64 " ranges looked up, %" PRIu64 " found, %" PRIu64
	            " taken by FindBuffers, %" PRIu64 " bound as reads, %" PRIu64
	            " structure-stale, %" PRIu64 " not clean; verify %" PRIu64 " checks, %" PRIu64
	            " mismatches, %" PRIu64 " raced by a fault; not clean: %" PRIu64 " unseen, %" PRIu64
	            " moved, %" PRIu64 " clean at commit\n",
	            label, now.looked_up - since.looked_up, now.found - since.found,
	            now.find_taken - since.find_taken, now.read_taken - since.read_taken,
	            now.structure_stale - since.structure_stale, now.read_unclean - since.read_unclean,
	            now.verify_checks - since.verify_checks,
	            now.verify_mismatches - since.verify_mismatches, now.verify_raced - since.verify_raced,
	            now.unclean_unseen - since.unclean_unseen, now.unclean_moved - since.unclean_moved,
	            now.unclean_clean - since.unclean_clean);
}

constexpr uint64_t SummaryIntervalNs = 10'000'000'000ull;

// Command processor only.
struct Summary {
	uint64_t      last_ns = 0;
	uint32_t      calls   = 0;
	ResolveCounts last;
};
Summary g_summary;

} // namespace

void ReportResolveTotals() {
	PrintCounts("", LoadTotals(), ResolveCounts {});
}

void PrintResolveSummary() {
	// The clock is read every 256th call (once per draw; the line is due every 10 s).
	if (g_summary.last_ns != 0 && (++g_summary.calls & 255u) != 0) {
		return;
	}
	const auto now_ns = PaceLog::NowNs();
	if (g_summary.last_ns != 0 && now_ns - g_summary.last_ns < SummaryIntervalNs) {
		return;
	}
	const auto now = LoadTotals();
	if (g_summary.last_ns != 0) {
		PrintCounts(" 10s", now, g_summary.last);
	}
	g_summary.last_ns = now_ns;
	g_summary.last    = now;
}

} // namespace Libs::Graphics::DrawPrep
