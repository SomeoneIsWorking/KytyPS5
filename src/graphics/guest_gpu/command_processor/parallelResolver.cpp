#include "graphics/guest_gpu/command_processor/parallelResolver.h"

#include "common/assert.h"
#include "common/cpuPlacement.h"
#include "common/profiler.h"
#include "common/readerEpochs.h"
#include "graphics/guest_gpu/command_processor/cpSequencer.h"
#include "graphics/host_gpu/coherenceLog.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/drawPrep/drawPrep.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/resolverProbe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Libs::Graphics::CpSeq::ParallelResolver {

namespace {

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

// The first reason a unit's draws stop being adoptable (docs/PARALLEL-RESOLVER.md 8, counters).
enum class Failure : uint8_t {
	None,
	// The runner: no journal for the unit, or for the draw, when the committer reached it.
	Unjournaled,
	Late,
	// The runner's own stops (section 5.1, S): it could not decide the draw.
	Unpublished, // a draw without a window slot
	Prep,        // the slot's preparation failed or has no binding plan
	BufferMiss,  // a V# range no buffer covers (a create or join)
	ImageMiss,   // an image binding without a texture memo tag
	Indirect,
	Dispatch,
	CpCopy, // DMA_DATA
	// The journal no longer holds at the commit.
	Structure,   // a buffer registered or unregistered over a journaled range since
	Coherence,   // a coherence-log entry over a journaled range since
	Signature,   // a journaled range's CPU-dirty signature moved
	Pipeline,    // the pipeline generation moved
	Certificate, // the committer rejected the slot's preparation (serial preparation)
	// The serial resolution took a path a runner cannot take (section 5.1, S).
	ImageMemo,     // a texture memo hit failed its commit-time check
	ImageLookup,   // an image lookup had side effects (insert, alias, metadata)
	OwnStructure,  // the draw registered or unregistered a buffer or an image
	CommitterPath, // CommandScheduler::Current or CommitterTarget (BDA, uploads, readbacks...)
	Count,
};

constexpr std::array<const char*, static_cast<size_t>(Failure::Count)> FailureNames {
    "none",        "unjournaled",  "late",          "unpublished",    "prep",
    "buffer-miss", "image-miss",   "indirect",      "dispatch",       "cp-copy",
    "structure",   "coherence",    "signature",     "pipeline",       "certificate",
    "image-memo",  "image-lookup", "own-structure", "committer-path",
};

constexpr size_t SourceCount = static_cast<size_t>(Coherence::Source::Count);

struct RangeJournal {
	Coherence::Range range;
	BufferId         id;
	uint64_t         signature = 0;
};

// One record the runner hands to the committer, in op order.
struct Journal {
	enum class Kind : uint8_t { Unit, Draw };
	Kind     kind = Kind::Draw;
	uint64_t op   = 0;
	// Unit: the committer had executed every op before this one when the runner began the unit.
	// Draw: the same when the runner journaled the draw.
	uint64_t                  executed             = 0;
	Failure                   stop                 = Failure::None;
	uint64_t                  log_generation       = 0;
	uint64_t                  structure_generation = 0;
	bool                      pipeline             = false;
	uint64_t                  pipeline_generation  = 0;
	uint64_t                  journal_ns           = 0;
	std::vector<RangeJournal> ranges;
};

// Runner -> committer, single producer and single consumer; entries keep their capacity.
class JournalRing {
public:
	static constexpr uint64_t Capacity = 8192;

	JournalRing(): m_entries(Capacity) {}

