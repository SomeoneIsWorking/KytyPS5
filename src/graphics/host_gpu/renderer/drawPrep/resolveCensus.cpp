#include "graphics/host_gpu/renderer/drawPrep/resolveCensus.h"

#include "common/paceLog.h"
#include "graphics/host_gpu/coherenceLog.h"
#include "graphics/host_gpu/memoryTracker.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace Libs::Graphics::DrawPrep::ResolveCensus {

namespace {

constexpr auto     SourceCount   = static_cast<size_t>(Coherence::Source::Count);
constexpr auto     SerialCount   = static_cast<size_t>(Serial::Count);
constexpr auto     ActionCount   = static_cast<size_t>(Action::Count);
constexpr uint64_t ScanLimit     = 4096;
constexpr size_t   StructureRing = 4096;
constexpr uint64_t IntervalNs    = 10'000'000'000ull;

constexpr std::array<const char*, SourceCount> SourceNames {
    "universe",  "bufdirty+",  "bufdirty-",  "pubbegin",  "pubend",   "revisions", "imgreg",
    "imgunreg",  "imggpu",     "imgclear",   "trkgpu+",   "trkgpu-",  "trkdown",   "trkreadback",
    "map",       "unmap",      "occlusion",  "lodstats",  "cpwrite",  "test",
};
constexpr std::array<const char*, SerialCount> SerialNames {
    "noplan", "createbuf", "newimage", "newview", "written", "bda", "rejoin", "indirect", "mesh",
};
constexpr std::array<const char*, ActionCount> ActionNames {"fullmiss", "imagerefresh"};

struct Totals {
	uint64_t draws        = 0;
	uint64_t adoptable    = 0;
	uint64_t serial_any   = 0;
	uint64_t invalid_any  = 0;
	uint64_t invalid_only = 0; // invalidated, not serial
	// Adoptable if image GPU-ownership entries (imggpu, imgclear) were not part of the key.
	uint64_t adoptable_without_imggpu = 0;
	uint64_t buffer_conflicts         = 0;
	uint64_t image_conflicts          = 0;
	uint64_t structure_conflicts      = 0;
	uint64_t fault_since              = 0;
	uint64_t scan_overflow            = 0;
	uint64_t scan_unknown             = 0;
	uint64_t entries_scanned          = 0;
	uint64_t buffer_reads             = 0;
	uint64_t image_reads              = 0;
	std::array<uint64_t, SerialCount> serial {};
	std::array<uint64_t, ActionCount> actions {};
	// Draws with at least one conflicting entry of the source (buffer or image ranges).
	std::array<uint64_t, SourceCount> conflict_sources {};
	// Every entry scanned, by source.
	std::array<uint64_t, SourceCount> entry_sources {};
};

struct StructureEvent {
	uint64_t        generation = 0;
	Coherence::Range range;
};

} // namespace

class Census {
public:
	Census() {
		const char* value = std::getenv("KYTY_DRAW_RESOLVE_CENSUS");
		Gate::s_on        = value != nullptr && std::strcmp(value, "1") == 0;
	}

	void Begin(uint64_t prep_generation, uint64_t fault_generation) {
		m_open             = true;
		m_prep_generation  = prep_generation;
		m_start_generation = Coherence::Generation();
		m_fault_since      = prep_generation != 0 && fault_generation >= prep_generation;
		m_serial           = 0;
		m_buffer_ranges.clear();
		m_image_ranges.clear();
	}

