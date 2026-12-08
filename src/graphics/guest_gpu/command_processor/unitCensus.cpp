#include "graphics/guest_gpu/command_processor/unitCensus.h"

#include "common/paceLog.h"
#include "graphics/host_gpu/coherenceLog.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace Libs::Graphics::CpSeq::UnitCensus {

namespace {

constexpr auto     StartCount  = static_cast<size_t>(Start::Count);
constexpr auto     KindCount   = static_cast<size_t>(OpKind::Count);
constexpr uint64_t IntervalNs  = 10'000'000'000ull;
constexpr size_t   BucketCount = 6;
constexpr auto     ServiceKindCount = static_cast<size_t>(ServiceKind::Count);
constexpr size_t   ServiceMaskCount = size_t {1} << ServiceKindCount;
constexpr auto     SliceEndCount    = static_cast<size_t>(SliceEnd::Count);
// Kinds with a waiting caller (IsSyncService), which run inside a guest unit.
constexpr uint32_t UrgentKinds = [] {
	uint32_t mask = 0;
	for (size_t k = 0; k < ServiceKindCount; k++) {
		mask |= IsSyncService(static_cast<ServiceKind>(k)) ? 1u << k : 0u;
	}
	return mask;
}();
// Foreign work between two slices of a submission: service kinds' bits, and another queue's slice.
constexpr uint32_t ComputeSliceBit = 1u << ServiceKindCount;

// Who last wrote a graphics wait's address, as far as the command processors know.
enum class WaitWriter : uint8_t {
	LabelSame,      // a graphics end-of-pipe label of the same submission
	LabelEarlier,   // a graphics end-of-pipe label of an earlier submission
	LabelCompute,   // an async compute queue's end-of-pipe label
	WriteDataSame,  // a graphics WRITE_DATA of the same submission
	WriteDataOther, // a graphics WRITE_DATA of an earlier submission, or a compute one
	Unknown,        // no command-processor write seen: the guest CPU or a shader
	Count,
};
constexpr auto WaitWriterCount = static_cast<size_t>(WaitWriter::Count);
constexpr auto WaitPathCount   = static_cast<size_t>(WaitPath::Count);
constexpr std::array<const char*, WaitWriterCount> WaitWriterNames {
    "label-same", "label-earlier", "label-compute", "writedata-same", "writedata-other", "unknown"};
constexpr std::array<const char*, WaitPathCount> WaitPathNames {"memory", "overlay", "failed"};

constexpr std::array<const char*, SliceEndCount> SliceEndNames {"complete", "suspended", "yielded",
                                                                "starved"};

constexpr std::array<const char*, StartCount>  StartNames {"submission", "lockstep", "waited", "flip",
                                                           "service", "resume"};
constexpr std::array<uint64_t, BucketCount>    BucketLimits {1, 16, 64, 256, 1024, UINT64_MAX};
constexpr std::array<const char*, BucketCount> BucketNames {"0", "1-15", "16-63", "64-255", "256-1023",
                                                            "1024+"};

// Per unit level (resolver units end at every boundary, guest units only at guest ones).
struct LevelTotals {
	std::array<uint64_t, StartCount>  units {};
	std::array<uint64_t, StartCount>  draws {};
	std::array<uint64_t, StartCount>  dispatches {};
	// Draws in units without a structure change, and before the first one in the others.
	std::array<uint64_t, StartCount>  clean_draws {};
	std::array<uint64_t, StartCount>  prefix_draws {};
	std::array<uint64_t, StartCount>  structured {};
	std::array<uint64_t, BucketCount> size_units {};
	std::array<uint64_t, BucketCount> size_draws {};
};

struct Totals {
	uint64_t flips          = 0;
	uint64_t submissions    = 0;
	uint64_t ops            = 0;
	uint64_t draws          = 0;
	uint64_t dispatches     = 0;
	uint64_t lockstep_first = 0; // lockstep ops before the submission's first draw or dispatch
	uint64_t lockstep_later = 0;
	uint64_t log_overflows  = 0; // coherence-log entries no longer readable (counted as structure)
	std::array<uint64_t, KindCount> lockstep_kinds {};
	LevelTotals                     resolver;
	LevelTotals                     guest;
	// Resolver units if only synchronous service commands still ended them (held: the rest wait
	// for the next guest boundary, and so do slice yields).
	LevelTotals                            held;
	std::array<uint64_t, ServiceMaskCount> service_masks {}; // service boundaries by kinds that ran
	std::array<uint64_t, ServiceKindCount> between {};       // commands run between slices
	std::array<uint64_t, SliceEndCount>    slice_ends {};
	// Resumed slices by why the previous one ended: all, and those after another queue's slice,
	// a held-kind service command, or a synchronous one.
	std::array<uint64_t, SliceEndCount>                              resumes {};
	std::array<uint64_t, SliceEndCount>                              resumes_compute {};
	std::array<uint64_t, SliceEndCount>                              resumes_held {};
	std::array<uint64_t, SliceEndCount>                              resumes_urgent {};
	std::array<std::array<uint64_t, WaitWriterCount>, WaitPathCount> graphics_waits {};
	uint64_t                                                         compute_waits = 0;
};

// One open unit.
struct Unit {
	bool     open       = false;
	Start    start      = Start::Submission;
	uint64_t draws      = 0;
	uint64_t dispatches = 0;
	bool     structured = false;
	uint64_t prefix     = 0;

