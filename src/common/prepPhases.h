#ifndef KYTY_COMMON_PREPPHASES_H_
#define KYTY_COMMON_PREPPHASES_H_

#include "common/onceValue.h"

#include <atomic>
#include <cstdint>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <x86intrin.h>
#endif

// KYTY_DRAW_PREP_PHASES=1 (measurement only, default off): the split of a draw-prep slot's
// preparation (DrawPrep::Engine::Workers::PrepareClaimed, on a DrawPrep worker or the command
// processor stealing a slot) into consecutive phases, plus overlapping sub-buckets inside them
// (the recorded guest reads, the SRT refresh and descriptor evaluation of the materialization).
// One "PrepPhases" console line per 10 s and group of draws: us per slot for each phase and
// sub-bucket, and how many different textures and pixel stages a frame's draws have.
// KYTY_DRAW_PREP_PHASES_FRAMES=<n>: a line after every n guest frames instead.
// Timing is per thread (TSC), flushed into shared counters every 16 slots.
namespace Common::PrepPhases {

enum class Phase : uint8_t {
	Reset,         // Prepare's output reset, eligibility, coherence generations, export mapping
	VsProgram,     // PrepareProgram of the vertex/mesh stage (registers, shader header, key inputs)
	PsProgram,     // PrepareProgram of the pixel stage, dual-source blending, clip space
	PsLookup,      // pixel stage: program key and source lookup
	PsMaterialize, // pixel stage: MaterializeResources (SRT walk, V#/T#/S# evaluation)
	PsBind,        // pixel stage: permutation lookup and Bind
	VsLookup,      // parameter linking, vertex key and source lookup
	VsMaterialize, // vertex stage: MaterializeResources
	VsBind,        // vertex stage: permutation lookup and Bind
	Finish,        // the read set's Finish (sort and coalesce)
	Certificate,   // the certificate ranges (KYTY_DRAW_PREP_CERT_RANGES)
	RunKey,        // DrawRun structure key, repeat-trace hashes
	Plan,          // binding plan (and pipeline prefetch)
	Complete,      // the hand-off to the commit (Window::Complete)
	Count
};

enum class Sub : uint8_t {
	Reads,      // recorded guest reads: the clean gate, the copy and the record (inside the phases)
	SrtRefresh, // MaterializeResources: active sources, flat SRT buffer, uniform fill
	Buffers,    // MaterializeResources: V# evaluation (and fused specialization)
	Images,     // MaterializeResources: T# evaluation, indirect images
	Samplers,   // MaterializeResources: S# evaluation, the specialization
	PlanTextures, // binding plan: sampler lookups, texture keys and memo hints
	PlanPipeline, // binding plan: the pipeline lookup
	PlanBuffers,  // the buffer of every range
	Count
};

// The draws a slot belongs to, as its binding plan shows them.
enum class Group : uint8_t { Other, Solid, Prepass, Shadows, Count };

namespace Detail {
[[nodiscard]] bool ReadEnabled();

struct Sums {
	uint64_t slots = 0;
	uint64_t total = 0;
	uint64_t reads = 0;
	uint64_t bytes = 0;
	uint64_t phase[static_cast<size_t>(Phase::Count)] {};
	uint64_t sub[static_cast<size_t>(Sub::Count)] {};
};
struct ThreadState {
	bool     active = false;
	Group    group  = Group::Other; // of the open slot
	uint64_t start  = 0;
	uint64_t last   = 0;
	uint64_t slots  = 0;
	Sums     open; // the slot being timed
	Sums     groups[static_cast<size_t>(Group::Count)] {};
};
inline thread_local ThreadState t_state;

void Close(ThreadState& state);
} // namespace Detail

[[nodiscard]] inline bool Enabled() {
	static std::atomic<int64_t> enabled_once {OnceUnset};
	return static_cast<bool>(Once(enabled_once, [] { return Detail::ReadEnabled(); }));
}

[[nodiscard]] inline uint64_t Tsc() {
#if defined(_M_X64) || defined(__x86_64__)
	return __rdtsc();
#else
	return 0;
#endif
}

// Starts timing one slot on this thread.
inline void Begin() {
	if (!Enabled()) [[likely]] {
		return;
	}
	auto& s  = Detail::t_state;
	s.active = true;
	s.group  = Group::Other;
	s.open   = {};
	s.start  = Tsc();
	s.last   = s.start;
}

// The time since the previous mark (or Begin) belongs to `phase`.
inline void Mark(Phase phase) {
	auto& s = Detail::t_state;
	if (!s.active) [[likely]] {
		return;
	}
	const auto now = Tsc();
	s.open.phase[static_cast<size_t>(phase)] += now - s.last;
	s.last = now;
}

// Leaves out the time since the last mark: a diagnostic's own.
inline void Skip() {
	auto& s = Detail::t_state;
	if (s.active) {
		const auto now = Tsc();
		s.start += now - s.last;
		s.last = now;
	}
}

// Ends the slot: the time since the last mark belongs to `phase`.
inline void End(Phase phase) {
	auto& s = Detail::t_state;
	if (!s.active) [[likely]] {
		return;
	}
	Mark(phase);
	s.open.total = s.last - s.start;
	s.active     = false;
	Detail::Close(s);
}

inline void SetGroup(Group group) {
	Detail::t_state.group = group;
}
// What the slot's textures and whole pixel stage came to, as hashes. A frame's different ones
// are counted.
void NoteResults(Group group, uint64_t textures, uint64_t pixel_stage);

// Overlapping sub-bucket timing: SubStart() is 0 outside a timed slot.
[[nodiscard]] inline uint64_t SubStart() {
	return Detail::t_state.active ? Tsc() : 0;
}
inline void SubAdd(Sub sub, uint64_t start) {
	if (start != 0) {
		Detail::t_state.open.sub[static_cast<size_t>(sub)] += Tsc() - start;
	}
}
inline void NoteRead(uint64_t size) {
	auto& s = Detail::t_state;
	if (s.active) {
		s.open.reads++;
		s.open.bytes += size;
	}
}

// A guest frame boundary (the command processor's frame reset).
void NoteFrame();

} // namespace Common::PrepPhases

#endif // KYTY_COMMON_PREPPHASES_H_
