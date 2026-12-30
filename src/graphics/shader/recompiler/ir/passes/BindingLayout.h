#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_BINDINGLAYOUT_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_BINDINGLAYOUT_H_

#include "graphics/shader/recompiler/ir/ShaderIR.h"

namespace Libs::Graphics::ShaderRecompiler::IR {

void AllocateBindings(Program& program, uint32_t push_data_start_dword = 0,
                      bool lds_storage = false);

struct SharedMemoryResources {
	bool lds = false;
	bool gds = false;
};

// Whether the shader accesses LDS (DS operations) and GDS. The Buffers group binds every tracked
// buffer but the UniformBuffers ones (memory_offset_count == info.buffers.size() still).
SharedMemoryResources CollectSharedMemory(const Program& program);

// KYTY_UNIFORM_BUFFERS (CodegenOptions::uniform_buffers, EmK530/KytyPS5 407de5105): the buffers
// bound as uniform buffers (DescriptorBindingKind::UniformBuffers) rather than storage buffers.
// A buffer qualifies when every access to it is a ReadConstBuffer at an immediate offset inside
// UniformBufferBytes minus the base slack, and it is never written, formatted, aliased by an
// image or part of an indirect table. Needs a device that returns zero for out-of-range uniform
// dwords (HostBufferRobustness::uniform_dword_loads_return_zero). Ascending resource order.
[[nodiscard]] std::vector<uint32_t> UniformBufferResources(const Program& program);

const DescriptorBinding* FindBinding(const BindingLayout& layout, DescriptorBindingKind kind);

// Draws joined into one multi-draw (KYTY_JOIN_DRAWS): the joined variant of a vertex or pixel shader reads what
// differs between them from a table of 32-bit words, one line a draw, bound in place of the flattened
// SRT. Every buffer of a line is a byte offset into the cache buffer its descriptor covers whole.
struct JoinedDrawLine {
	// Added to the draw's first vertex, for vertices behind those of the bound vertex buffers.
	static constexpr uint32_t FirstVertexDword = 0;
	static constexpr uint32_t UserDataDword    = 1;
	static constexpr uint32_t BufferDwords     = 2; // first byte, end of the range
	// The vertex shader's output that tells the pixel shader the number of its draw.
	static constexpr uint32_t NumberLocation   = 31;

	uint32_t user_data = 0;
	uint32_t buffers   = 0;
	uint32_t flattened = 0;

	[[nodiscard]] constexpr uint32_t BufferDword(uint32_t buffer) const {
		return UserDataDword + user_data + buffer * BufferDwords;
	}
	[[nodiscard]] constexpr uint32_t FlattenedDword() const { return BufferDword(buffers); }
	[[nodiscard]] constexpr uint32_t Dwords() const { return FlattenedDword() + flattened; }
};

[[nodiscard]] JoinedDrawLine JoinedDrawLineOf(const BindingLayout& layout, uint32_t flattened);

// Whether the program can have a joined variant: a vertex or pixel shader with a flattened SRT that
// only reads buffers its descriptors name.
[[nodiscard]] bool CanJoinDraws(const Program& program);

// Pixel shaders that sample images record, per GET_LOD_STATS counter, the finest mip level
// sampled and a sample count (KYTY_LOD_STATS_MODE=gpu, the default).
[[nodiscard]] bool UsesMipStats(const Program& program);

// Programs whose BVH node tests are counted (BvhIntersectRay with KYTY_RT_NODE_BUDGET or
// KYTY_RT_NODE_STATS). The count reports through GDS, so such a program binds GDS.
[[nodiscard]] bool UsesBvhNodeCount(const Program& program);

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_BINDINGLAYOUT_H_ */