	[[nodiscard]] Journal* BeginPush() noexcept {
		const auto tail = m_tail.load(std::memory_order_relaxed);
		if (tail - m_head.load(std::memory_order_acquire) >= Capacity) {
			return nullptr;
		}
		return &m_entries[tail % Capacity];
	}
	void Push() noexcept {
		m_tail.store(m_tail.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
	}
	[[nodiscard]] Journal* Front() noexcept {
		const auto head = m_head.load(std::memory_order_relaxed);
		if (head == m_tail.load(std::memory_order_acquire)) {
			return nullptr;
		}
		return &m_entries[head % Capacity];
	}
	void Pop() noexcept {
		m_head.store(m_head.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
	}

private:
	std::vector<Journal> m_entries;
	alignas(64) std::atomic<uint64_t> m_head {0};
	alignas(64) std::atomic<uint64_t> m_tail {0};
};

struct Counters {
	uint64_t draws            = 0; // every draw op
	uint64_t speculable_draws = 0; // in units that start at a submission start or a self-label wait
	uint64_t adopted_draws    = 0; // before the first failure of their unit
	uint64_t whole_draws      = 0; // in units without a failure
	uint64_t units            = 0; // speculable units with draws
	uint64_t whole_units      = 0;
	std::array<uint64_t, static_cast<size_t>(Failure::Count)> failures {}; // first, per unit
	uint64_t first_draw_failures = 0; // units that fail at their first draw
	// Every draw of a journaled unit on its own, past its unit's first failure.
	uint64_t                                                  draw_passes = 0;
	std::array<uint64_t, static_cast<size_t>(Failure::Count)> draw_failures {};
	std::array<uint64_t, SourceCount>                         coherence_sources {};
	uint64_t boundaries      = 0; // speculable unit starts the runner journaled
	uint64_t conforms        = 0;
	uint64_t open_recordings = 0; // of those after a wait, with a rendering instance open
	uint64_t runner_draws    = 0;
	uint64_t runner_ns       = 0;
	uint64_t lag_ops         = 0;
	uint64_t validated       = 0;
	uint64_t validate_ns     = 0;
	uint64_t scanned         = 0; // log entries examined
	uint64_t mismatches      = 0;
};

void PrintCounters(const char* label, const Counters& c) {
	const auto share = [&](uint64_t part) {
		return c.draws != 0 ? static_cast<double>(part) / static_cast<double>(c.draws) : 0.0;
	};
	std::string failures;
	for (size_t i = 1; i < c.failures.size(); i++) {
		if (c.failures[i] != 0) {
			char item[48];
			std::snprintf(item, sizeof(item), "%s%s %" PRIu64, failures.empty() ? "" : ", ",
			              FailureNames[i], c.failures[i]);
			failures += item;
		}
	}
	std::string draw_failures;
	uint64_t    draw_checks = c.draw_passes;
	for (size_t i = 1; i < c.draw_failures.size(); i++) {
		draw_checks += c.draw_failures[i];
		if (c.draw_failures[i] != 0) {
			char item[48];
			std::snprintf(item, sizeof(item), "%s%s %" PRIu64, draw_failures.empty() ? "" : ", ",
			              FailureNames[i], c.draw_failures[i]);
			draw_failures += item;
		}
	}
	std::string sources;
	for (size_t i = 0; i < c.coherence_sources.size(); i++) {
		if (c.coherence_sources[i] != 0) {
			char item[32];
			std::snprintf(item, sizeof(item), "%s%zu:%" PRIu64, sources.empty() ? "" : " ", i,
			              c.coherence_sources[i]);
			sources += item;
		}
	}
	const auto per = [](uint64_t total, uint64_t count) {
		return count != 0 ? static_cast<double>(total) / static_cast<double>(count) : 0.0;
	};
	std::printf(
	    "ParallelResolver %s: h %.3f (adopted %" PRIu64 " of %" PRIu64
	    " draws), whole-unit h' %.3f (%" PRIu64 " draws), speculable %.3f; units %" PRIu64
	    " (whole %" PRIu64 "); first failures: %s; coherence sources [%s]; conforms %" PRIu64
	    " over %" PRIu64 " boundaries (%.2f each), open recordings %" PRIu64
	    "; runner %.0f ns/draw (%" PRIu64 " draws, lag %.1f ops); validation %.0f ns/draw (%" PRIu64
	    " draws, %.1f log entries each); mismatches %" PRIu64
	    "; units failing at their first draw %" PRIu64 "; per draw: %" PRIu64 " of %" PRIu64
	    " hold (%.3f), failures: %s\n",
	    label, share(c.adopted_draws), c.adopted_draws, c.draws, share(c.whole_draws),
	    c.whole_draws, share(c.speculable_draws), c.units, c.whole_units,
	    failures.empty() ? "none" : failures.c_str(), sources.c_str(), c.conforms, c.boundaries,
	    per(c.conforms, c.boundaries), c.open_recordings, per(c.runner_ns, c.runner_draws),
	    c.runner_draws, per(c.lag_ops, c.runner_draws), per(c.validate_ns, c.validated),
	    c.validated, per(c.scanned, c.validated), c.mismatches, c.first_draw_failures,
	    c.draw_passes, draw_checks,
	    draw_checks != 0 ? static_cast<double>(c.draw_passes) / static_cast<double>(draw_checks)
		                 : 0.0,
	    draw_failures.empty() ? "none" : draw_failures.c_str());
	std::fflush(stdout);
}

void Add(Counters& total, const Counters& part) {
	total.draws += part.draws;
	total.speculable_draws += part.speculable_draws;
	total.adopted_draws += part.adopted_draws;
	total.whole_draws += part.whole_draws;
	total.units += part.units;
	total.whole_units += part.whole_units;
	for (size_t i = 0; i < total.failures.size(); i++) {
		total.failures[i] += part.failures[i];
	}
	total.first_draw_failures += part.first_draw_failures;
	total.draw_passes += part.draw_passes;
	for (size_t i = 0; i < total.draw_failures.size(); i++) {
		total.draw_failures[i] += part.draw_failures[i];
	}
	for (size_t i = 0; i < total.coherence_sources.size(); i++) {
		total.coherence_sources[i] += part.coherence_sources[i];
	}
	total.boundaries += part.boundaries;
	total.conforms += part.conforms;
	total.open_recordings += part.open_recordings;
	total.runner_draws += part.runner_draws;
	total.runner_ns += part.runner_ns;
	total.lag_ops += part.lag_ops;
	total.validated += part.validated;
	total.validate_ns += part.validate_ns;
	total.scanned += part.scanned;
	total.mismatches += part.mismatches;
}

[[nodiscard]] bool IsDraw(OpKind kind) {
	return kind == OpKind::DrawIndex || kind == OpKind::DrawAuto || kind == OpKind::DrawIndirect;
}

} // namespace

bool VerifyEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_PARALLEL_RESOLVER");
		return value != nullptr && std::strcmp(value, "verify") == 0;
	}();
	return enabled;
}

