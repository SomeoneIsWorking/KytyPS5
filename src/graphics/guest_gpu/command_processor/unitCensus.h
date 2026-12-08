#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_

#include "graphics/guest_gpu/command_processor/cpOps.h"
#include "graphics/guest_gpu/serviceKind.h"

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

// Why the resolver left a submission before its end.
enum class SliceEnd : uint8_t {
	Complete,  // StreamEnd or a handoff
	Suspended, // a lockstep op has not passed
	Yielded,   // KYTY_GFX_SLICE_DRAWS: another queue had runnable work
	Starved,   // the sequencer had no op ready (other queues or a 2 ms bound)
	Count,
};

// A guest write the command processor itself makes.
enum class CpWriter : uint8_t { Label, WriteData };
// How a WAIT_REG_MEM resolved: on guest memory, on a pending end-of-pipe label's value
// (KYTY_LABEL_MODE=split), or not yet.
enum class WaitPath : uint8_t { Memory, Overlay, Failed, Count };

// Whether the census is on (read once from the environment).
class Gate {
public:
	[[nodiscard]] static bool On() noexcept { return g_on; }

private:
	friend class Census;
	inline static bool g_on = false;
};

namespace Detail {
void Boundary(Start start);
void Op(OpKind kind);
void OrderingOp(OpKind kind);
void SliceEnded(SliceEnd reason);
void Suspended();
void ServiceKinds(uint32_t kinds);
void ServiceBetween(ServiceKind kind);
void QueueSlice(uint32_t queue);
void CpWrite(uint64_t address, uint64_t size, uint32_t queue, CpWriter writer);
void Wait(uint64_t address, uint32_t queue, WaitPath path);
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
// The kinds (bit per ServiceKind) that ran at the last service boundary.
inline void NoteServiceKinds(uint32_t kinds) {
	if (Gate::On()) [[unlikely]] {
		Detail::ServiceKinds(kinds);
	}
}
// A service command the GPU thread ran between slices.
inline void NoteServiceBetween(ServiceKind kind) {
	if (Gate::On()) [[unlikely]] {
		Detail::ServiceBetween(kind);
	}
}
// A slice of `queue` (0: graphics) starts.
inline void NoteQueueSlice(uint32_t queue) {
	if (Gate::On()) [[unlikely]] {
		Detail::QueueSlice(queue);
	}
}
// The command processor of `queue` (0: graphics) wrote guest [address, address + size).
inline void NoteCpWrite(uint64_t address, uint64_t size, uint32_t queue, CpWriter writer) {
	if (Gate::On()) [[unlikely]] {
		Detail::CpWrite(address, size, queue, writer);
	}
}
// A WAIT_REG_MEM of `queue` on `address` was evaluated.
inline void NoteWait(uint64_t address, uint32_t queue, WaitPath path) {
	if (Gate::On()) [[unlikely]] {
		Detail::Wait(address, queue, path);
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
			Detail::SliceEnded(m_reason);
		}
	}
	SliceScope(const SliceScope&)            = delete;
	SliceScope& operator=(const SliceScope&) = delete;
	void        Set(SliceEnd reason) noexcept { m_reason = reason; }

private:
	SliceEnd m_reason = SliceEnd::Complete;
};
// Totals since the start, at idle.
inline void Report() {
	if (Gate::On()) [[unlikely]] {
		Detail::Report();
	}
}

} // namespace Libs::Graphics::CpSeq::UnitCensus

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_UNITCENSUS_H_
