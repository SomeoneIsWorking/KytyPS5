#include "graphics/host_gpu/renderer/drawBlock/blockEncoder.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <xxhash.h>

namespace Libs::Graphics::DrawBlock {

namespace {

using CommandStream::DescriptorInfo;
using CommandStream::DescriptorWriteRecord;

template <typename T>
bool SameBytes(std::span<const T> a, std::span<const T> b) {
	return a.size() == b.size() &&
	       (a.empty() || std::memcmp(a.data(), b.data(), a.size_bytes()) == 0);
}

template <typename T, typename Range>
std::span<const T> Part(const std::vector<T>& all, const Range& range) {
	return std::span {all}.subspan(range.first, range.count);
}

template <typename T>
auto Append(std::vector<T>& all, std::span<const T> added) {
	const auto first = static_cast<uint32_t>(all.size());
	all.insert(all.end(), added.begin(), added.end());
	return std::pair {first, static_cast<uint32_t>(added.size())};
}

// A write over infos of the block (blockEncoder.h); `skip` and `count` cut it.
vk::WriteDescriptorSet MakeWrite(const DescriptorWriteRecord& record, const DescriptorInfo* infos,
                                 uint32_t skip, uint32_t count) {
	vk::WriteDescriptorSet write {};
	write.dstBinding      = record.binding;
	write.dstArrayElement = record.element + skip;
	write.descriptorCount = count;
	write.descriptorType  = record.type;
	if (record.is_image != 0) {
		write.pImageInfo = reinterpret_cast<const vk::DescriptorImageInfo*>(infos + skip);
	} else {
		write.pBufferInfo = reinterpret_cast<const vk::DescriptorBufferInfo*>(infos + skip);
	}
	return write;
}

} // namespace

void Block::Clear() {
	m_draws.clear();
	m_states.clear();
	m_texture_sets.clear();
	m_state_index.clear();
	m_texture_index.clear();
	m_writes.clear();
	m_infos.clear();
	m_vertex_buffers.clear();
	m_push.clear();
	m_commands.clear();
}

uint32_t Block::StateIndex(const StateValues& state) {
	const auto bytes = state.AllBytes();
	const auto hash  = XXH3_64bits(bytes.data(), bytes.size());
	const auto range = m_state_index.equal_range(hash);
	for (auto i = range.first; i != range.second; ++i) {
		if (SameBytes(m_states[i->second].AllBytes(), bytes)) {
			return i->second;
		}
	}
	const auto index = static_cast<uint32_t>(m_states.size());
	m_states.push_back(state);
	m_state_index.emplace(hash, index);
	return index;
}

uint32_t Block::TextureSetIndex(std::span<const vk::WriteDescriptorSet> writes) {
	// Put at the end of the block's arrays, and taken back when the set is there already.
	TextureSet set {{static_cast<uint32_t>(m_writes.size()), 0},
	                {static_cast<uint32_t>(m_infos.size()), 0}};
	for (const auto& write: writes) {
		if (write.pImageInfo == nullptr) {
			continue;
		}
		m_writes.push_back({write.dstBinding, write.dstArrayElement, write.descriptorCount,
		                    write.descriptorType, 1, 0});
		const auto* infos = reinterpret_cast<const DescriptorInfo*>(write.pImageInfo);
		m_infos.insert(m_infos.end(), infos, infos + write.descriptorCount);
		set.writes.count++;
		set.infos.count += write.descriptorCount;
	}
	const auto records = Part(m_writes, set.writes);
	const auto infos   = Part(m_infos, set.infos);
	const auto hash    = XXH3_64bits_withSeed(infos.data(), infos.size_bytes(),
	                                          XXH3_64bits(records.data(), records.size_bytes()));
	const auto range   = m_texture_index.equal_range(hash);
	for (auto i = range.first; i != range.second; ++i) {
		const auto& known = m_texture_sets[i->second];
		if (SameBytes(Part(m_writes, known.writes), records) &&
		    SameBytes(Part(m_infos, known.infos), infos)) {
			m_writes.resize(set.writes.first);
			m_infos.resize(set.infos.first);
			return i->second;
		}
	}
	const auto index = static_cast<uint32_t>(m_texture_sets.size());
	m_texture_sets.push_back(set);
	m_texture_index.emplace(hash, index);
	return index;
}

void Block::Add(const ResolvedDraw& draw) {
	Draw       added {.pipeline     = draw.pipeline,
	                  .layout       = draw.layout,
	                  .push_stages  = draw.push_stages,
	                  .state        = StateIndex(draw.state),
	                  .texture_set  = TextureSetIndex(draw.writes),
	                  .index_buffer = draw.index_buffer,
	                  .indexed      = draw.indexed};
	const auto range = [](std::pair<uint32_t, uint32_t> part) {
		return Range {part.first, part.second};
	};
	added.writes.first = static_cast<uint32_t>(m_writes.size());
	added.infos.first  = static_cast<uint32_t>(m_infos.size());
	for (const auto& write: draw.writes) {
		if (write.pImageInfo != nullptr) {
			continue;
		}
		EXIT_IF(write.pBufferInfo == nullptr);
		m_writes.push_back({write.dstBinding, write.dstArrayElement, write.descriptorCount,
		                    write.descriptorType, 0, 0});
		const auto* infos = reinterpret_cast<const DescriptorInfo*>(write.pBufferInfo);
		m_infos.insert(m_infos.end(), infos, infos + write.descriptorCount);
		added.writes.count++;
		added.infos.count += write.descriptorCount;
	}
	added.vertex_buffers = range(Append(m_vertex_buffers, draw.vertex_buffers));
	added.push           = range(Append(m_push, draw.push));
	added.draws          = range(Append(m_commands, draw.draws));
	m_draws.push_back(added);
}

void Block::EncodeDescriptors(CommandStream::Encoder& encoder, const Draw& draw, const Draw* before,
                              EncodeCounts& counts) const {
	// Descriptors of a draw with another layout do not stay in effect.
	const bool layout_kept = before != nullptr && before->layout == draw.layout;
	std::vector<vk::WriteDescriptorSet> writes;
	const auto                          records = Part(m_writes, draw.writes);
	const auto                          infos   = Part(m_infos, draw.infos);
	const bool comparable = layout_kept && SameBytes(Part(m_writes, before->writes), records);
	uint32_t   first      = 0;
	for (const auto& record: records) {
		uint32_t   skip = 0;
		uint32_t   end  = record.count;
		const auto now  = infos.subspan(first, record.count);
		if (comparable) {
			const auto old  = Part(m_infos, before->infos).subspan(first, record.count);
			const auto same = [&](uint32_t i) {
				return std::memcmp(&now[i], &old[i], sizeof(DescriptorInfo)) == 0;
			};
			while (skip < end && same(skip)) {
				skip++;
			}
			while (end > skip && same(end - 1)) {
				end--;
			}
		}
		if (skip != end) {
			writes.push_back(MakeWrite(record, now.data(), skip, end - skip));
			counts.buffer_writes += end - skip;
		}
		first += record.count;
	}
	if (!layout_kept || before->texture_set != draw.texture_set) {
		const auto& set  = m_texture_sets[draw.texture_set];
		uint32_t    info = set.infos.first;
		for (const auto& record: Part(m_writes, set.writes)) {
			writes.push_back(MakeWrite(record, m_infos.data() + info, 0, record.count));
			info += record.count;
		}
		counts.texture_sets += set.writes.count != 0 ? 1 : 0;
	}
	if (!writes.empty()) {
		encoder.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, draw.layout, 0,
		                             static_cast<uint32_t>(writes.size()), writes.data());
	}
}