struct Verifier::Impl {
	Impl(const OpStream& ops, const Sequencer& sequencer, DrawPrep::Engine& draw_prep,
	     RenderContext& renderer)
	    : ops(ops), sequencer(sequencer), draw_prep(draw_prep), renderer(renderer) {
		ResolverProbe::Enable();
		draw_prep.EnableRunnerReads();
		last_print_ns = NowNs();
		runner        = std::jthread([this](std::stop_token stop) { Run(stop); });
	}

	// ---- Runner thread ----

	void Run(const std::stop_token& stop) {
		Profiler::SetThreadName("ResolverRunner");
		Common::PlaceCurrentThread(Common::ThreadRole::Host);
		const CommandScheduler::RunnerScope role;
		auto&                               readers = renderer.GetBufferCache().Readers();
		reader_slot                                 = readers.Register();
		EXIT_IF(reader_slot == Common::ReaderEpochs::NoSlot);
		OpFollower           follower(ops);
		std::vector<uint8_t> record;
		OpView               view;
		uint32_t             idle = 0;
		while (!stop.stop_requested()) {
			const auto read = follower.Next(record, view);
			if (read == OpFollower::Read::None) {
				Idle(idle++);
				continue;
			}
			idle = 0;
			if (read == OpFollower::Read::Lost) {
				lost.fetch_add(1, std::memory_order_relaxed);
				speculating = false;
				continue;
			}
			const auto kind = view.Kind();
			const auto op   = view.header->sequence;
			if (kind == OpKind::StreamBegin) {
				BeginUnit(op, stop);
				continue;
			}
			if (IsLockstep(kind)) {
				if (kind == OpKind::WaitRegMem && (view.header->flags & FlagSelfLabelWait) != 0) {
					BeginUnit(op, stop);
				} else {
					speculating = false;
				}
				continue;
			}
			if (kind == OpKind::Flip || kind == OpKind::StreamEnd || kind == OpKind::Handoff) {
				speculating = false;
				continue;
			}
			if (!speculating) {
				continue;
			}
			switch (kind) {
				case OpKind::DrawIndex:
				case OpKind::DrawAuto: JournalDraw(view, stop); break;
				case OpKind::DrawIndirect: Stop(op, Failure::Indirect, stop); break;
				case OpKind::DispatchDirect:
				case OpKind::DispatchIndirect: Stop(op, Failure::Dispatch, stop); break;
				case OpKind::DmaData: Stop(op, Failure::CpCopy, stop); break;
				default: break;
			}
		}
		readers.Unregister(reader_slot);
	}

