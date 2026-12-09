#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_PARALLELRESOLVER_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_PARALLELRESOLVER_H_

#include "graphics/guest_gpu/command_processor/cpOps.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {
class RenderContext;
namespace DrawPrep {
class Engine;
} // namespace DrawPrep
} // namespace Libs::Graphics

// KYTY_PARALLEL_RESOLVER=verify (docs/PARALLEL-RESOLVER.md 9, stage 1): one runner thread follows
// the op stream and speculates every speculable unit (one that starts at a submission start or
// after a self-label wait) from the draws' prepared window slots, journaling what it read. The
// committer resolves every op serially as before, validates each draw's journal against the live
// state, watches the draw's serial resolution for paths a runner could not take, and counts what
// stage 2 would have adopted. Nothing the runner does reaches the GPU or shared state.
namespace Libs::Graphics::CpSeq {

class Sequencer;

namespace ParallelResolver {

// KYTY_PARALLEL_RESOLVER (read once): "verify" enables stage 1; anything else, or unset, is off.
[[nodiscard]] bool VerifyEnabled();

class Verifier {
public:
	Verifier(const OpStream& ops, const Sequencer& sequencer, DrawPrep::Engine& draw_prep,
	         RenderContext& renderer);
	~Verifier();
	Verifier(const Verifier&)            = delete;
	Verifier& operator=(const Verifier&) = delete;

	// Committer (CommandProcessor::ResolveSubmission). The guest unit ends at op `op` (a stream
	// begin or end, a lockstep op, a flip or a handoff); the next one is speculable or not.
	void Boundary(uint64_t op, bool speculable);
	// Around the execution of every op.
	void BeforeOp(const OpView& view);
	void AfterOp(const OpView& view);
	// "ParallelResolver total:" with the totals so far.
	void Report();

private:
	friend void Report();

	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

// The live verifier's totals line, while the committer is idle (the CP replay at its end).
void Report();

} // namespace ParallelResolver
} // namespace Libs::Graphics::CpSeq

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_PARALLELRESOLVER_H_
