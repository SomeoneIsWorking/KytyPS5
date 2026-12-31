#include "graphics/host_gpu/renderer/drawPrep/cpGaps.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <utility>

namespace Libs::Graphics::CpGaps {

bool PassStatsEnabled() noexcept {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	return static_cast<bool>(Common::Once(enabled_once, [] {
		const auto* value = std::getenv("KYTY_CP_PASS_STATS");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}));
}

uint64_t SteadyNs() noexcept {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

DrawCommitScope::DrawCommitScope() noexcept {
	if (PassStatsEnabled() && t_state != nullptr) {
		m_state = t_state;
		m_previous = m_state->draw_pass_sample;
		m_state->draw_pass_sample = &m_sample;
		m_start = Tsc();
	}
}

DrawCommitScope::~DrawCommitScope() {
	if (m_state == nullptr) {
		return;
	}
	const auto elapsed = Tsc() - m_start;
	m_state->draw_pass_sample = m_previous;
	auto& totals = m_state->draw_pass_totals;
	auto* bucket = &totals.back();
	for (auto& candidate: std::span(totals).first(totals.size() - 1)) {
		if (candidate.draws == 0 || candidate.key == m_sample.key) {
			bucket = &candidate;
			bucket->key = m_sample.key;
			break;
		}
	}
	++bucket->draws;
	bucket->ticks += elapsed;
	bucket->binding_ticks += m_sample.binding_ticks;
	bucket->descriptor_ticks += m_sample.descriptor_ticks;
	bucket->rebind_ticks += m_sample.rebind_ticks;
	bucket->shader_table_bindings += m_sample.shader_table_bindings;
	bucket->shader_table_bytes += m_sample.shader_table_bytes;
	bucket->shader_table_reduction += m_sample.shader_table_reduction;
	bucket->shader_byte_reduction += m_sample.shader_byte_reduction;
}


const char* CatName(Cat cat) noexcept {
	static constexpr const char* names[] = {
	    "commit",      "headself",    "headwait.barrier", "headwait.start", "headwait.shallow",
	    "headwait.deep", "drawop",     "disp.program", "prog.prepare",
	    "prog.key",    "prog.materialize", "prog.permutation", "disp.pipeline",
	    "disp.bind",   "disp.bda",    "disp.rebind", "disp.emit", "disp.other",   "eop",
	    "eventwrite",  "writedata",   "dma",       "wait",       "flip",         "otherop",
	    "resolver",    "starved",     "service",   "service.label", "service.gds-eop",
	    "service.interrupt", "service.eager-note", "service.fault", "service.unmap",
	    "service.harness", "interrupt", "slice",      "flush",        "gc",
	    "gpuwait.drain", "gpuwait.occlusion", "gpuwait.other", "recorder", "submitwait",
	    "texupload",   "protect",     "fault",     "idle",       "blocked"};
	static_assert(sizeof(names) / sizeof(names[0]) == CatCount, "one name per category");
	const auto index = static_cast<size_t>(cat);
	return index < CatCount ? names[index] : "?";
}

namespace {

struct Report {
	uint64_t start_ns  = 0;
	uint64_t start_tsc = 0;
	uint64_t frames    = 0;
};

Report& GetReport() {
	static Report report; // GPU thread only
	return report;
}

void Print(ThreadState& state, Report& report, uint64_t now_ns, uint64_t now_tsc) {
	auto& ledger = state.ledger;
	ledger.Flush(now_tsc);
	const auto   wall_ticks = now_tsc - report.start_tsc;
	const double seconds    = static_cast<double>(now_ns - report.start_ns) * 1e-9;
	state.ticks_per_ns      = static_cast<double>(wall_ticks) /
	                     static_cast<double>(std::max<uint64_t>(1, now_ns - report.start_ns));
	const double frames  = static_cast<double>(std::max<uint64_t>(1, report.frames));
	const double ms_tick = 1e-6 / state.ticks_per_ns / frames; // ms per frame per tick
	uint64_t     covered = 0;
	for (size_t i = 0; i < CatCount; i++) {
		covered += ledger.Ticks(static_cast<Cat>(i));
	}
	// A commit's time includes what is nested in it (GPU waits, uploads, faults inside commits).
	auto commit = ledger.Ticks(Cat::Commit);
	for (size_t i = 0; i < CatCount; i++) {
		if (static_cast<Cat>(i) != Cat::Commit) {
			commit += ledger.InCommit(static_cast<Cat>(i));
		}
	}
	const auto loop = wall_ticks > covered ? wall_ticks - covered : 0;
	std::string line;
	char        text[256];
	std::snprintf(text, sizeof(text),
	              "CpGaps %.0fs: frames %" PRIu64 " wall %.2f ms/frame | commit %.2f (%" PRIu64
	              "/f) | gap %.2f =",
	              seconds, report.frames, static_cast<double>(wall_ticks) * ms_tick,
	              static_cast<double>(commit) * ms_tick,
	              static_cast<uint64_t>(static_cast<double>(ledger.Calls(Cat::Commit)) / frames),
	              static_cast<double>(wall_ticks - std::min(wall_ticks, commit)) * ms_tick);
	line += text;
	// The gap's categories by time (outside commits), then the nested ones' share inside commits.
	std::array<std::pair<uint64_t, Cat>, CatCount + 1> order {};
	size_t                                              count = 0;
	for (size_t i = 0; i < CatCount; i++) {
		const auto cat = static_cast<Cat>(i);
		if (cat == Cat::Commit) {
			continue;
		}
		const auto outside = ledger.Ticks(cat) - std::min(ledger.Ticks(cat), ledger.InCommit(cat));
		order[count++]     = {outside, cat};
	}
	std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count),
	          [](const auto& a, const auto& b) { return a.first > b.first; });
	for (size_t i = 0; i < count; i++) {
		const auto [ticks, cat] = order[i];
		if (ledger.Calls(cat) == 0 && ticks == 0) {
			continue;
		}
		std::snprintf(text, sizeof(text), " %s %.3f (%.1f/f)", CatName(cat),
		              static_cast<double>(ticks) * ms_tick,
		              static_cast<double>(ledger.Calls(cat)) / frames);
		line += text;
	}
	std::snprintf(text, sizeof(text), " loop %.3f | in commit:", static_cast<double>(loop) * ms_tick);
	line += text;
	for (size_t i = 0; i < CatCount; i++) {
		const auto cat = static_cast<Cat>(i);
		if (cat != Cat::Commit && ledger.InCommit(cat) != 0) {
			std::snprintf(text, sizeof(text), " %s %.3f", CatName(cat),
			              static_cast<double>(ledger.InCommit(cat)) * ms_tick);
			line += text;
		}
	}
	static constexpr const char* event_names[] = {"write",      "current",     "unbounded", "other",
	                                              "cp-thread", "side-flushes", "side-flush-copies"};
	static_assert(sizeof(event_names) / sizeof(event_names[0]) == EventCount, "one name per event");
	line += " | drains/f:";
	for (size_t i = 0; i < EventCount; i++) {
		std::snprintf(text, sizeof(text), " %s %.2f", event_names[i],
		              static_cast<double>(state.events[i]) / frames);
		line += text;
	}
	state.events = {};
	if (ledger.Overflows() != 0) {
		std::snprintf(text, sizeof(text), " | overflows %" PRIu64, ledger.Overflows());
		line += text;
	}
	std::printf("%s\n", line.c_str());
	ledger.ResetTotals();
	report.start_ns  = now_ns;
	report.start_tsc = now_tsc;
	for (size_t i = 0; i < state.draw_pass_totals.size(); ++i) {
		auto& pass = state.draw_pass_totals[i];
		if (pass.draws == 0) {
			continue;
		}
		const auto& key = pass.key;
		std::printf("CpPass: %s %ux%u c%u color0=%u depth=%u draws/frame=%.1f "
		            "commit_ms/frame=%.3f bindings_ms/frame=%.3f descriptors_ms/frame=%.3f "
		            "rebind_ms/frame=%.3f shader_tables/frame=%.1f shader_bytes/frame=%.0f "
		            "potential_tables_saved/frame=%.1f potential_bytes_saved/frame=%.0f\n",
		            i + 1 == state.draw_pass_totals.size() ? "overflow" :
		                key.width == 0 ? "unclassified" : "attachments",
		            key.width, key.height, key.colors, key.color_format, key.depth_format,
		            static_cast<double>(pass.draws) / frames,
		            static_cast<double>(pass.ticks) * ms_tick,
		            static_cast<double>(pass.binding_ticks) * ms_tick,
		            static_cast<double>(pass.descriptor_ticks) * ms_tick,
		            static_cast<double>(pass.rebind_ticks) * ms_tick,
		            static_cast<double>(pass.shader_table_bindings) / frames,
		            static_cast<double>(pass.shader_table_bytes) / frames,
		            static_cast<double>(pass.shader_table_reduction) / frames,
		            static_cast<double>(pass.shader_byte_reduction) / frames);
		pass = {};
	}
	for (const auto& lead: state.lead.TakeLines()) {
		std::printf("%s\n", lead.c_str());
	}
	std::fflush(stdout);
	report.frames    = 0;
}

} // namespace

