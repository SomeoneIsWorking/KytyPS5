#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_JOINEDDRAWS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_JOINEDDRAWS_H_

#include "graphics/host_gpu/renderer/drawPrep/drawGeometry.h"
#include "graphics/host_gpu/renderer/drawPrep/drawRun.h"
#include "graphics/shader/recompiler/ir/passes/BindingLayout.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace Libs::Graphics {

class StreamBuffer;
struct PreparedBindings;

// KYTY_JOIN_DRAWS (live, default 0; the shader variants exist only when it was set at startup;
// "any" also joins draws outside packets, for replays of recordings without them):
// neighbouring indexed draws of a draw packet (hybrid/kytyGpuDrawPacket.h) as one multi-draw.
//
// The first draw of a group is recorded with the joined variant of its vertex shader
// (ShaderRecompiler::IR::JoinedDrawLine), each buffer bound whole, as an indirect draw whose
// records, count and table of lines are in the stream ring. A draw that continues the run
// (drawRun.h), changes nothing the pixel shader sees and has its buffers, vertices and indices in
// the same host buffers adds its record and line and raises the count, before the command buffer is
// submitted; nothing is recorded for it. The record of a draw whose arguments are in guest memory is
// written by the index clamp (indexClamp.h), if its dispatch can still take the draw. Everything else
// about it (finding and uploading what it reads) happened as for any draw.
//
// Vertex attributes past the end of a joined draw's own vertices read what follows them in the host
// buffer instead of zero.
class JoinedDraws {
public:
	static constexpr uint32_t       MaxDraws    = 32;
	static constexpr vk::DeviceSize RecordBytes = sizeof(vk::DrawIndexedIndirectCommand);

	struct Draw {
		const PreparedBindings*      vertex       = nullptr;
		const PreparedBindings*      pixel        = nullptr; // null without an active pixel shader
		const ShaderVertexInputInfo* vertex_input = nullptr;
		const PreparedVertexBuffers* vertices     = nullptr;
		const PreparedIndexBuffer*   indices      = nullptr;
		// The pipeline that draws it alone: it stands for the programs and the state.
		vk::Pipeline                 pipeline;
		bool                         indirect       = false; // the GPU writes its record
		uint32_t                     index_count    = 0;
		uint32_t                     instance_count = 0;
		int32_t                      vertex_offset  = 0;
		uint32_t                     first_instance = 0;
	};
	// The record of the next draw, and what to add to its first index and first vertex.
	struct Record {
		vk::DeviceAddress address      = 0;
		uint32_t          first_index  = 0;
		uint32_t          first_vertex = 0;
	};
	// Where a group is recorded. Within one rendering instance only draws are recorded.
	struct Recording {
		vk::CommandBuffer command;
		uint64_t          tick      = 0;
		uint64_t          rendering = 0;

		bool operator==(const Recording&) const = default;
	};

	[[nodiscard]] static bool Requested();
	[[nodiscard]] static bool Enabled();
	// How many draws a group is made for after its first, which announced `announced`.
	[[nodiscard]] static uint32_t Following(uint32_t announced);

	// Takes room for a group of up to `draws` led by `draw`. False when it cannot lead one, or when
	// the room is still in use. `tick` is the scheduler's.
	[[nodiscard]] bool Reserve(StreamBuffer& stream, uint64_t tick, const Draw& draw, uint32_t draws);
	[[nodiscard]] bool ReservedAt(uint64_t tick) const { return m_reserved && m_tick == tick; }
	// The group begins with the draw it was reserved for.
	void Open(const Draw& draw, const Recording& recording);
	// Whether the open group can take the draw, which `continues` the run of the draw before it. Add then
	// does, if nothing ended the group's recording.
	[[nodiscard]] bool Fits(const Draw& draw, bool continues);
	[[nodiscard]] bool Add(const Draw& draw, const Recording& recording);
	void               Close() { m_open = false; }
	void               Close(DrawRun::JoinMiss miss);
	// Of the draw Reserve or Fits took last, until Open or Add.
	[[nodiscard]] Record NextRecord() const;

	// What the first draw binds instead of its own. The vertex buffers reach to the ends of their
	// buffers. SwapBindings exchanges the storage buffers and the flattened SRT; twice restores them.
	void                                       SwapBindings(PreparedBindings& vertex);
	[[nodiscard]] const PreparedVertexBuffers& Vertices() const { return m_vertices; }
	[[nodiscard]] const PreparedIndexBuffer&   Indices() const { return m_indices; }

	[[nodiscard]] vk::Buffer     Commands() const;
	[[nodiscard]] vk::DeviceSize CountOffset() const { return m_offset; }
	[[nodiscard]] vk::DeviceSize RecordsOffset() const { return m_offset + CountBytes; }
	[[nodiscard]] uint32_t       Capacity() const { return m_capacity; }

private:
	static constexpr vk::DeviceSize CountBytes = 16;

	// Where a draw's vertices and indices begin in the group's bindings.
	struct Place {
		uint32_t first_index  = 0;
		uint32_t first_vertex = 0;
	};
	// Null in the one that does not match the group's.
	[[nodiscard]] std::optional<uint32_t> FirstIndex(const Draw& draw) const;
	[[nodiscard]] std::optional<uint32_t> FirstVertex(const Draw& draw) const;
	// Why FirstVertex gave none.
	[[nodiscard]] DrawRun::JoinMiss       VertexMiss(const Draw& draw) const;
	[[nodiscard]] bool                 SameBuffers(const PreparedBindings& vertex) const;
	[[nodiscard]] bool                 SamePixelData(const PreparedBindings* pixel) const;
	void                               Write(const Draw& draw);

	bool           m_open     = false;
	bool           m_reserved = false;
	Recording      m_recording;
	uint64_t       m_tick     = 0; // when the room was taken
	uint32_t       m_capacity = 0;
	uint32_t       m_count    = 0;
	StreamBuffer*  m_stream   = nullptr;
	uint8_t*       m_mapped   = nullptr; // of the count
	vk::DeviceSize m_offset   = 0;       // the same in the ring
	vk::DeviceSize m_table    = 0;       // the table's distance from it
	Place          m_place;              // of the draw Reserve or Fits looked at

	ShaderRecompiler::IR::JoinedDrawLine  m_line;
	std::vector<uint32_t>                 m_words; // a line being written
	vk::Pipeline                          m_pipeline;
	std::vector<vk::DescriptorBufferInfo> m_buffers;
	vk::DescriptorBufferInfo              m_lines;
	PreparedVertexBuffers                 m_vertices;
	PreparedIndexBuffer                   m_indices;
	// What the pixel shader reads.
	std::vector<vk::DescriptorBufferInfo> m_pixel_buffers;
	std::vector<uint32_t>                 m_pixel_data;
	std::vector<uint32_t>                 m_pixel_flattened;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_JOINEDDRAWS_H_