	void Open(Start kind) {
		open       = true;
		start      = kind;
		draws      = 0;
		dispatches = 0;
		structured = false;
		prefix     = 0;
	}
	void Structure() {
		if (!structured) {
			structured = true;
			prefix     = draws;
		}
	}
	void Close(LevelTotals& t) {
		if (!open) {
			return;
		}
		open         = false;
		const auto s = static_cast<size_t>(start);
		t.units[s]++;
		t.draws[s] += draws;
		t.dispatches[s] += dispatches;
		if (structured) {
			t.structured[s]++;
			t.prefix_draws[s] += prefix;
		} else {
			t.clean_draws[s] += draws;
		}
		size_t bucket = 0;
		while (draws >= BucketLimits[bucket]) {
			bucket++;
		}
		t.size_units[bucket]++;
		t.size_draws[bucket] += draws;
	}
};

} // namespace

class Census {
public:
	Census() {
		const char* value = std::getenv("KYTY_CP_UNIT_CENSUS");
		Gate::g_on        = value != nullptr && std::strcmp(value, "1") == 0;
	}

	void Boundary(Start start) {
		ScanStructure();
		if (start == Start::Service || start == Start::Resume) {
			// Between two units (at a guest boundary) the next one keeps its start.
			if (m_unit.open) {
				m_unit.Close(m_totals.resolver);
				m_next_start = start;
			}
			return;
		}
		m_unit.Close(m_totals.resolver);
		m_next_start = start;
		m_guest.Close(m_totals.guest);
		m_next_guest = start;
		m_held.Close(m_totals.held);
		m_next_held = start;
		if (start == Start::Submission) {
			m_totals.submissions++;
			m_submission_work = false;
		}
	}

	void Op(OpKind kind) {
		// Changes since the previous op belong to the units open then.
		ScanStructure();
		if (m_resume_pending) {
			NoteResume();
		}
		if (!m_guest.open) {
			m_guest.Open(m_next_guest);
		}
		if (!m_held.open) {
			m_held.Open(m_next_held);
		}
		if (!m_unit.open) {
			m_unit.Open(m_next_start);
		}
		m_totals.ops++;
		switch (kind) {
			case OpKind::DrawIndex:
			case OpKind::DrawAuto:
			case OpKind::DrawIndirect:
			case OpKind::DrawIndirectMulti:
				m_unit.draws++;
				m_guest.draws++;
				m_held.draws++;
				m_totals.draws++;
				m_submission_work = true;
				break;
			case OpKind::DispatchDirect:
			case OpKind::DispatchIndirect:
				m_unit.dispatches++;
				m_guest.dispatches++;
				m_held.dispatches++;
				m_totals.dispatches++;
				m_submission_work = true;
				break;
			default: break;
		}
	}

	void Suspended() { m_waited = true; }

