#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_FRAMEMETER_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_FRAMEMETER_H_

// The command processor's cost per guest frame, the same in the game (cpCapture.h) and in the
// replay (cpReplay.h): the GPU thread's CpGaps ledger for the frame (KYTY_CP_GAP_STATS=1) and the
// user-space instructions the GPU thread retired in it (perf_event, instructions:u).

#include "common/threadInstructionCounter.h"
#include "graphics/host_gpu/renderer/drawPrep/cpGaps.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Libs::Graphics::CpCapture {

struct FrameRecord {
	uint32_t             phase = 0; // the caller's label at the frame's end
	CpGaps::FrameSample  gaps;
	uint64_t             instructions = 0; // 0 when perf_event is unavailable
};

class FrameMeter {
public:
	// Installs the CpGaps observer (one meter per process); `keep` frames are kept, oldest dropped.
	explicit FrameMeter(size_t keep);
	~FrameMeter();
	FrameMeter(const FrameMeter&)            = delete;
	FrameMeter& operator=(const FrameMeter&) = delete;

	void                                   SetPhase(uint32_t phase) noexcept;
	[[nodiscard]] std::vector<FrameRecord> Frames() const;
	[[nodiscard]] bool                     CountsInstructions() const noexcept;
	// frame,phase,wall_ns,commit_ns,commits,headwait_ns,headwaits,headself_ns,idle_ns,starved_ns,instructions
	[[nodiscard]] static bool WriteCsv(const std::string& path, const std::vector<FrameRecord>& frames,
	                                   const char* const* phase_names, size_t phase_count);

private:
	static void Observe(const CpGaps::FrameSample& sample);
	void        Add(const CpGaps::FrameSample& sample);

	mutable std::mutex       m_mutex;
	std::vector<FrameRecord> m_frames;
	size_t                   m_keep    = 0;
	uint32_t                 m_phase   = 0;
	// Opened by the GPU thread's first frame, which the counter belongs to.
	std::unique_ptr<Common::ThreadInstructionCounter> m_counter;
	std::atomic<bool>                                 m_counts {false};
	uint64_t                                          m_last = 0;
};

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_FRAMEMETER_H_