	static void Idle(uint32_t round) {
		if (round < 64u) {
#if defined(_M_X64) || defined(__x86_64__)
			__builtin_ia32_pause();
#endif
		} else if (round < 65536u) {
			std::this_thread::yield();
		} else {
			std::this_thread::sleep_for(std::chrono::microseconds(50));
		}
	}

	Journal* Reserve(const std::stop_token& stop) {
		for (uint32_t round = 0;; round++) {
			if (auto* entry = journals.BeginPush(); entry != nullptr) {
				return entry;
			}
			if (stop.stop_requested()) {
				return nullptr;
			}
			Idle(round);
		}
	}

	void BeginUnit(uint64_t op, const std::stop_token& stop) {
		speculating = true;
		auto* entry = Reserve(stop);
		if (entry == nullptr) {
			return;
		}
		entry->kind     = Journal::Kind::Unit;
		entry->op       = op;
		entry->executed = sequencer.Executed();
		journals.Push();
	}

	// The runner cannot decide op `op`. It goes on with the unit's later draws, which the committer
	// checks one by one; the unit's adoptable prefix ends here.
	void Stop(uint64_t op, Failure failure, const std::stop_token& stop) {
		auto* entry = Reserve(stop);
		if (entry == nullptr) {
			return;
		}
		entry->kind = Journal::Kind::Draw;
		entry->op   = op;
		entry->stop = failure;
		entry->ranges.clear();
		journals.Push();
	}

	void JournalDraw(const OpView& view, const std::stop_token& stop) {
		const auto op       = view.header->sequence;
		uint32_t   flags    = 0;
		uint64_t   position = 0;
		if (view.Kind() == OpKind::DrawIndex) {
			flags    = view.As<DrawIndexOp>().flags;
			position = view.As<DrawIndexOp>().window;
		} else {
			flags    = view.As<DrawAutoOp>().flags;
			position = view.As<DrawAutoOp>().window;
		}
		if ((flags & DrawFlagPublished) == 0) {
			Stop(op, Failure::Unpublished, stop);
			return;
		}
		for (uint32_t round = 0;; round++) {
			const auto read = draw_prep.ReadAhead(position, ahead);
			if (read == DrawPrep::AheadRead::Ready) {
				break;
			}
			if (read == DrawPrep::AheadRead::Gone || stop.stop_requested()) {
				// The committer reached the draw first: it finds no journal (late).
				gone.fetch_add(1, std::memory_order_relaxed);
				speculating = false;
				return;
			}
			Idle(round);
		}
		const auto start = NowNs();
		if (!ahead.prepared || !ahead.planned) {
			Stop(op, Failure::Prep, stop);
			return;
		}
		if (ahead.texture_misses != 0) {
			Stop(op, Failure::ImageMiss, stop);
			return;
		}
		auto* entry = Reserve(stop);
		if (entry == nullptr) {
			return;
		}
		entry->kind                 = Journal::Kind::Draw;
		entry->op                   = op;
		entry->stop                 = Failure::None;
		entry->executed             = sequencer.Executed();
		entry->log_generation       = Coherence::g_log.Generation();
		entry->structure_generation = Coherence::g_structure_log.Generation();
		entry->pipeline             = ahead.pipeline;
		entry->pipeline_generation  = ahead.pipeline_generation;
		entry->ranges.clear();
		const auto& cache = renderer.GetBufferCache();
		{
			const Common::ReaderEpochs::Scope scope(cache.Readers(), reader_slot);
			for (const auto& range: ahead.ranges) {
				BufferId id;
				if (cache.FindBufferShared(range.begin, range.end - range.begin, id) == nullptr) {
					entry->stop = Failure::BufferMiss;
					break;
				}
				entry->ranges.push_back(
				    {range, id,
					 cache.Tracker().CleanSignature(range.begin, range.end - range.begin)});
			}
		}
		entry->journal_ns = NowNs() - start;
		journals.Push();
	}

	// ---- Committer ----

	// Pops the runner's records before op `op`; the record of `op` itself, or null.
	Journal* Take(uint64_t op, Journal::Kind kind) {
		for (;;) {
			auto* entry = journals.Front();
			if (entry == nullptr || entry->op > op) {
				return nullptr;
			}
			if (entry->op == op && entry->kind == kind) {
				return entry;
			}
			journals.Pop();
		}
	}

