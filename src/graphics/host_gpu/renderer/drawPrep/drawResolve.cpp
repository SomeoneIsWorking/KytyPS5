#include "graphics/host_gpu/renderer/drawPrep/drawResolve.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/readerEpochs.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/drawPrep/bindingPlan.h"
#include "graphics/host_gpu/renderer/drawPrep/drawPrep.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics::DrawPrep {

namespace {

ResolveTotals g_totals;

// The DrawPrep#k thread's reader slot in the buffer cache's epochs (registered on first use).
thread_local Common::ReaderEpochs* t_epochs = nullptr;
thread_local uint32_t              t_slot   = Common::ReaderEpochs::NoSlot;

bool EnterReader(Common::ReaderEpochs& epochs) {
	if (t_epochs == nullptr) {
		t_slot   = epochs.Register();
		t_epochs = &epochs;
	}
	return t_epochs == &epochs && t_slot != Common::ReaderEpochs::NoSlot;
}

void ResolveStage(const BufferCache& cache, uint64_t read_limit, StagePlan& stage,
                  BufferResolution& resolution) {
	stage.buffer_ids.assign(stage.ranges.size(), {});
	stage.buffer_clean.assign(stage.ranges.size(), 0);
	uint64_t looked_up = 0;
	uint64_t found     = 0;
	for (size_t i = 0; i < stage.ranges.size(); i++) {
		const auto& range = stage.ranges[i];
		// Null bindings, and ranges FindBuffers would clamp first, stay with it.
		if (range.address == 0 || range.size == 0 || range.size > read_limit) {
			continue;
		}
		looked_up++;
		const auto id = cache.FindBufferShared(range.address, range.size);
		if (!id) {
			continue;
		}
		found++;
		stage.buffer_ids[i]   = id;
		stage.buffer_clean[i] = cache.Tracker().CleanSignature(range.address, range.size);
		resolution.ranges.push_back(Coherence::MakeRange(range.address, range.size));
	}
	g_totals.looked_up.fetch_add(looked_up, std::memory_order_relaxed);
	g_totals.found.fetch_add(found, std::memory_order_relaxed);
}

} // namespace

bool ResolveEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	return Common::Once(enabled_once, [] {
		       const auto* value = std::getenv("KYTY_DRAW_RESOLVE");
		       return int64_t {value != nullptr && std::strcmp(value, "1") == 0 ? 1 : 0};
	       }) != 0;
}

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

void ResolveBuffers(const BindingPlanContext& context, BindingPlan& plan) {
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
	ResolveStage(cache, read_limit, plan.vertex, resolution);
	if (plan.pixel_active) {
		ResolveStage(cache, read_limit, plan.pixel, resolution);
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
	t_epochs = nullptr;
	t_slot   = Common::ReaderEpochs::NoSlot;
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

void ReportResolveMismatch(const char* item, uint32_t detail) {
	g_totals.verify_mismatches.fetch_add(1, std::memory_order_relaxed);
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("DrawResolveVerify: the resolved %s differs from the normal lookup's (binding %u)\n",
		     item, detail);
	}
	if (ResolveVerifyMode() == 2) {
		EXIT("DrawResolveVerify: the resolved %s differs from the normal lookup's\n", item);
	}
}

void ReportResolveTotals() {
	if (!ResolveEnabled()) {
		return;
	}
	const auto load = [](const std::atomic<uint64_t>& value) {
		return value.load(std::memory_order_relaxed);
	};
	std::printf("DrawResolve adoption: %" PRIu64 " ranges looked up, %" PRIu64 " found, %" PRIu64
	            " taken by FindBuffers, %" PRIu64 " bound as reads, %" PRIu64
	            " structure-stale, %" PRIu64 " not clean; verify %" PRIu64 " checks, %" PRIu64
	            " mismatches\n",
	            load(g_totals.looked_up), load(g_totals.found), load(g_totals.find_taken),
	            load(g_totals.read_taken), load(g_totals.structure_stale), load(g_totals.read_unclean),
	            load(g_totals.verify_checks), load(g_totals.verify_mismatches));
}

} // namespace Libs::Graphics::DrawPrep