EncodeCounts Block::Encode(CommandStream::Encoder& encoder) const {
	EncodeCounts counts;
	const Draw*  before = nullptr;
	for (const auto& draw: m_draws) {
		counts.draws++;
		if (before == nullptr || before->pipeline != draw.pipeline) {
			encoder.bindPipeline(vk::PipelineBindPoint::eGraphics, draw.pipeline);
			counts.pipelines++;
		}
		if (before == nullptr || before->state != draw.state) {
			counts.state_parts += m_states[draw.state].Record(
			    encoder, before != nullptr ? &m_states[before->state] : nullptr);
		}
		const auto vertices = Part(m_vertex_buffers, draw.vertex_buffers);
		if (!vertices.empty() &&
		    (before == nullptr ||
		     !std::ranges::equal(vertices, Part(m_vertex_buffers, before->vertex_buffers)))) {
			constexpr size_t MaxBuffers = 32;
			EXIT_IF(vertices.size() > MaxBuffers);
			std::array<vk::Buffer, MaxBuffers>     buffers {};
			std::array<vk::DeviceSize, MaxBuffers> offsets {};
			std::array<vk::DeviceSize, MaxBuffers> sizes {};
			for (size_t i = 0; i < vertices.size(); i++) {
				buffers[i] = vertices[i].buffer;
				offsets[i] = vertices[i].offset;
				sizes[i]   = vertices[i].size;
			}
			encoder.bindVertexBuffers2(0, static_cast<uint32_t>(vertices.size()), buffers.data(),
			                           offsets.data(), sizes.data(), nullptr);
			counts.vertex_bindings++;
		}
		if (draw.indexed && (before == nullptr || !before->indexed ||
		                     !(before->index_buffer == draw.index_buffer))) {
			encoder.bindIndexBuffer(draw.index_buffer.buffer, draw.index_buffer.offset,
			                        draw.index_buffer.type);
			counts.index_bindings++;
		}
		EncodeDescriptors(encoder, draw, before, counts);
		const auto push = Part(m_push, draw.push);
		if (!push.empty() && (before == nullptr || before->layout != draw.layout ||
		                      before->push_stages != draw.push_stages ||
		                      !SameBytes(push, Part(m_push, before->push)))) {
			encoder.pushConstants(draw.layout, draw.push_stages, 0,
			                      static_cast<uint32_t>(push.size()), push.data());
			counts.push_constants++;
		}
		const auto commands = Part(m_commands, draw.draws);
		if (draw.indexed && commands.size() > 1) {
			encoder.drawIndexedRanges(static_cast<uint32_t>(commands.size()), commands.data());
			before = &draw;
			continue;
		}
		for (const auto& command: commands) {
			if (draw.indexed) {
				encoder.drawIndexed(command.indexCount, command.instanceCount, command.firstIndex,
				                    command.vertexOffset, command.firstInstance);
			} else {
				encoder.draw(command.indexCount, command.instanceCount, command.firstIndex,
				             command.firstInstance);
			}
		}
		before = &draw;
	}
	return counts;
}

} // namespace Libs::Graphics::DrawBlock