	void CloseUnit() {
		if (unit_open && speculable && unit_draws != 0) {
			period.units++;
			period.speculable_draws += unit_draws;
			period.adopted_draws += unit_adopted;
			if (unit_failure == Failure::None) {
				period.whole_units++;
				period.whole_draws += unit_draws;
			} else {
				period.failures[static_cast<size_t>(unit_failure)]++;
			}
		}
		if (unit_open && unit_journaled) {
			period.conforms += ResolverProbe::TakeConforms();
		}
		ResolverProbe::BeginUnit(0, 0);
		unit_open      = false;
		unit_journaled = false;
		own_log.clear();
		own_structure.clear();
	}

	void Boundary(uint64_t op, bool next_speculable) {
		CloseUnit();
		const auto now = NowNs();
		if (now - last_print_ns >= 10'000'000'000ull) {
			last_print_ns = now;
			PrintCounters("10s", period);
			Add(total, period);
			period = {};
		}
		unit_open    = true;
		speculable   = next_speculable;
		unit_key     = op;
		unit_draws   = 0;
		unit_adopted = 0;
		unit_failure = Failure::None;
		if (speculable) {
			TryJoinUnit();
		}
	}

	void TryJoinUnit() {
		if (unit_journaled) {
			return;
		}
		auto* entry = Take(unit_key, Journal::Kind::Unit);
		if (entry == nullptr) {
			return;
		}
		unit_journaled = true;
		ResolverProbe::BeginUnit(unit_key + 1u, entry->executed);
		journals.Pop();
		period.boundaries++;
		// A unit after a wait continues the committer's recording: a rendering instance open at its
		// start is per-recording state a runner would have to stitch (section 7.4).
		const auto& command = renderer.GetCommandScheduler().CommitterTarget().Command();
		if (unit_draws == 0 && !command.IsInvalid() && command.ActiveRenderingSerial() != 0) {
			period.open_recordings++;
		}
	}

	void Fail(Failure failure) {
		if (unit_failure == Failure::None) {
			unit_failure = failure;
		}
	}

	[[nodiscard]] bool Own(const std::vector<uint64_t>& own, uint64_t generation) const {
		return std::binary_search(own.begin(), own.end(), generation);
	}

	// Whether an entry of `log` after `from`, other than this unit's own, meets `ranges`.
	bool Conflicts(const Coherence::Log& log, uint64_t from, const std::vector<uint64_t>& own,
	               const std::vector<RangeJournal>& ranges, Coherence::Source& source) {
		const auto to = log.Generation();
		if (to - from >= Coherence::Log::Capacity) {
			period.scanned += Coherence::Log::Capacity;
			source = Coherence::Source::Universe;
			return true;
		}
		for (auto generation = from + 1u; generation <= to; generation++) {
			period.scanned++;
			if (Own(own, generation)) {
				continue;
			}
			Coherence::Range range;
			if (!log.Read(generation, range, source)) {
				source = Coherence::Source::Universe;
				return true;
			}
			for (const auto& journaled: ranges) {
				if (journaled.range.Intersects(range)) {
					return true;
				}
			}
		}
		return false;
	}

