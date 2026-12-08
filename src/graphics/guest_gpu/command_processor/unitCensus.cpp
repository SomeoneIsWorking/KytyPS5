#include "graphics/guest_gpu/command_processor/unitCensus.h"

#include "common/paceLog.h"
#include "graphics/host_gpu/coherenceLog.h"

#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics::CpSeq::UnitCensus {

namespace {

constexpr auto     StartCount  = static_cast<size_t>(Start::Count);
constexpr auto     KindCount   = static_cast<size_t>(OpKind::Count);
constexpr uint64_t IntervalNs  = 10'000'000'000ull;
constexpr size_t   BucketCount = 6;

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
		Gate::s_on        = value != nullptr && std::strcmp(value, "1") == 0;
	}

	void Boundary(Start start) {
		ScanStructure();
		m_unit.Close(m_totals.resolver);
		m_next_start = start;
		if (start == Start::Service || start == Start::Resume) {
			return;
		}
		m_guest.Close(m_totals.guest);
		m_next_guest = start;
		if (start == Start::Submission) {
			m_totals.submissions++;
			m_submission_work = false;
		}
	}

	void Op(OpKind kind) {
		// Changes since the previous op belong to the units open then.
		ScanStructure();
		if (!m_guest.open) {
			m_guest.Open(m_next_guest);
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
				m_totals.draws++;
				m_submission_work = true;
				break;
			case OpKind::DispatchDirect:
			case OpKind::DispatchIndirect:
				m_unit.dispatches++;
				m_guest.dispatches++;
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

	void SliceEnd() {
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
		Print("total", Totals {});
	}

private:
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
		std::fflush(stdout);
	}

	Totals   m_totals;
	Totals   m_interval_base;
	uint64_t m_interval_start  = 0;
	Unit     m_unit;
	Unit     m_guest;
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
void SliceEnd() {
	g_census.SliceEnd();
}
void Report() {
	g_census.Report();
}
} // namespace Detail

} // namespace Libs::Graphics::CpSeq::UnitCensus