	void OrderingOp(OpKind kind) {
		if (kind == OpKind::Flip) {
			m_totals.flips++;
			Boundary(Start::Flip);
			return;
		}
		m_totals.lockstep_kinds[static_cast<size_t>(kind)]++;
		(m_submission_work ? m_totals.lockstep_later : m_totals.lockstep_first)++;
		const bool waited = m_waited;
		m_waited          = false;
		Boundary(waited ? Start::LockstepWaited : Start::Lockstep);
	}

	void ServiceKinds(uint32_t kinds) {
		m_totals.service_masks[kinds & (ServiceMaskCount - 1u)]++;
		if ((kinds & UrgentKinds) != 0) {
			HeldBreak(Start::Service);
		}
	}

	void ServiceBetween(ServiceKind kind) {
		m_totals.between[static_cast<size_t>(kind)]++;
		m_foreign |= 1u << static_cast<uint32_t>(kind);
	}

	void QueueSlice(uint32_t queue) {
		if (queue != 0) {
			m_foreign |= ComputeSliceBit;
		}
	}

	void CpWrite(uint64_t address, uint64_t size, uint32_t queue, CpWriter writer) {
		// Per dword, at most 16 (labels are 4 or 8 bytes).
		const auto words = std::min<uint64_t>((size + 3u) / 4u, 16u);
		for (uint64_t w = 0; w < words; w++) {
			m_writers[(address & ~uint64_t {3}) + w * 4u] = {queue, writer, m_totals.submissions};
		}
	}

	void Wait(uint64_t address, uint32_t queue, WaitPath path) {
		if (queue != 0) {
			m_totals.compute_waits++;
			return;
		}
		auto       writer = WaitWriter::Unknown;
		const auto found  = m_writers.find(address & ~uint64_t {3});
		if (found != m_writers.end()) {
			const auto& w    = found->second;
			const bool  same = w.queue == 0 && w.submission == m_totals.submissions;
			if (w.writer == CpWriter::Label) {
				writer = w.queue != 0 ? WaitWriter::LabelCompute
				         : same       ? WaitWriter::LabelSame
				                      : WaitWriter::LabelEarlier;
			} else {
				writer = same ? WaitWriter::WriteDataSame : WaitWriter::WriteDataOther;
			}
		}
		m_totals.graphics_waits[static_cast<size_t>(path)][static_cast<size_t>(writer)]++;
	}

	void SliceEnded(SliceEnd reason) {
		m_totals.slice_ends[static_cast<size_t>(reason)]++;
		if (reason != SliceEnd::Complete) {
			m_resume_pending = true;
			m_resume_reason  = reason;
			m_foreign        = 0;
		}
		Boundary(Start::Resume);
		const auto now = PaceLog::NowNs();
		if (m_interval_start == 0) {
			m_interval_start = now;
			m_interval_base  = m_totals;
		} else if (now - m_interval_start >= IntervalNs) {
			Print("10s", m_interval_base);
			m_interval_start = now;
			m_interval_base  = m_totals;
		}
	}

	void Report() {
		Boundary(Start::Resume);
		m_guest.Close(m_totals.guest);
		m_held.Close(m_totals.held);
		Print("total", Totals {});
	}

private:
	void HeldBreak(Start start) {
		ScanStructure();
		if (m_held.open) {
			m_held.Close(m_totals.held);
			m_next_held = start;
		}
	}

	void NoteResume() {
		m_resume_pending = false;
		const auto r     = static_cast<size_t>(m_resume_reason);
		m_totals.resumes[r]++;
		m_totals.resumes_compute[r] += (m_foreign & ComputeSliceBit) != 0 ? 1u : 0u;
		m_totals.resumes_held[r] += (m_foreign & ~ComputeSliceBit & ~UrgentKinds) != 0 ? 1u : 0u;
		m_totals.resumes_urgent[r] += (m_foreign & UrgentKinds) != 0 ? 1u : 0u;
		if ((m_foreign & UrgentKinds) != 0) {
			HeldBreak(Start::Resume);
		}
	}