	// The draw's journal against the live state; Failure::None when it holds.
	Failure Validate(uint64_t op) {
		const auto start   = NowNs();
		Failure    failure = Failure::None;
		const auto fail    = [&failure](Failure reason) {
			if (failure == Failure::None) {
				failure = reason;
			}
		};
		TryJoinUnit();
		auto* entry = unit_journaled ? Take(op, Journal::Kind::Draw) : nullptr;
		if (!unit_journaled) {
			fail(Failure::Unjournaled);
		} else if (entry == nullptr) {
			fail(Failure::Late);
		} else if (entry->stop != Failure::None) {
			fail(entry->stop);
			journals.Pop();
		} else {
			period.runner_draws++;
			period.runner_ns += entry->journal_ns;
			period.lag_ops += op - std::min(op, entry->executed);
			auto&             cache  = renderer.GetBufferCache();
			Coherence::Source source = Coherence::Source::Universe;
			if (Conflicts(Coherence::g_structure_log, entry->structure_generation, own_structure,
			              entry->ranges, source)) {
				fail(Failure::Structure);
			} else if (Conflicts(Coherence::g_log, entry->log_generation, own_log, entry->ranges,
			                     source)) {
				period.coherence_sources[static_cast<size_t>(source)]++;
				fail(Failure::Coherence);
			} else if (entry->pipeline && renderer.GetPipelineCache().PipelineGeneration() !=
			                                  entry->pipeline_generation) {
				fail(Failure::Pipeline);
			} else {
				for (const auto& journaled: entry->ranges) {
					const auto size = journaled.range.end - journaled.range.begin;
					if (cache.Tracker().CleanSignature(journaled.range.begin, size) !=
					    journaled.signature) {
						fail(Failure::Signature);
						break;
					}
				}
			}
			if (failure == Failure::None) {
				// The journal holds: the serial lookups must agree with the runner's.
				for (const auto& journaled: entry->ranges) {
					const auto size = journaled.range.end - journaled.range.begin;
					BufferId   id;
					(void)cache.FindBufferShared(journaled.range.begin, size, id);
					if (id != journaled.id) {
						if (period.mismatches + total.mismatches < 16u) {
							std::printf("ParallelResolver mismatch: op %" PRIu64 " range 0x%" PRIx64
							            "+0x%" PRIx64 ": buffer %u, runner %u\n",
							            op, journaled.range.begin, size, id.index,
							            journaled.id.index);
						}
						period.mismatches++;
						break;
					}
				}
			}
			journals.Pop();
		}
		period.validated++;
		period.validate_ns += NowNs() - start;
		return failure;
	}

	void BeforeOp(const OpView& view) {
		const auto op   = view.header->sequence;
		const auto kind = view.Kind();
		ResolverProbe::SetOp(op);
		const bool draw = IsDraw(kind);
		if (draw) {
			period.draws++;
		}
		if (!unit_open || !speculable) {
			return;
		}
		sink.Entries().clear();
		sink_scope.emplace(sink);
		if (!draw) {
			// The runner's stop at a dispatch or a DMA copy ends the unit's prefix.
			TryJoinUnit();
			auto* entry = unit_journaled ? Take(op, Journal::Kind::Draw) : nullptr;
			if (entry != nullptr) {
				Fail(entry->stop);
				journals.Pop();
			}
			return;
		}
		unit_draws++;
		draw_failure = Validate(op);
		if (draw_failure != Failure::None) {
			return;
		}
		before_effects  = renderer.GetTextureCache().LookupSideEffects();
		before_stale    = renderer.GetRenderExecutor().GetTextureMemo().GetTotals().stale;
		before_fallback = DrawPrep::GetTotals().fallbacks.load(std::memory_order_relaxed);
		ResolverProbe::RequestDraw(true);
		armed = true;
	}

	// The serial resolution of a draw whose journal held took a path a runner cannot take.
	[[nodiscard]] Failure CommitterOnly(bool own_structure_change) {
		const auto  hits = ResolverProbe::Hits();
		const auto& site = ResolverProbe::FirstSite();
		ResolverProbe::RequestDraw(false);
		if (own_structure_change) {
			return Failure::OwnStructure;
		}
		if (renderer.GetTextureCache().LookupSideEffects() != before_effects) {
			return Failure::ImageLookup;
		}
		if (renderer.GetRenderExecutor().GetTextureMemo().GetTotals().stale != before_stale) {
			return Failure::ImageMemo;
		}
		if (DrawPrep::GetTotals().fallbacks.load(std::memory_order_relaxed) != before_fallback) {
			return Failure::Certificate;
		}
		if (hits != 0) {
			const auto* file  = site.file_name();
			const auto* slash = std::strrchr(file, '/');
			char        name[192];
			std::snprintf(name, sizeof(name), "%s:%u %s", slash != nullptr ? slash + 1 : file,
			              site.line(), site.function_name());
			committer_sites[name]++;
			return Failure::CommitterPath;
		}
		return Failure::None;
	}

