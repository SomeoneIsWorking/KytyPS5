#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_FAULTCOST_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_FAULTCOST_H_

#include <cstdint>

// What guest-memory write tracking costs on this PC.
//
// The GPU caches write-protect the guest pages they mirror and catch the guest's first write to
// each: a host exception (Windows: a vectored exception handler; Linux: SIGSEGV, or SIGBUS with
// userfaultfd write-protection) and a protection change (VirtualProtect, mprotect or
// UFFDIO_WRITEPROTECT) per fault, and another protection change when the page is uploaded and
// protected again. At the Astro Bot Sky Garden that is ~1,300-1,700 faults and ~800-900 protection
// calls per frame. Their cost differs by more than 10x between PCs: ~5 us per fault here (Windows,
// RTX 3090 + 7950X3D), ~80 us on a Linux PC (mprotect takes the mmap lock for writing, which every
// page fault of the process then waits for).
//
// Startup benchmark (always on, a few ms; Windows and Linux): a write-fault round trip on a
// write-protected page of a shared-memory view (the kind of mapping guest memory is), and the
// protection calls (read-only and read-write, 1 and 64 pages). Logged as "Kyty fault cost: ...",
// with the platform facts that decide these costs ("Kyty platform: ...": Windows code integrity /
// hypervisor / hooked ntdll entry points / injected modules; Linux kernel, vm.max_map_count,
// mappings, userfaultfd features).
//
// Live numbers (always on): every guest fault the tracker resolves and every protection call is
// timed (two clock reads). KYTY_FAULT_COST_LOG=<seconds> (default 60, 0 = off) logs one line with
// the counts and average costs of the last period. Model() combines the startup benchmark (the part
// of a fault outside the handler) with the live in-handler averages.
//
// Slow-PC simulation (diagnostic, default off, live switches): busy-waits added to this PC's costs.
//   KYTY_SIM_FAULT_US=<us>          every guest fault the tracker resolves, before any lock
//   KYTY_SIM_PROTECT_US=<us>        every protection call that tightens (read-only, no-access)
//   KYTY_SIM_PROTECT_PAGE_NS=<ns>   ... plus this per page
//   KYTY_SIM_UNPROTECT_US=<us>      every protection call that makes pages writable
//   KYTY_SIM_UNPROTECT_PAGE_NS=<ns> ... plus this per page
// The protection waits hold one process-wide lock with the real call, as the OS serializes the
// protection changes of an address space (mmap_lock for writing on Linux).
//   KYTY_SIM_SERIAL=0               the fault wait runs in parallel on each thread instead of
//                                   holding that lock too (default 1: Linux, where the fault waits
//                                   for the mmap lock that every mprotect holds for writing)
//
// Fault map (diagnostic, KYTY_FAULT_MAP=1): which guest ranges fault, from which threads (the
// command processor, guest threads, other host threads) and code (guest code or the emulator), how
// often the same page faults again (same frame, next frame, every N frames), the protection calls
// per thread and direction, and how the in-handler time splits between the buffer cache, the
// texture cache and the deferred protection update. One block of "FaultMap" lines every
// KYTY_FAULT_MAP_SECONDS (default 10) on the command processor's flip.
namespace Libs::Graphics::FaultCost {

struct Benchmark {
	bool   valid             = false;
	double fault_us          = 0; // write to a protected page, handler makes it writable, retry
	double fault_handler_us  = 0; // of which the protection call inside the handler
	double protect_call_us   = 0; // read-only, one page
	double protect_page_us   = 0; // read-only, each further page
	double unprotect_call_us = 0; // read-write, one page
	double unprotect_page_us = 0; // read-write, each further page
	double clock_ns          = 0; // one steady_clock read
};

// Runs the startup benchmark once and logs it with the platform facts (later calls do nothing).
// Call it on one thread before the guest runs.
void RunStartupBenchmark();
[[nodiscard]] const Benchmark& StartupBenchmark();

// The cost model the adaptive tracking decisions use (microseconds).
struct CostModel {
	double fault_us        = 5.0; // one write fault, everything included
	double protect_call_us = 2.0; // one protection call
	double protect_page_us = 0.05;
	double tighten_fixed_us = -1.0; // live: a tightening call beyond its pages (-1: not yet)
};
[[nodiscard]] CostModel Model();

// How slow write tracking is on this PC, for decisions that must not feed back on themselves
// (KYTY_FAULT_AHEAD_ADAPT, not on Linux): 0 normal, 1 slow, 2 very slow. The fault handler's own time grows with
// the fault-ahead window (this PC: ~5 us per fault at 32 KiB, ~12 us at 256 KiB, ~72 us at 1 MiB),
// so it cannot choose the window. The tightening protection calls (read-only or no-access, made
// when uploads re-protect pages) keep their size whatever the window: their fixed part (time per
// call minus the startup benchmark's per-page cost) is ~4-8 us here at every window, ~18 us on the
// Linux PC whose mmap lock convoys and ~35 us in the slow-PC simulation.
//   level 1: above 10 us, level 2: above 16 us, each for 5 consecutive ~2 s periods (32+ calls);
//   seeded by the startup benchmark (uncontended tightening call above 2 / 5 us, or a fault round
//   trip above 10 / 20 us: memory integrity, a hooked VirtualProtect, a slow kernel).
// The level only ever rises; "Kyty fault cost: write tracking is slow ..." logs each step.
[[nodiscard]] int SlowLevel() noexcept;

// The level logic on its own (SlowLevel uses one, on the command processor thread; tests).
class SlowLevelTracker {
public:
	static constexpr int PeriodsNeeded = 5;
	// Startup benchmark: uncontended tightening call and fault round trip (us).
	void Seed(double tighten_call_us, double fault_round_trip_us) noexcept;
	// One period's fixed tightening cost (us); returns the level.
	int  Update(double tighten_fixed_us) noexcept;
	[[nodiscard]] int Level() const noexcept { return m_level; }

private:
	int m_level     = 0;
	int m_streak[3] = {0, 0, 0};
};

// Time source of the live numbers and the fault map (steady_clock).
[[nodiscard]] uint64_t NowNs() noexcept;

// Live numbers (any thread).
void NoteFault(uint64_t handler_ns) noexcept;
void NoteProtect(bool unprotect, uint64_t pages, uint64_t ns) noexcept;

// BDA synchronization passes (BufferCache::SynchronizeBdaBuffersNow) and their upload bytes:
// 0 nothing to do, 1 hot runs only, 2 dirty-log pass, 3 full scan.
struct BdaPassWork {
	uint64_t bytes   = 0;
	uint64_t copies  = 0;
	uint64_t ranges  = 0; // logged ranges asked for CPU-dirty pages, one tracker region at a time
	uint64_t buffers = 0; // buffers visited
};
void NoteBdaPass(int kind, const BdaPassWork& work) noexcept;

// One more line for the periodic live log (other modules' counters; the loader's VRSQRTPS traps).
using PeriodicReporter = void (*)(double seconds, uint64_t frames);
void SetPeriodicReporter(PeriodicReporter reporter) noexcept;

// Once per guest flip on the command processor (live log period, fault map frames and output).
void AdvanceFrame() noexcept;
[[nodiscard]] uint32_t Frame() noexcept;

// Slow-PC simulation.
[[nodiscard]] bool SimEnabled() noexcept;
void               SimulateFault() noexcept;
// Busy-waits the simulated cost of a protection call, holding the simulation's address-space lock
// (released by SimProtectEnd).
void SimProtectBegin(bool unprotect, uint64_t pages) noexcept;
void SimProtectEnd() noexcept;

// Fault map.
[[nodiscard]] bool MapEnabled() noexcept;
// Who the calling thread is: 0 the command processor, 1 a guest thread, 2 another host thread;
// `name` gets a short name (guest threads). Set by the renderer (this file has no emulator deps).
using ThreadDescriber = int (*)(char* name, uint64_t size);
void SetThreadDescriber(ThreadDescriber describer) noexcept;
// The calling thread's class and short name, as the fault map reports them (any thread).
int DescribeThread(char* name, uint64_t size) noexcept;
// The instruction SetFaultInstruction last recorded on this thread.
[[nodiscard]] uint64_t FaultInstruction() noexcept;
// Load address of the emulator executable (0 before the startup benchmark; Windows only).
[[nodiscard]] uint64_t ExeBase() noexcept;
// The faulting instruction of the fault the calling thread is resolving (host exception handler).
void SetFaultInstruction(uint64_t rip) noexcept;
// The calling thread resolves a host exception in the exception handler: the faulting instruction
// runs again when the handler returns, so a write that leaves its page protected faults once more
// (KYTY_READBACK_SIDE_WRITES relies on that second fault). Opened by LibKernel::Memory::HandleGpuFault,
// which exception handlers call; direct HandleFault calls are not retried.
class RetriedFaultScope {
public:
	RetriedFaultScope() noexcept;
	~RetriedFaultScope();
	RetriedFaultScope(const RetriedFaultScope&)            = delete;
	RetriedFaultScope& operator=(const RetriedFaultScope&) = delete;

private:
	bool m_previous = false;
};
[[nodiscard]] bool InRetriedFault() noexcept;
enum class Part : uint8_t { Buffer = 0, Texture = 1, Reconcile = 2, Count = 3 };
struct FaultRecord {
	uint64_t address     = 0;
	uint64_t handler_ns  = 0;
	uint64_t part_ns[static_cast<int>(Part::Count)] {};
	bool     write       = true;
	bool     found_dirty = false; // the buffer tracker found the page CPU-dirty already
};
void MapFault(const FaultRecord& record) noexcept;
// What a fault on a page the GPU wrote waited for (BufferCache::ReadMemory on guest threads), as
// "FaultMap   write waits" and "read waits" lines, and the code whose faults waited longest.
enum class WaitPath : uint8_t {
	PendingEager = 0, // the end of a recording an eager copy was added to
	PendingSide,      // a side copy another fault issued
	SideCopy,         // its own side copy
	SubmitAndCopy,    // the same after submitting the current recording, which wrote the bytes
	Drain,            // everything recorded, on the command processor
	Count
};
struct WaitRecord {
	WaitPath path = WaitPath::Drain;
	// The GPU wrote the faulting byte itself (or a writable binding covers it), not only its page.
	bool own_byte = false;
	// The bytes' last writer had completed when the wait began: only younger work was waited for.
	bool     writer_done = false;
	uint64_t service_ns  = 0; // until the command processor took the request
	uint64_t chip_ns     = 0; // from there until the bytes were in guest memory
};
// The wait of the fault this thread resolves; its MapFault takes it.
void NoteWait(const WaitRecord& wait) noexcept;
// The command processor added copies of pages to a recording ahead of need
// (BufferCache::IssueEagerReadbacks): how many, how many of them for shared areas, the pages still
// left for a later recording, and its time for it. "FaultMap   copies ahead" line.
void NoteCopiesAhead(uint64_t copies, uint64_t area_copies, uint64_t left, uint64_t ns) noexcept;
void MapProtect(bool unprotect, bool no_access, uint64_t pages, uint64_t ns) noexcept;
// Inside the tracker's write-fault resolution on this thread (protection calls count as "in fault").
void MapInFault(bool inside) noexcept;
// Fault split (with the fault map): where a write fault's handler time goes on its own thread,
// as "FaultMap   <thread> fault split" lines: waits for a memory-tracker region lock, for the page
// manager's host-call lock (held across another thread's protection call) and count lock, the
// protection calls this thread makes, GPU-data flushes (readbacks of GPU-dirty pages), the rest
// (bookkeeping); and how many other faults were in flight when it began.
enum class Split : uint8_t { TrackerLock = 0, HostLock, CountLock, HostCall, Flush, Count };
// The calling thread resolves a write fault and the fault map is on.
[[nodiscard]] bool SplitActive() noexcept;
void               SplitAdd(Split part, uint64_t ns) noexcept;
// A contended wait for a page-manager host-call lock outside a write fault (fault map on): the
// command processor's re-protections waiting behind guest threads' calls and the reverse.
void NoteHostLockWait(uint64_t ns) noexcept;

} // namespace Libs::Graphics::FaultCost

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_FAULTCOST_H_
