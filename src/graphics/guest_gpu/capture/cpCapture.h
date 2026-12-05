#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTURE_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTURE_H_

// Command-processor frame capture (astrobot-linux plan 0011): N guest frames of what enters the
// command processor, for an offline replay through the shipping renderer (cpReplay.h).
//
// KYTY_CP_CAPTURE=<dir> arms it at launch (and journals the video-out setup calls from then on);
// KYTY_CP_CAPTURE_FRAMES=<n> (default 12) is the window. A tool starts it by creating <dir>/start:
// at the next sceAgcSuspendPoint the command processor and the GPU are drained, every guest view is
// write-watched (writtenPages.h), and the state is written; from then on every submission is
// preceded by the guest bytes written since the previous one. <dir>/done holds the summary line
// (or the error) once the window has ended. Files: cpCaptureFile.h.
//
// Linux only (userfaultfd, PAGEMAP_SCAN); refused with KYTY_UFFD_WP=1, which owns the same views.

#include "graphics/guest_gpu/capture/cpCaptureFile.h"

#include <cstdint>
#include <span>

namespace Libs::Graphics {
class GuestGpu;
} // namespace Libs::Graphics

namespace Libs::Graphics::CpCapture {

// KYTY_CP_CAPTURE is set (startup).
[[nodiscard]] bool Configured() noexcept;

// sceVideoOut setup calls that succeeded (journaled while Configured).
void NoteVideoOutCall(VideoOutCall call, int32_t result, std::span<const int64_t> args,
                      const void* first, uint32_t first_size, const void* second, uint32_t second_size);

// One AGC submission (libs/agc.cpp), around its GuestGpu call: while the capture runs, the guest
// bytes written since the previous submission and the submission are recorded, and other
// submitters wait until it is queued. queue: 0 graphics, else the AGC compute queue.
class SubmitScope {
public:
	SubmitScope(GuestGpu& gpu, uint32_t queue, std::span<const uint32_t> commands);
	~SubmitScope();
	SubmitScope(const SubmitScope&)            = delete;
	SubmitScope& operator=(const SubmitScope&) = delete;

private:
	bool m_locked = false;
};

// sceAgcSuspendPoint, before GuestGpu::Done: starts the capture (<dir>/start), or records the
// frame boundary and ends the capture after its last frame.
void BeforeDone(GuestGpu& gpu);
// A CPU-side flip (sceVideoOutSubmitFlip) reaches the command processor: not captured, so a
// capture that sees one fails.
void BeforeFlipPreparation();

// The emulator wrote guest bytes through the guest view (after the write). Any thread.
void NoteEmulatorWrite(uint64_t address, uint64_t size) noexcept;

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_CPCAPTURE_H_