	// Structure changes since the last scan: buffer (structure log) and image registrations.
	void ScanStructure() {
		const auto structure = Coherence::g_structure_log.Generation();
		const auto now       = Coherence::g_log.Generation();
		if (m_scanned == 0) {
			m_structure_seen = structure;
			m_scanned        = now;
			return;
		}
		bool changed = structure != m_structure_seen;
		if (now - m_scanned >= Coherence::Log::Capacity) {
			m_totals.log_overflows++;
			changed = true;
		} else {
			for (auto generation = m_scanned + 1u; !changed && generation <= now; generation++) {
				Coherence::Range  range {};
				Coherence::Source source {};
				if (!Coherence::g_log.Read(generation, range, source)) {
					m_totals.log_overflows++;
					changed = true;
					break;
				}
				changed = source == Coherence::Source::ImageRegister ||
				          source == Coherence::Source::ImageUnregister;
			}
		}
		m_structure_seen = structure;
		m_scanned        = now;
		if (changed) {
			if (m_unit.open) {
				m_unit.Structure();
			}
			if (m_guest.open) {
				m_guest.Structure();
			}
			if (m_held.open) {
				m_held.Structure();
			}
		}
	}

	void PrintLevel(const char* label, const char* level, const LevelTotals& t, const LevelTotals& b,
	                uint64_t draws, uint64_t flips) const {
		const auto pct = [&](uint64_t part) { return draws != 0 ? 100.0 * double(part) / double(draws) : 0.0; };
		const auto per = [&](uint64_t part) { return flips != 0 ? double(part) / double(flips) : 0.0; };
		std::printf("UnitCensus %s %s starts (units/f, draws %%, clean draws %%, prefix draws %%, structured "
		            "units/f, dispatches/f):",
		            label, level);
		for (size_t s = 0; s < StartCount; s++) {
			if (t.units[s] == b.units[s]) {
				continue;
			}
			std::printf(" %s %.1f/%.1f%%/%.1f%%/%.1f%%/%.1f/%.1f", StartNames[s], per(t.units[s] - b.units[s]),
			            pct(t.draws[s] - b.draws[s]), pct(t.clean_draws[s] - b.clean_draws[s]),
			            pct(t.prefix_draws[s] - b.prefix_draws[s]), per(t.structured[s] - b.structured[s]),
			            per(t.dispatches[s] - b.dispatches[s]));
		}
		std::printf("\nUnitCensus %s %s sizes (units/f, draws %%):", label, level);
		for (size_t k = 0; k < BucketCount; k++) {
			std::printf(" %s %.1f/%.1f%%", BucketNames[k], per(t.size_units[k] - b.size_units[k]),
			            pct(t.size_draws[k] - b.size_draws[k]));
		}
		std::printf("\n");
	}

