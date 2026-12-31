#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_BLOCKENCODER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_BLOCKENCODER_H_

// Draws built into one stretch of commands. A Block holds resolved draws, each dynamic state and
// each set of textures once; Encode records them in order and leaves out what the draw before left
// in effect. The stretch relies on nothing recorded before it.

#include "graphics/host_gpu/renderer/drawBlock/drawValues.h"

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::DrawBlock {

// A draw as it was resolved. The writes point into the caller's memory, which Add copies.
struct ResolvedDraw {
	vk::Pipeline                                    pipeline = nullptr;
	vk::PipelineLayout                              layout   = nullptr;
	vk::ShaderStageFlags                            push_stages {};
	StateValues                                     state;
	std::span<const VertexBufferValue>              vertex_buffers;
	IndexBufferValue                                index_buffer;
	std::span<const vk::WriteDescriptorSet>         writes; // every descriptor of the pipeline
	std::span<const uint8_t>                        push;
	bool                                            indexed = false;
	std::span<const vk::DrawIndexedIndirectCommand> draws;
};

// What Encode recorded, against what the draws would take one by one.
struct EncodeCounts {
	uint64_t draws           = 0;
	uint64_t pipelines       = 0;
	uint64_t state_parts     = 0;
	uint64_t texture_sets    = 0;
	uint64_t buffer_writes   = 0; // descriptors
	uint64_t vertex_bindings = 0;
	uint64_t index_bindings  = 0;
	uint64_t push_constants  = 0;
};

class Block {
public:
	void Add(const ResolvedDraw& draw);
	void Clear();

	[[nodiscard]] size_t Draws() const noexcept { return m_draws.size(); }
	[[nodiscard]] size_t States() const noexcept { return m_states.size(); }
	[[nodiscard]] size_t TextureSets() const noexcept { return m_texture_sets.size(); }

	EncodeCounts Encode(CommandStream::Encoder& encoder) const;

private:
	struct Range {
		uint32_t first = 0;
		uint32_t count = 0;
	};
	struct TextureSet { // image and sampler descriptors
		Range writes;
		Range infos;
	};
	struct Draw {
		vk::Pipeline         pipeline = nullptr;
		vk::PipelineLayout   layout   = nullptr;
		vk::ShaderStageFlags push_stages {};
		uint32_t             state       = 0;
		uint32_t             texture_set = 0;
		Range                vertex_buffers;
		IndexBufferValue     index_buffer;
		Range                writes; // buffer descriptors
		Range                infos;
		Range                push;
		bool                 indexed = false;
		Range                draws;
	};

	[[nodiscard]] uint32_t StateIndex(const StateValues& state);
	[[nodiscard]] uint32_t TextureSetIndex(std::span<const vk::WriteDescriptorSet> writes);
	void EncodeDescriptors(CommandStream::Encoder& encoder, const Draw& draw, const Draw* before,
	                       EncodeCounts& counts) const;

	std::vector<Draw>                           m_draws;
	std::vector<StateValues>                    m_states;
	std::vector<TextureSet>                     m_texture_sets;
	std::unordered_multimap<uint64_t, uint32_t> m_state_index;
	std::unordered_multimap<uint64_t, uint32_t> m_texture_index;

	std::vector<CommandStream::DescriptorWriteRecord> m_writes;
	std::vector<CommandStream::DescriptorInfo>        m_infos;
	std::vector<VertexBufferValue>                    m_vertex_buffers;
	std::vector<uint8_t>                              m_push;
	std::vector<vk::DrawIndexedIndirectCommand>       m_commands;
};

} // namespace Libs::Graphics::DrawBlock

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_BLOCKENCODER_H_
