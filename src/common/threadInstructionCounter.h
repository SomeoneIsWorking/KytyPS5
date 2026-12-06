#ifndef EMULATOR_SRC_COMMON_THREADINSTRUCTIONCOUNTER_H_
#define EMULATOR_SRC_COMMON_THREADINSTRUCTIONCOUNTER_H_

#include <cstdint>

namespace Common {

// User-space instructions retired by the constructing thread (Linux perf_event, instructions:u);
// Valid() is false where no counter opens, and Read() is then 0. Read it on that thread only.
class ThreadInstructionCounter {
public:
	ThreadInstructionCounter();
	~ThreadInstructionCounter();
	ThreadInstructionCounter(const ThreadInstructionCounter&)            = delete;
	ThreadInstructionCounter& operator=(const ThreadInstructionCounter&) = delete;

	[[nodiscard]] bool     Valid() const { return m_fd >= 0; }
	[[nodiscard]] uint64_t Read() const;

private:
	int m_fd = -1;
};

} // namespace Common

#endif // EMULATOR_SRC_COMMON_THREADINSTRUCTIONCOUNTER_H_