	void Print(const char* label, const Totals& base) const {
		const auto& t     = m_totals;
		const auto  draws = t.draws - base.draws;
		const auto  flips = t.flips - base.flips;
		const auto  per   = [&](uint64_t part) { return flips != 0 ? double(part) / double(flips) : 0.0; };
		std::printf("UnitCensus %s: flips %" PRIu64 " submissions/f %.1f ops/f %.0f draws/f %.0f dispatches/f %.0f "
		            "lockstep/f first %.1f later %.1f log overflows %" PRIu64 "; lockstep kinds/f:",
		            label, flips, per(t.submissions - base.submissions), per(t.ops - base.ops), per(draws),
		            per(t.dispatches - base.dispatches), per(t.lockstep_first - base.lockstep_first),
		            per(t.lockstep_later - base.lockstep_later), t.log_overflows - base.log_overflows);
		for (size_t k = 0; k < KindCount; k++) {
			if (t.lockstep_kinds[k] != base.lockstep_kinds[k]) {
				std::printf(" %s %.1f", OpKindName(static_cast<OpKind>(k)),
				            per(t.lockstep_kinds[k] - base.lockstep_kinds[k]));
			}
		}
		std::printf("\n");
		PrintLevel(label, "guest", t.guest, base.guest, draws, flips);
		PrintLevel(label, "resolver", t.resolver, base.resolver, draws, flips);
		PrintLevel(label, "held", t.held, base.held, draws, flips);
		std::printf("UnitCensus %s services/f: boundaries by kinds", label);
		for (size_t mask = 1; mask < ServiceMaskCount; mask++) {
			if (t.service_masks[mask] == base.service_masks[mask]) {
				continue;
			}
			std::printf(" ");
			const char* separator = "";
			for (size_t k = 0; k < ServiceKindCount; k++) {
				if ((mask >> k) & 1u) {
					std::printf("%s%s", separator, ServiceKindNames[k]);
					separator = "+";
				}
			}
			std::printf(" %.2f", per(t.service_masks[mask] - base.service_masks[mask]));
		}
		std::printf("; between slices");
		for (size_t k = 0; k < ServiceKindCount; k++) {
			if (t.between[k] != base.between[k]) {
				std::printf(" %s %.2f", ServiceKindNames[k], per(t.between[k] - base.between[k]));
			}
		}
		std::printf("\nUnitCensus %s slices/f (ends, resumes after compute/held/sync services):",
		            label);
		for (size_t r = 0; r < SliceEndCount; r++) {
			std::printf(" %s %.2f (%.2f: %.2f/%.2f/%.2f)", SliceEndNames[r],
			            per(t.slice_ends[r] - base.slice_ends[r]),
			            per(t.resumes[r] - base.resumes[r]),
			            per(t.resumes_compute[r] - base.resumes_compute[r]),
			            per(t.resumes_held[r] - base.resumes_held[r]),
			            per(t.resumes_urgent[r] - base.resumes_urgent[r]));
		}
		std::printf(
		    "\nUnitCensus %s waits/f (graphics, by path and last command-processor writer):",
		    label);
		for (size_t p = 0; p < WaitPathCount; p++) {
			for (size_t w = 0; w < WaitWriterCount; w++) {
				const auto n = t.graphics_waits[p][w] - base.graphics_waits[p][w];
				if (n != 0) {
					std::printf(" %s/%s %.2f", WaitPathNames[p], WaitWriterNames[w], per(n));
				}
			}
		}
		std::printf("; compute %.2f\n", per(t.compute_waits - base.compute_waits));
		std::fflush(stdout);
	}

	Totals   m_totals;
	Totals   m_interval_base;
	uint64_t m_interval_start  = 0;
	Unit     m_unit;
	Unit     m_guest;
	Unit     m_held;
	Start    m_next_held      = Start::Submission;
	bool     m_resume_pending = false;
	SliceEnd m_resume_reason  = SliceEnd::Complete;
	uint32_t m_foreign        = 0;
	struct Writer {
		uint32_t queue      = 0;
		CpWriter writer     = CpWriter::Label;
		uint64_t submission = 0;
	};
	std::unordered_map<uint64_t, Writer> m_writers; // by dword address
	Start    m_next_start      = Start::Resume;
	Start    m_next_guest      = Start::Submission;
	bool     m_waited          = false;
	bool     m_submission_work = false;
	uint64_t m_structure_seen  = 0;
	uint64_t m_scanned         = 0;
};

namespace {
Census g_census;
} // namespace

namespace Detail {
void Boundary(Start start) {
	g_census.Boundary(start);
}
void Op(OpKind kind) {
	g_census.Op(kind);
}
void OrderingOp(OpKind kind) {
	g_census.OrderingOp(kind);
}
void Suspended() {
	g_census.Suspended();
}
void SliceEnded(SliceEnd reason) {
	g_census.SliceEnded(reason);
}
void ServiceKinds(uint32_t kinds) {
	g_census.ServiceKinds(kinds);
}
void ServiceBetween(ServiceKind kind) {
	g_census.ServiceBetween(kind);
}
void QueueSlice(uint32_t queue) {
	g_census.QueueSlice(queue);
}
void CpWrite(uint64_t address, uint64_t size, uint32_t queue, CpWriter writer) {
	g_census.CpWrite(address, size, queue, writer);
}
void Wait(uint64_t address, uint32_t queue, WaitPath path) {
	g_census.Wait(address, queue, path);
}
void Report() {
	g_census.Report();
}
} // namespace Detail

} // namespace Libs::Graphics::CpSeq::UnitCensus