void AttachThread() {
	if (!Enabled() || t_state != nullptr) {
		return;
	}
	static ThreadState state; // the GPU thread's, for the process lifetime
	// A first TSC rate (refined at every report).
	const auto ns0  = SteadyNs();
	const auto tsc0 = Tsc();
	while (SteadyNs() - ns0 < 2'000'000u) {
	}
	const auto ns1     = SteadyNs();
	const auto tsc1    = Tsc();
	state.ticks_per_ns = static_cast<double>(tsc1 - tsc0) /
	                     static_cast<double>(std::max<uint64_t>(1, ns1 - ns0));
	auto& report       = GetReport();
	report.start_ns    = ns1;
	report.start_tsc   = tsc1;
	t_state            = &state;
	std::printf("CpGaps: command-processor time accounting on (KYTY_CP_GAP_STATS), TSC %.3f GHz\n",
	            state.ticks_per_ns);
	std::fflush(stdout);
}

namespace {

std::atomic<FrameObserver> g_frame_observer {nullptr};

void ObserveFrame(ThreadState& state, FrameObserver observer, uint64_t now_tsc) {
	auto& ledger = state.ledger;
	ledger.Flush(now_tsc);
	const auto ticks = [&](Cat cat) {
		const auto i = static_cast<size_t>(cat);
		return ledger.Ticks(cat) - state.frame_ticks[i];
	};
	const auto calls = [&](Cat cat) {
		const auto i = static_cast<size_t>(cat);
		return ledger.Calls(cat) - state.frame_calls[i];
	};
	uint64_t commit = ticks(Cat::Commit);
	for (size_t i = 0; i < CatCount; i++) {
		if (static_cast<Cat>(i) != Cat::Commit) {
			commit += ledger.InCommit(static_cast<Cat>(i)) - state.frame_in_commit[i];
		}
	}
	const auto ns = [&](uint64_t value) {
		return static_cast<uint64_t>(static_cast<double>(value) / state.ticks_per_ns);
	};
	FrameSample sample;
	sample.wall_ns     = ns(now_tsc - state.frame_tsc);
	sample.commit_ns   = ns(commit);
	sample.commits     = calls(Cat::Commit);
	sample.headwait_ns = ns(ticks(Cat::HeadWait) + ticks(Cat::HeadWaitStart) +
	                        ticks(Cat::HeadWaitShallow) + ticks(Cat::HeadWaitDeep));
	sample.headwaits   = calls(Cat::HeadWait) + calls(Cat::HeadWaitStart) +
	                   calls(Cat::HeadWaitShallow) + calls(Cat::HeadWaitDeep);
	sample.headself_ns = ns(ticks(Cat::HeadSelf));
	sample.idle_ns     = ns(ticks(Cat::Idle) + ticks(Cat::Blocked));
	sample.starved_ns  = ns(ticks(Cat::Starved));
	observer(sample);
}

void RememberFrame(ThreadState& state, uint64_t now_tsc) {
	for (size_t i = 0; i < CatCount; i++) {
		state.frame_ticks[i]     = state.ledger.Ticks(static_cast<Cat>(i));
		state.frame_in_commit[i] = state.ledger.InCommit(static_cast<Cat>(i));
		state.frame_calls[i]     = state.ledger.Calls(static_cast<Cat>(i));
	}
	state.frame_tsc = now_tsc;
}

} // namespace

