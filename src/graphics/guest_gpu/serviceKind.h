#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_SERVICEKIND_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_SERVICEKIND_H_

#include <cstddef>
#include <cstdint>
#include <iterator>

namespace Libs::Graphics {

// What a service command (GuestGpu::SendCommand) does on the GPU thread.
enum class ServiceKind : uint8_t {
	DeferredLabel,    // an end-of-pipe label write after its tick completed, then its interrupt
	GdsEopRead,       // GDS bytes an end-of-pipe event copies to guest memory
	OrderedInterrupt, // an interrupt-only end-of-pipe event, after the labels before it
	EagerReadNote,    // a served guest read keeps its page read-hot
	FaultReadback,    // a guest thread's fault waits for GPU-owned bytes
	Unmap,            // a guest unmap waits for the renderer to forget the range
	Harness,          // capture, replay and tests
	Count,
};

inline constexpr const char* ServiceKindNames[] = {"label", "gds-eop", "interrupt", "eager-note",
                                                   "fault", "unmap",   "harness"};
static_assert(std::size(ServiceKindNames) == static_cast<size_t>(ServiceKind::Count));

// A guest or host thread waits for the command: it runs at the resolver's next op. The others
// wait for the end of the open guest unit (CommandProcessor::ResolveSubmission).
[[nodiscard]] constexpr bool IsSyncService(ServiceKind kind) noexcept {
	return kind == ServiceKind::FaultReadback || kind == ServiceKind::Unmap ||
	       kind == ServiceKind::Harness;
}

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_SERVICEKIND_H_