	void End() {
		m_open = false;
		auto& t = m_totals;
		t.draws++;
		t.buffer_reads += m_buffer_ranges.size();
		t.image_reads += m_image_ranges.size();
		Normalize(m_buffer_ranges);
		Normalize(m_image_ranges);
		std::array<bool, SourceCount> buffer_hit {};
		std::array<bool, SourceCount> image_hit {};
		bool overflow = false;
		bool unknown  = false;
		if (m_prep_generation == 0) {
			m_serial |= Bit(Serial::NoPlan);
		} else if (m_start_generation - m_prep_generation > ScanLimit) {
			overflow = true;
		} else {
			for (auto g = m_prep_generation + 1u; g <= m_start_generation; g++) {
				Coherence::Range  range;
				Coherence::Source source = Coherence::Source::Universe;
				if (!Coherence::g_log.Read(g, range, source)) {
					unknown = true;
					break;
				}
				const auto s = static_cast<size_t>(source);
				t.entries_scanned++;
				t.entry_sources[s]++;
				buffer_hit[s] = buffer_hit[s] || Coherence::Log::IntersectsAny(range, m_buffer_ranges);
				image_hit[s]  = image_hit[s] || Coherence::Log::IntersectsAny(range, m_image_ranges);
			}
		}
		bool structure = false;
		for (const auto& event: m_structure) {
			if (event.generation > m_prep_generation && event.generation <= m_start_generation &&
			    Coherence::Log::IntersectsAny(event.range, m_buffer_ranges)) {
				structure = true;
				break;
			}
		}
		bool buffer_conflict = false;
		bool image_conflict  = false;
		bool other_conflict  = false; // any conflict but image GPU ownership
		for (size_t s = 0; s < SourceCount; s++) {
			if (buffer_hit[s] || image_hit[s]) {
				t.conflict_sources[s]++;
				const auto source = static_cast<Coherence::Source>(s);
				if (source != Coherence::Source::ImageGpuModified &&
				    source != Coherence::Source::ImageGpuClear) {
					other_conflict = true;
				}
			}
			buffer_conflict = buffer_conflict || buffer_hit[s];
			image_conflict  = image_conflict || image_hit[s];
		}
		t.buffer_conflicts += buffer_conflict ? 1u : 0u;
		t.image_conflicts += image_conflict ? 1u : 0u;
		t.structure_conflicts += structure ? 1u : 0u;
		t.fault_since += m_fault_since ? 1u : 0u;
		t.scan_overflow += overflow ? 1u : 0u;
		t.scan_unknown += unknown ? 1u : 0u;
		for (size_t r = 0; r < SerialCount; r++) {
			t.serial[r] += (m_serial & (1u << r)) != 0 ? 1u : 0u;
		}
		const bool serial      = m_serial != 0;
		const bool rest        = structure || m_fault_since || overflow || unknown;
		const bool invalidated = buffer_conflict || image_conflict || rest;
		t.serial_any += serial ? 1u : 0u;
		t.invalid_any += invalidated ? 1u : 0u;
		t.invalid_only += invalidated && !serial ? 1u : 0u;
		t.adoptable += !serial && !invalidated ? 1u : 0u;
		t.adoptable_without_imggpu += !serial && !other_conflict && !rest ? 1u : 0u;
	}

	[[nodiscard]] bool Open() const noexcept { return m_open; }

	void BufferRead(uint64_t address, uint64_t size) {
		m_buffer_ranges.push_back(Coherence::MakeRange(address, size));
	}
	void ImageRead(uint64_t address, uint64_t size) {
		m_image_ranges.push_back(Coherence::MakeRange(address, size));
	}
	void SerialReason(Serial reason) { m_serial |= Bit(reason); }
	void Act(Action action) { m_totals.actions[static_cast<size_t>(action)]++; }

	void Structure(uint64_t address, uint64_t size) {
		m_structure[m_structure_next++ % StructureRing] = {Coherence::Generation(),
		                                                   Coherence::MakeRange(address, size)};
	}

	void PrintSummary() {
		const auto now = PaceLog::NowNs();
		if (m_last_ns == 0) {
			m_last_ns = now;
			m_last    = m_totals;
			return;
		}
		if (now - m_last_ns < IntervalNs) {
			return;
		}
		Print("10s", m_last);
		m_last_ns = now;
		m_last    = m_totals;
	}

	void Report() { Print("total", Totals {}); }

private:
	static uint32_t Bit(Serial reason) noexcept { return 1u << static_cast<uint32_t>(reason); }

	static void Normalize(std::vector<Coherence::Range>& ranges) {
		std::erase_if(ranges, [](const Coherence::Range& r) { return r.begin >= r.end; });
		std::sort(ranges.begin(), ranges.end(),
		          [](const Coherence::Range& a, const Coherence::Range& b) { return a.begin < b.begin; });
		size_t out = 0;
		for (const auto& range: ranges) {
			if (out != 0 && range.begin <= ranges[out - 1].end) {
				ranges[out - 1].end = std::max(ranges[out - 1].end, range.end);
			} else {
				ranges[out++] = range;
			}
		}
		ranges.resize(out);
	}

