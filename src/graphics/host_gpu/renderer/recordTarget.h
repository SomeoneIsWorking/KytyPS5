#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RECORDTARGET_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RECORDTARGET_H_

namespace Libs::Graphics {

class CommandBuffer;

// The recording a resolver operation records into (docs/PARALLEL-RESOLVER.md section 4). The
// committer passes the scheduler's open recording; a runner will pass its unit's private one.
// Paths a runner may take receive it explicitly. Paths only the committer takes (structure
// changes, readbacks, BDA table writes, CP effects) record into CommandScheduler::Current().
class RecordTarget {
public:
	explicit RecordTarget(CommandBuffer& command) noexcept: m_command(&command) {}

	[[nodiscard]] CommandBuffer& Command() const noexcept { return *m_command; }

private:
	CommandBuffer* m_command;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RECORDTARGET_H_