void SetFrameObserver(FrameObserver observer) noexcept {
	g_frame_observer.store(observer, std::memory_order_release);
}

void NoteFrame() {
	auto* state = t_state;
	if (state == nullptr) {
		return;
	}
	auto&      report   = GetReport();
	const auto observer = g_frame_observer.load(std::memory_order_acquire);
	if (observer != nullptr) {
		const auto now_tsc = Tsc();
		if (state->frame_tsc != 0) {
			ObserveFrame(*state, observer, now_tsc);
		}
		RememberFrame(*state, now_tsc);
	}
	report.frames++;
	state->lead.EndFrame();
	const auto now_ns = SteadyNs();
	// KYTY_CP_GAP_STATS_INTERVAL_MS (default 10000): the line's period (shorter for live A/B slots).
	static const uint64_t interval_ns = [] {
		const auto* value = std::getenv("KYTY_CP_GAP_STATS_INTERVAL_MS");
		const auto  ms    = value != nullptr ? std::strtoull(value, nullptr, 10) : 10000ull;
		return std::clamp<uint64_t>(ms, 250, 600000) * 1'000'000ull;
	}();
	if (now_ns - report.start_ns >= interval_ns) {
		Print(*state, report, now_ns, Tsc());
		// The totals start again from zero.
		state->frame_ticks     = {};
		state->frame_in_commit = {};
		state->frame_calls     = {};
	}
}

} // namespace Libs::Graphics::CpGaps
