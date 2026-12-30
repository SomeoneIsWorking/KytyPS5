#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPREPLAY_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPREPLAY_H_

// Replays a command-processor capture (cpCapture.h) through the shipping driver entry points
// (sceAgcDriverSubmitDcb/Acb, sceAgcSuspendPoint) of a running renderer: kyty_cp_replay starts
// kyty_gpu.so as the game does, then calls KytyGpuCpReplay (hybrid/kytyGpuCpReplay.cpp).
//
// The guest mappings, direct-memory allocations, memory bytes, shader registrations, video-out
// setup and compute-queue registers are restored first; then each event in order: a delta's bytes
// are written through the guest view (the renderer's write tracking sees them as it sees the
// game's), a submission is submitted, a frame boundary is a suspend point. Feed `free` submits as
// fast as the driver admits (the bounded suspend point keeps two frames in flight); feed `capture`
// also holds each delta until the command processor has completed as many submissions as it had
// when the game wrote it.

#include <cstdint>
#include <functional>
#include <string>

namespace Libs::Graphics::CpCapture {

enum class Feed { Free, Capture };

struct ReplayOptions {
	std::string directory;  // the capture
	std::string output;     // frames.csv goes here
	Feed        feed = Feed::Free;
	std::function<void(uint32_t frame)> on_frame; // before each frame boundary, on the feeding thread
};

struct ReplayResult {
	bool        ok = false;
	std::string error;
	uint32_t    frames            = 0; // suspend points fed
	uint64_t    submissions       = 0;
	uint64_t    digest            = 0; // GuestGpu::OpDigest after the feed
	uint64_t    digest_ops        = 0;
	uint64_t    deltas            = 0;
	uint64_t    touches           = 0; // rewritten-unchanged pages written again
	uint64_t    wait_releases     = 0;
	uint64_t    kept_cp_bytes     = 0; // delta bytes left to the command processor's later writes // capture feed: deltas written early for a suspended wait
	uint64_t    delta_bytes       = 0;
	uint64_t    restored_bytes    = 0;
	uint32_t    skipped_ranges    = 0; // ranges that already existed or are not direct/flexible
	double      restore_ms        = 0;
	double      feed_ms           = 0;
	bool        instructions      = false; // frames.csv counts instructions
};

[[nodiscard]] ReplayResult Replay(const ReplayOptions& options);

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPREPLAY_H_
