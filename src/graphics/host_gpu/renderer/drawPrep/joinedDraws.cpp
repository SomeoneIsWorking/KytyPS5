#include "graphics/host_gpu/renderer/drawPrep/joinedDraws.h"

#include "common/assert.h"
#include "common/liveSwitch.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>

namespace Libs::Graphics {

namespace {

enum Mode : int64_t { ModeOff, ModePackets, ModeAny };

Live::Switch g_join_draws("KYTY_JOIN_DRAWS", [](const char* value) -> int64_t {
	return value != nullptr && std::strcmp(value, "any") == 0 ? ModeAny : Live::ParseDefaultOff(value);
});

constexpr uint32_t AnyFollowing = 7;

constexpr vk::DeviceSize StorageAlignment = 256; // the most a device may ask for

vk::DeviceSize IndexBytes(vk::IndexType type) {
	switch (type) {
		case vk::IndexType::eUint8: return 1u;
		case vk::IndexType::eUint16: return 2u;
		default: return 4u;
	}
}

// Every range of the stage's buffers can be told in 32-bit byte offsets.
bool HasWordRanges(const PreparedBindings& bindings) {
	return std::ranges::none_of(bindings.buffers, [](const auto& view) {
		return view.range == VK_WHOLE_SIZE || view.offset + view.range > std::numeric_limits<uint32_t>::max();
	});
}

const std::vector<uint32_t>& Flattened(const PreparedBindings& bindings) {
	return bindings.runtime->resources->flattened_srt;
}

} // namespace

bool JoinedDraws::Requested() {
	const char* const value = std::getenv("KYTY_JOIN_DRAWS");
	return value != nullptr && value[0] != '\0';
}

bool JoinedDraws::Enabled() {
	return g_join_draws.On();
}

uint32_t JoinedDraws::Following(uint32_t announced) {
	return g_join_draws.Get() == ModeAny ? std::max(announced, AnyFollowing) : announced;
}

void JoinedDraws::SwapBindings(PreparedBindings& vertex) {
	std::swap(vertex.buffers, m_buffers);
	std::swap(vertex.flattened_srt, m_lines);
}

vk::Buffer JoinedDraws::Commands() const {
	return m_stream->Handle();
}

JoinedDraws::Record JoinedDraws::NextRecord() const {
	return {m_stream->BufferDeviceAddress() + RecordsOffset() + m_count * RecordBytes, m_place.first_index,
	        m_place.first_vertex};
}

bool JoinedDraws::Reserve(StreamBuffer& stream, uint64_t tick, const Draw& draw, uint32_t draws) {
	m_open     = false;
	m_reserved = false;
	const auto& vertices = *draw.vertices;
	const auto& indices  = *draw.indices;
	if (draws > MaxDraws || indices.buffer == nullptr ||
	    indices.offset % IndexBytes(indices.type) != 0 || !HasWordRanges(*draw.vertex) ||
	    std::ranges::count(std::span(vertices.sizes).first(vertices.count), vk::DeviceSize {0}) != 0) {
		return false;
	}
	// The bindings begin as many whole vertices before the first draw's as every stream has room for.
	std::optional<vk::DeviceSize> room;
	for (uint32_t i = 0; i < vertices.count; i++) {
		const auto& input = draw.vertex_input->buffers[i];
		if (input.fetch_index == 0) {
			const auto own = input.stride == 0 ? 0 : vertices.offsets[i] / input.stride;
			room           = std::min(room.value_or(own), own);
		}
	}
	const auto before = room.value_or(0);
	m_line = ShaderRecompiler::IR::JoinedDrawLineOf(draw.vertex->runtime->program->bindings,
	                                                static_cast<uint32_t>(Flattened(*draw.vertex).size()));
	const auto table_bytes = vk::DeviceSize {draws} * m_line.Dwords() * sizeof(uint32_t);
	m_table = (CountBytes + draws * RecordBytes + StorageAlignment - 1u) & ~(StorageAlignment - 1u);
	const auto [mapped, offset] = stream.Map(m_table + table_bytes, StorageAlignment, false);
	if (mapped == nullptr) {
		return false;
	}
	stream.Commit();
	m_stream   = &stream;
	m_mapped   = mapped;
	m_offset   = offset;
	m_capacity = draws;
	m_count    = 0;
	m_lines    = {stream.Handle(), offset + m_table, table_bytes};
	m_buffers.clear();
	for (const auto& view: draw.vertex->buffers) {
		m_buffers.emplace_back(view.buffer, 0, VK_WHOLE_SIZE);
	}

	m_vertices = vertices;
	for (uint32_t i = 0; i < vertices.count; i++) {
		const auto& input = draw.vertex_input->buffers[i];
		if (input.fetch_index == 0) {
			m_vertices.offsets[i] -= before * input.stride;
			m_vertices.sizes[i] = VK_WHOLE_SIZE;
		}
	}
	m_indices  = {indices.buffer, 0, indices.type};
	m_place    = {.first_index  = static_cast<uint32_t>(indices.offset / IndexBytes(indices.type)),
	              .first_vertex = static_cast<uint32_t>(before)};
	m_tick     = tick;
	m_reserved = true;
	return true;
}

void JoinedDraws::Open(const Draw& draw, const Recording& recording) {
	EXIT_IF(!m_reserved);
	m_reserved  = false;
	m_open      = true;
	m_recording = recording;
	m_pipeline  = draw.pipeline;
	if (draw.pixel != nullptr) {
		m_pixel_buffers   = draw.pixel->buffers;
		m_pixel_data      = draw.pixel->shader_data;
		m_pixel_flattened = Flattened(*draw.pixel);
	}
	Write(draw);
}

bool JoinedDraws::SameBuffers(const PreparedBindings& vertex) const {
	return Flattened(vertex).size() == m_line.flattened && HasWordRanges(vertex) &&
	       std::ranges::equal(vertex.buffers, m_buffers, {}, &vk::DescriptorBufferInfo::buffer,
	                          &vk::DescriptorBufferInfo::buffer);
}

bool JoinedDraws::SamePixelData(const PreparedBindings* pixel) const {
	return pixel == nullptr || (pixel->buffers == m_pixel_buffers && pixel->shader_data == m_pixel_data &&
	                            Flattened(*pixel) == m_pixel_flattened);
}

std::optional<uint32_t> JoinedDraws::FirstIndex(const Draw& draw) const {
	const auto& indices     = *draw.indices;
	const auto  index_bytes = IndexBytes(m_indices.type);
	if (indices.buffer != m_indices.buffer || indices.type != m_indices.type ||
	    indices.offset % index_bytes != 0) {
		return {};
	}
	return static_cast<uint32_t>(indices.offset / index_bytes);
}

std::optional<uint32_t> JoinedDraws::FirstVertex(const Draw& draw) const {
	const auto& vertices = *draw.vertices;
	if (vertices.count != m_vertices.count) {
		return {};
	}
	std::optional<vk::DeviceSize> first;
	for (uint32_t i = 0; i < vertices.count; i++) {
		const auto& input = draw.vertex_input->buffers[i];
		if (vertices.buffers[i] != m_vertices.buffers[i] || vertices.sizes[i] == 0 ||
		    vertices.offsets[i] < m_vertices.offsets[i]) {
			return {};
		}
		if (m_vertices.sizes[i] != VK_WHOLE_SIZE || input.stride == 0) {
			if (vertices.offsets[i] != m_vertices.offsets[i]) {
				return {};
			}
			continue;
		}
		const auto distance = vertices.offsets[i] - m_vertices.offsets[i];
		if (distance % input.stride != 0 || (first && *first != distance / input.stride)) {
			return {};
		}
		first = distance / input.stride;
	}
	if (first.value_or(0) > std::numeric_limits<int32_t>::max()) {
		return {};
	}
	return static_cast<uint32_t>(first.value_or(0));
}

DrawRun::JoinMiss JoinedDraws::VertexMiss(const Draw& draw) const {
	const auto own    = std::span(draw.vertices->buffers).first(draw.vertices->count);
	const auto groups = std::span(m_vertices.buffers).first(m_vertices.count);
	const auto stream = m_stream->Handle();
	if (std::ranges::count(own, stream) + std::ranges::count(groups, stream) != 0) {
		return DrawRun::JoinMiss::VertexCopies;
	}
	return std::ranges::equal(own, groups) ? DrawRun::JoinMiss::Vertices : DrawRun::JoinMiss::VertexBuffers;
}

void JoinedDraws::Close(DrawRun::JoinMiss miss) {
	if (m_open) {
		DrawRun::CountMiss(miss);
	}
	m_open = false;
}

bool JoinedDraws::Fits(const Draw& draw, bool continues) {
	using DrawRun::JoinMiss;
	if (!m_open) {
		return false;
	}
	const auto first_index  = FirstIndex(draw);
	const auto first_vertex = FirstVertex(draw);
	const auto miss = !continues                    ? JoinMiss::Run
	                  : m_count == m_capacity       ? JoinMiss::Full
	                  : draw.pipeline != m_pipeline ? JoinMiss::Pipeline
	                  : !SamePixelData(draw.pixel)  ? JoinMiss::Pixel
	                  : !SameBuffers(*draw.vertex)  ? JoinMiss::Buffers
	                  : !first_vertex               ? VertexMiss(draw)
	                  : !first_index                ? JoinMiss::Indices
	                                                : JoinMiss::Count;
	if (miss != JoinMiss::Count) {
		Close(miss);
		return false;
	}
	m_place = {.first_index = *first_index, .first_vertex = *first_vertex};
	return true;
}

bool JoinedDraws::Add(const Draw& draw, const Recording& recording) {
	if (!m_open || !(recording == m_recording)) {
		return false;
	}
	Write(draw);
	return true;
}

void JoinedDraws::Write(const Draw& draw) {
	using Line           = ShaderRecompiler::IR::JoinedDrawLine;
	const auto& bindings = *draw.vertex;
	m_words.resize(m_line.Dwords());
	m_words[Line::FirstVertexDword] = m_place.first_vertex;
	std::copy_n(bindings.shader_data.begin(), m_line.user_data, m_words.begin() + Line::UserDataDword);
	for (uint32_t i = 0; i < m_line.buffers; i++) {
		const auto& view    = bindings.buffers[i];
		const auto  dword   = m_line.BufferDword(i);
		m_words[dword]      = static_cast<uint32_t>(view.offset) + bindings.buffer_offsets[i];
		m_words[dword + 1u] = static_cast<uint32_t>(view.offset + view.range);
	}
	std::ranges::copy(Flattened(bindings), m_words.begin() + m_line.FlattenedDword());

	const auto line_bytes = vk::DeviceSize {m_line.Dwords()} * 4u;
	const auto write      = [&](vk::DeviceSize at, const void* data, vk::DeviceSize size) {
		std::memcpy(m_mapped + at, data, size);
		if (!m_stream->IsCoherent()) {
			m_stream->Flush(m_offset + at, size);
		}
	};
	write(m_table + m_count * line_bytes, m_words.data(), line_bytes);
	if (!draw.indirect) {
		const vk::DrawIndexedIndirectCommand record {
		    draw.index_count, draw.instance_count, m_place.first_index,
		    draw.vertex_offset + static_cast<int32_t>(m_place.first_vertex), draw.first_instance};
		write(CountBytes + m_count * RecordBytes, &record, sizeof(record));
	}
	m_count++;
	write(0, &m_count, sizeof(m_count));
}

} // namespace Libs::Graphics