	void AfterOp(const OpView& view) {
		if (!sink_scope.has_value()) {
			return;
		}
		sink_scope.reset();
		bool own_structure_change = false;
		for (const auto& appended: sink.Entries()) {
			own_structure_change |= appended.log == &Coherence::g_structure_log ||
			                        appended.source == Coherence::Source::ImageRegister ||
			                        appended.source == Coherence::Source::ImageUnregister;
		}
		if (!IsDraw(view.Kind())) {
			return;
		}
		if (armed) {
			armed        = false;
			draw_failure = CommitterOnly(own_structure_change);
		}
		// Only the adopted prefix's appends are the runner's own; anything else it never saw.
		if (draw_failure == Failure::None && unit_failure == Failure::None) {
			for (const auto& appended: sink.Entries()) {
				auto& own = appended.log == &Coherence::g_structure_log ? own_structure : own_log;
				own.push_back(appended.generation);
			}
		}
		if (draw_failure == Failure::None) {
			period.draw_passes++;
		} else {
			period.draw_failures[static_cast<size_t>(draw_failure)]++;
			if (unit_failure == Failure::None && unit_adopted == 0) {
				period.first_draw_failures++;
			}
		}
		Fail(draw_failure);
		if (unit_failure == Failure::None) {
			unit_adopted++;
		}
	}

	void Report() {
		CloseUnit();
		Add(total, period);
		period = {};
		PrintCounters("total", total);
		std::printf("ParallelResolver runner: lost the op stream %" PRIu64
		            " times, reached %" PRIu64 " slots after their commit began\n",
		            lost.load(std::memory_order_relaxed), gone.load(std::memory_order_relaxed));
		std::vector<std::pair<uint64_t, std::string>> sites;
		for (const auto& [name, count]: committer_sites) {
			sites.emplace_back(count, name);
		}
		std::sort(sites.begin(), sites.end(),
		          [](const auto& a, const auto& b) { return a.first > b.first; });
		for (size_t i = 0; i < sites.size() && i < 12u; i++) {
			std::printf("ParallelResolver committer path: %" PRIu64 " %s\n", sites[i].first,
			            sites[i].second.c_str());
		}
		std::fflush(stdout);
	}

	const OpStream&   ops;
	const Sequencer&  sequencer;
	DrawPrep::Engine& draw_prep;
	RenderContext&    renderer;
	JournalRing       journals;

	// Runner thread only.
	uint32_t            reader_slot = Common::ReaderEpochs::NoSlot;
	bool                speculating = false;
	DrawPrep::AheadDraw ahead;
	// Read by the committer's lines: records the consumer passed, draws whose commit began first.
	std::atomic<uint64_t> lost {0};
	std::atomic<uint64_t> gone {0};

	// Committer thread only.
	bool                                        unit_open      = false;
	bool                                        speculable     = false;
	bool                                        unit_journaled = false;
	uint64_t                                    unit_key       = 0;
	uint64_t                                    unit_draws     = 0;
	uint64_t                                    unit_adopted   = 0;
	Failure                                     unit_failure   = Failure::None;
	std::vector<uint64_t>                       own_log;
	std::vector<uint64_t>                       own_structure;
	Coherence::AppendSink                       sink;
	std::optional<Coherence::AppendSink::Scope> sink_scope;
	bool                                        armed           = false;
	Failure                                     draw_failure    = Failure::None;
	uint64_t                                    before_effects  = 0;
	uint64_t                                    before_stale    = 0;
	uint64_t                                    before_fallback = 0;
	std::map<std::string, uint64_t>             committer_sites;
	Counters                                    period;
	Counters                                    total;
	uint64_t                                    last_print_ns = 0;

	std::jthread runner; // last: stopped and joined first
};

namespace {
// The graphics queue's verifier, for Report().
std::atomic<Verifier*> g_live {nullptr};
} // namespace

Verifier::Verifier(const OpStream& ops, const Sequencer& sequencer, DrawPrep::Engine& draw_prep,
                   RenderContext& renderer)
    : m_impl(std::make_unique<Impl>(ops, sequencer, draw_prep, renderer)) {
	g_live.store(this, std::memory_order_release);
}

Verifier::~Verifier() {
	g_live.store(nullptr, std::memory_order_release);
	m_impl->runner.request_stop();
	m_impl->runner.join();
	m_impl->Report();
}

void Report() {
	if (auto* verifier = g_live.load(std::memory_order_acquire); verifier != nullptr) {
		verifier->m_impl->Report();
	}
}

void Verifier::Boundary(uint64_t op, bool speculable) {
	m_impl->Boundary(op, speculable);
}

void Verifier::BeforeOp(const OpView& view) {
	m_impl->BeforeOp(view);
}

void Verifier::AfterOp(const OpView& view) {
	m_impl->AfterOp(view);
}

void Verifier::Report() {
	m_impl->Report();
}

} // namespace Libs::Graphics::CpSeq::ParallelResolver
