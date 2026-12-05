#include "graphics/guest_gpu/capture/frameMeter.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Libs::Graphics::CpCapture {

namespace {

std::atomic<FrameMeter*> g_meter {nullptr};

// instructions:u of the calling thread.
int OpenInstructionCounter() {
#if defined(__linux__)
	perf_event_attr attr {};
	attr.size           = sizeof(attr);
	attr.type           = PERF_TYPE_HARDWARE;
	attr.config         = PERF_COUNT_HW_INSTRUCTIONS;
	attr.exclude_kernel = 1;
	attr.exclude_hv     = 1;
	const auto fd = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
	return fd >= 0 ? fd : -1;
#else
	return -1;
#endif
}

uint64_t ReadCounter(int fd) {
	uint64_t value = 0;
#if defined(__linux__)
	if (fd >= 0 && read(fd, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) {
		value = 0;
	}
#endif
	return value;
}

} // namespace

FrameMeter::FrameMeter(size_t keep): m_keep(keep) {
	m_frames.reserve(keep);
	g_meter.store(this, std::memory_order_release);
	CpGaps::SetFrameObserver(&FrameMeter::Observe);
}

FrameMeter::~FrameMeter() {
	CpGaps::SetFrameObserver(nullptr);
	g_meter.store(nullptr, std::memory_order_release);
#if defined(__linux__)
	if (m_counter >= 0) {
		close(m_counter);
	}
#endif
}

void FrameMeter::Observe(const CpGaps::FrameSample& sample) {
	if (auto* meter = g_meter.load(std::memory_order_acquire); meter != nullptr) {
		meter->Add(sample);
	}
}

void FrameMeter::Add(const CpGaps::FrameSample& sample) {
	// The GPU thread only: the counter belongs to it.
	if (m_counter == -2) {
		m_counter = OpenInstructionCounter();
		m_last    = ReadCounter(m_counter);
		return;
	}
	const auto now = ReadCounter(m_counter);
	FrameRecord record;
	record.gaps         = sample;
	record.instructions = m_counter >= 0 ? now - m_last : 0;
	m_last              = now;
	std::scoped_lock lock(m_mutex);
	record.phase = m_phase;
	if (m_keep != 0 && m_frames.size() == m_keep) {
		m_frames.erase(m_frames.begin());
	}
	m_frames.push_back(record);
}

void FrameMeter::SetPhase(uint32_t phase) noexcept {
	std::scoped_lock lock(m_mutex);
	m_phase = phase;
}

std::vector<FrameRecord> FrameMeter::Frames() const {
	std::scoped_lock lock(m_mutex);
	return m_frames;
}

bool FrameMeter::CountsInstructions() const noexcept {
	return m_counter >= 0;
}

bool FrameMeter::WriteCsv(const std::string& path, const std::vector<FrameRecord>& frames,
                          const char* const* phase_names, size_t phase_count) {
	auto* out = std::fopen(path.c_str(), "w");
	if (out == nullptr) {
		return false;
	}
	std::fprintf(out, "frame,phase,wall_ns,commit_ns,commits,headwait_ns,headwaits,headself_ns,idle_ns,"
	                  "starved_ns,instructions\n");
	for (size_t i = 0; i < frames.size(); i++) {
		const auto& f = frames[i];
		std::fprintf(out,
		             "%zu,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
		             ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
		             i, f.phase < phase_count ? phase_names[f.phase] : "?", f.gaps.wall_ns,
		             f.gaps.commit_ns, f.gaps.commits, f.gaps.headwait_ns, f.gaps.headwaits,
		             f.gaps.headself_ns, f.gaps.idle_ns, f.gaps.starved_ns, f.instructions);
	}
	return std::fclose(out) == 0;
}

} // namespace Libs::Graphics::CpCapture
