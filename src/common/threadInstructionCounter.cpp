#include "common/threadInstructionCounter.h"

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Common {

ThreadInstructionCounter::ThreadInstructionCounter() {
#if defined(__linux__)
	perf_event_attr attr {};
	attr.size           = sizeof(attr);
	attr.type           = PERF_TYPE_HARDWARE;
	attr.config         = PERF_COUNT_HW_INSTRUCTIONS;
	attr.exclude_kernel = 1;
	attr.exclude_hv     = 1;
	m_fd = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
#endif
}

ThreadInstructionCounter::~ThreadInstructionCounter() {
#if defined(__linux__)
	if (m_fd >= 0) {
		close(m_fd);
	}
#endif
}

uint64_t ThreadInstructionCounter::Read() const {
	uint64_t value = 0;
#if defined(__linux__)
	if (m_fd < 0 || read(m_fd, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) {
		return 0;
	}
#endif
	return value;
}

} // namespace Common
