#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_

#include "graphics/guest_gpu/command_processor/cpOps.h"

#include <cstdint>

// KYTY_CP_UNIT_CENSUS=1: the resolver's units and their draws, counted (docs/PARALLEL-RESOLVER.md 9).
namespace Libs::Graphics::CpSeq::UnitCensus {

enum class Start : uint8_t {
	Submission,     // StreamBegin
	Lockstep,       // after a lockstep op that passed when first executed
	LockstepWaited, // after a lockstep op that suspended the queue first
	Flip,           // after a flip
	Service,        // service commands ran between two ops (not a guest boundary)
	Resume,         // a slice resumed after other queues or services ran (not a guest boundary)
	Count,
};

// Whether the census is on (read once from the environment).
class Gate {
public:
	[[nodiscard]] static bool On() noexcept { return s_on; }

private:
	friend class Census;
	inline static bool s_on = false;
};

namespace Detail {
void Boundary(Start start);
void Op(OpKind kind);
void OrderingOp(OpKind kind);
void SliceEnd();
void Suspended();
void Report();
} // namespace Detail

// The open unit ends; the next op starts one of this kind.
inline void NoteBoundary(Start start) {
	if (Gate::On()) [[unlikely]] {
		Detail::Boundary(start);
	}
}
// An op about to execute in the open unit.
inline void NoteOp(OpKind kind) {
	if (Gate::On()) [[unlikely]] {
		Detail::Op(kind);
	}
}
// A lockstep op or flip that executed (not suspended): it ends the unit.
inline void NoteOrderingOp(OpKind kind) {
	if (Gate::On()) [[unlikely]] {
		Detail::OrderingOp(kind);
	}
}
// A lockstep op suspended the queue; it executes again in a later slice.
inline void NoteSuspended() {
	if (Gate::On()) [[unlikely]] {
		Detail::Suspended();
	}
}
// The resolver leaves the submission (complete, suspended or yielded) until its next slice.
class SliceScope {
public:
	SliceScope() = default;
	~SliceScope() {
		if (Gate::On()) [[unlikely]] {
			Detail::SliceEnd();
		}
	}
	SliceScope(const SliceScope&)            = delete;
	SliceScope& operator=(const SliceScope&) = delete;
};
// Totals since the start, at idle.
inline void Report() {
	if (Gate::On()) [[unlikely]] {
		Detail::Report();
	}
}

} // namespace Libs::Graphics::CpSeq::UnitCensus

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_
