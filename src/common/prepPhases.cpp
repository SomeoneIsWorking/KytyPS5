#include "common/prepPhases.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

namespace Common::PrepPhases {

namespace {

constexpr size_t PhaseCount = static_cast<size_t>(Phase::Count);
constexpr size_t SubCount   = static_cast<size_t>(Sub::Count);

constexpr size_t GroupCount = static_cast<size_t>(Group::Count);

struct SharedSums {
	std::atomic<uint64_t>                         slots {0};
	std::atomic<uint64_t>                         total {0};
	std::atomic<uint64_t>                         reads {0};
	std::atomic<uint64_t>                         bytes {0};
	std::array<std::atomic<uint64_t>, PhaseCount> phase {};
	std::array<std::atomic<uint64_t>, SubCount>   sub {};
	std::atomic<uint64_t> textures {0}; // different ones, summed over frames
	std::atomic<uint64_t> pixel_stages {0};
};
struct Results { // of the open frame
	std::mutex                   mutex;
	std::unordered_set<uint64_t> textures;
	std::unordered_set<uint64_t> pixel_stages;
};

struct Shared {
	std::array<SharedSums, GroupCount> groups {};
	std::array<Results, GroupCount>    results {};
	std::atomic<uint64_t>              frames {0};
	std::atomic<uint64_t>              interval_ns {0};
	std::atomic<uint64_t>              interval_tsc {0};
	std::atomic<bool>                  printing {false};
};

Shared& GetShared() {
	static Shared shared;
	return shared;
}

// 0: a line every 10 s.
uint64_t FramesPerLine() {
	static const uint64_t frames = [] {
		const auto* value = std::getenv("KYTY_DRAW_PREP_PHASES_FRAMES");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : uint64_t {0};
	}();
	return frames;
}

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

void PrintGroup(SharedSums& g, Group group, double seconds, uint64_t frames, double us_per_tick) {
	const auto slots = g.slots.exchange(0);
	if (slots == 0) {
		return;
	}
	const double per = us_per_tick / static_cast<double>(slots);
	static constexpr std::array<const char*, GroupCount> group_names = {"other", "solid", "prepass",
	                                                                    "shadows"};
	static constexpr std::array<const char*, PhaseCount> phase_names = {
	    "reset", "vsprog", "psprog", "pslookup", "psmat",  "psbind", "vslookup",
	    "vsmat", "vsbind", "finish", "cert",     "runkey", "plan",   "complete"};
	static constexpr std::array<const char*, SubCount> sub_names = {
	    "reads", "srt", "buffers", "images", "samplers", "plantex", "planpipe", "planbuf"};
	const double          fcount = static_cast<double>(std::max<uint64_t>(1, frames));
	const double          scount = static_cast<double>(slots);
	const double          total  = static_cast<double>(g.total.exchange(0)) * per;
	std::array<char, 512> line {};
	std::snprintf(line.data(), line.size(),
	              "PrepPhases %.0fs %s: frames %" PRIu64 " slots %" PRIu64
	              " (%.0f/f) total %.2f us/slot (%.1f ms/f) reads %.1f/slot %.0f B/slot"
	              " different textures %.1f/f pixel stages %.1f/f |",
	              seconds, group_names[static_cast<size_t>(group)], frames, slots, scount / fcount,
	              total, total * scount * 1e-3 / fcount,
	              static_cast<double>(g.reads.exchange(0)) / scount,
	              static_cast<double>(g.bytes.exchange(0)) / scount,
	              static_cast<double>(g.textures.exchange(0)) / fcount,
	              static_cast<double>(g.pixel_stages.exchange(0)) / fcount);
	std::string text(line.data());
	const auto  append = [&](const char* name, std::atomic<uint64_t>& ticks) {
		std::snprintf(line.data(), line.size(), " %s %.2f", name,
		              static_cast<double>(ticks.exchange(0)) * per);
		text += line.data();
	};
	for (size_t i = 0; i < PhaseCount; i++) {
		append(phase_names[i], g.phase[i]);
	}
	text += " | sub";
	for (size_t i = 0; i < SubCount; i++) {
		append(sub_names[i], g.sub[i]);
	}
	std::printf("%s\n", text.c_str());
}

// `due`: the frames of a line are over.
void MaybePrint(Shared& g, bool due) {
	const auto now_ns  = NowNs();
	const auto now_tsc = Tsc();
	auto       begin   = g.interval_ns.load(std::memory_order_relaxed);
	if (begin == 0) {
		uint64_t expected = 0;
		if (g.interval_ns.compare_exchange_strong(expected, now_ns)) {
			g.interval_tsc.store(now_tsc, std::memory_order_relaxed);
		}
		return;
	}
	if ((!due && (FramesPerLine() != 0 || now_ns - begin < 10'000'000'000ull)) ||
	    g.printing.exchange(true)) {
		return;
	}
	begin                = g.interval_ns.load(std::memory_order_relaxed);
	const auto begin_tsc = g.interval_tsc.load(std::memory_order_relaxed);
	g.interval_ns.store(now_ns, std::memory_order_relaxed);
	g.interval_tsc.store(now_tsc, std::memory_order_relaxed);
	const double us_per_tick = static_cast<double>(now_ns - begin) * 1e-3 /
	                           static_cast<double>(std::max<uint64_t>(1, now_tsc - begin_tsc));
	const auto   frames = g.frames.exchange(0);
	const double seconds = static_cast<double>(now_ns - begin) * 1e-9;
	for (size_t group = 0; group < GroupCount; group++) {
		PrintGroup(g.groups[group], static_cast<Group>(group), seconds, frames, us_per_tick);
	}
	std::fflush(stdout);
	g.printing.store(false);
}

} // namespace

namespace Detail {
bool ReadEnabled() {
	const auto* value = std::getenv("KYTY_DRAW_PREP_PHASES");
	return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

namespace {
void Add(SharedSums& to, const Sums& sums) {
	to.slots.fetch_add(sums.slots, std::memory_order_relaxed);
	to.total.fetch_add(sums.total, std::memory_order_relaxed);
	to.reads.fetch_add(sums.reads, std::memory_order_relaxed);
	to.bytes.fetch_add(sums.bytes, std::memory_order_relaxed);
	for (size_t i = 0; i < PhaseCount; i++) {
		to.phase[i].fetch_add(sums.phase[i], std::memory_order_relaxed);
	}
	for (size_t i = 0; i < SubCount; i++) {
		to.sub[i].fetch_add(sums.sub[i], std::memory_order_relaxed);
	}
}
} // namespace

void Close(ThreadState& state) {
	const auto& open = state.open;
	auto&       sums = state.groups[static_cast<size_t>(state.group)];
	sums.slots++;
	sums.total += open.total;
	sums.reads += open.reads;
	sums.bytes += open.bytes;
	for (size_t i = 0; i < PhaseCount; i++) {
		sums.phase[i] += open.phase[i];
	}
	for (size_t i = 0; i < SubCount; i++) {
		sums.sub[i] += open.sub[i];
	}
	if ((++state.slots & 15u) != 0u) {
		return;
	}
	auto& g = GetShared();
	for (size_t group = 0; group < GroupCount; group++) {
		if (state.groups[group].slots != 0) {
			Add(g.groups[group], state.groups[group]);
			state.groups[group] = {};
		}
	}
	MaybePrint(g, false);
}
} // namespace Detail

void NoteResults(Group group, uint64_t textures, uint64_t pixel_stage) {
	if (!Enabled()) {
		return;
	}
	auto&                  results = GetShared().results[static_cast<size_t>(group)];
	const std::scoped_lock lock(results.mutex);
	results.textures.insert(textures);
	results.pixel_stages.insert(pixel_stage);
}

void NoteFrame() {
	if (!Enabled()) {
		return;
	}
	auto& g = GetShared();
	for (size_t group = 0; group < GroupCount; group++) {
		auto&                  results = g.results[group];
		const std::scoped_lock lock(results.mutex);
		g.groups[group].textures.fetch_add(results.textures.size(), std::memory_order_relaxed);
		g.groups[group].pixel_stages.fetch_add(results.pixel_stages.size(),
		                                       std::memory_order_relaxed);
		results.textures.clear();
		results.pixel_stages.clear();
	}
	const auto frames = g.frames.fetch_add(1, std::memory_order_relaxed) + 1u;
	if (FramesPerLine() != 0 && frames >= FramesPerLine()) {
		MaybePrint(g, true);
	}
}

} // namespace Common::PrepPhases