	void Print(const char* label, const Totals& base) const {
		const auto& t     = m_totals;
		const auto  draws = t.draws - base.draws;
		if (draws == 0) {
			return;
		}
		const auto pct = [&](uint64_t now, uint64_t then) {
			return 100.0 * static_cast<double>(now - then) / static_cast<double>(draws);
		};
		const auto per = [&](uint64_t now, uint64_t then) {
			return static_cast<double>(now - then) / static_cast<double>(draws);
		};
		std::printf("DrawResolve %s: draws %" PRIu64 " adoptable %.1f%% (without imggpu %.1f%%) "
		            "serial %.1f%% invalidated %.1f%% (only %.1f%%: buffers %.1f%% images %.1f%% "
		            "structure %.1f%% fault %.1f%% overflow %.1f%% unknown %.1f%%) entries/draw %.1f "
		            "reads/draw %.1f+%.1f\n",
		            label, draws, pct(t.adoptable, base.adoptable),
		            pct(t.adoptable_without_imggpu, base.adoptable_without_imggpu),
		            pct(t.serial_any, base.serial_any), pct(t.invalid_any, base.invalid_any),
		            pct(t.invalid_only, base.invalid_only), pct(t.buffer_conflicts, base.buffer_conflicts),
		            pct(t.image_conflicts, base.image_conflicts),
		            pct(t.structure_conflicts, base.structure_conflicts),
		            pct(t.fault_since, base.fault_since), pct(t.scan_overflow, base.scan_overflow),
		            pct(t.scan_unknown, base.scan_unknown), per(t.entries_scanned, base.entries_scanned),
		            per(t.buffer_reads, base.buffer_reads), per(t.image_reads, base.image_reads));
		std::printf("DrawResolve %s serial:", label);
		for (size_t r = 0; r < SerialCount; r++) {
			std::printf(" %s %.1f%%", SerialNames[r], pct(t.serial[r], base.serial[r]));
		}
		std::printf(" | actions/draw:");
		for (size_t a = 0; a < ActionCount; a++) {
			std::printf(" %s %.2f", ActionNames[a], per(t.actions[a], base.actions[a]));
		}
		std::printf("\nDrawResolve %s conflicts (draws %%) / entries per draw:", label);
		for (size_t s = 0; s < SourceCount; s++) {
			const auto conflicts = t.conflict_sources[s] - base.conflict_sources[s];
			const auto entries   = t.entry_sources[s] - base.entry_sources[s];
			if (conflicts != 0 || entries != 0) {
				std::printf(" %s %.1f%%/%.2f", SourceNames[s], pct(t.conflict_sources[s], base.conflict_sources[s]),
				            per(t.entry_sources[s], base.entry_sources[s]));
			}
		}
		std::printf("\n");
	}

	bool                          m_open             = false;
	bool                          m_fault_since      = false;
	uint32_t                      m_serial           = 0;
	uint64_t                      m_prep_generation  = 0;
	uint64_t                      m_start_generation = 0;
	std::vector<Coherence::Range> m_buffer_ranges;
	std::vector<Coherence::Range> m_image_ranges;
	std::array<StructureEvent, StructureRing> m_structure {};
	uint64_t                      m_structure_next = 0;
	Totals                        m_totals;
	Totals                        m_last;
	uint64_t                      m_last_ns = 0;
};

namespace {
Census g_census;
} // namespace

namespace Detail {

void Begin(uint64_t prep_generation, const MemoryTracker& tracker) {
	g_census.Begin(prep_generation, tracker.CpuMutationGeneration());
}
void End() {
	g_census.End();
}
void BufferRead(uint64_t address, uint64_t size) {
	if (g_census.Open()) {
		g_census.BufferRead(address, size);
	}
}
void ImageRead(uint64_t address, uint64_t size) {
	if (g_census.Open()) {
		g_census.ImageRead(address, size);
	}
}
void SerialReason(Serial reason) {
	if (g_census.Open()) {
		g_census.SerialReason(reason);
	}
}
void Act(Action action) {
	if (g_census.Open()) {
		g_census.Act(action);
	}
}
void Structure(uint64_t address, uint64_t size) {
	g_census.Structure(address, size);
}
void PrintSummary() {
	g_census.PrintSummary();
}
void Report() {
	g_census.Report();
}

} // namespace Detail

} // namespace Libs::Graphics::DrawPrep::ResolveCensus
