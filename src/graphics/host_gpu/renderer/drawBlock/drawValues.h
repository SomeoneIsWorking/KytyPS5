#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_DRAWVALUES_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_DRAWVALUES_H_

// What a draw's commands amount to: the pipeline, dynamic state, buffers, descriptors and push
// constants in effect at the draw, whichever commands set them and however long ago. ValueReader
// reads it from a command stream (commandStream.h), so a draw built into a block and the same draw
// recorded the old way compare by what the chip gets, not by how they were made.

#include "graphics/host_gpu/renderer/commandStream.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::DrawBlock {

enum class StatePart : uint32_t {
	Viewports,
	Scissors,
	LineWidth,
	BlendConstants,
	DepthTest,
	DepthWrite,
	DepthCompare,
	DepthBiasEnable,
	DepthBias,
	StencilTest,
	StencilFront,
	StencilBack,
	CullMode,
	FrontFace,
	DepthBoundsTest,
	DepthBounds,
	ColorWrite,
	Feedback,
	ShadingRate,
	Count,
};
[[nodiscard]] const char* StatePartName(StatePart part) noexcept;

// The dynamic state, one value for each part that `set` names. It takes the state commands of a
// command stream or of the draw path (the methods of CommandStream::Encoder).
class StateValues {
public:
	static constexpr uint32_t MaxViewports = 16;
	struct Viewports {
		uint32_t                               count = 0;
		std::array<vk::Viewport, MaxViewports> values {};
	};
	struct Scissors {
		uint32_t                             count = 0;
		std::array<vk::Rect2D, MaxViewports> values {};
	};
	struct StencilFace {
		vk::StencilOp fail         = vk::StencilOp::eKeep;
		vk::StencilOp pass         = vk::StencilOp::eKeep;
		vk::StencilOp depth_fail   = vk::StencilOp::eKeep;
		vk::CompareOp compare      = vk::CompareOp::eNever;
		uint32_t      compare_mask = 0;
		uint32_t      write_mask   = 0;
		uint32_t      reference    = 0;
	};
	struct ColorWrites {
		uint32_t                                             count = 0;
		std::array<vk::Bool32, RENDER_COLOR_ATTACHMENTS_MAX> values {};
	};

	void setViewportWithCount(uint32_t count, const vk::Viewport* viewports);
	void setScissorWithCount(uint32_t count, const vk::Rect2D* scissors);
	void setLineWidth(float width);
	void setBlendConstants(const float constants[4]);
	void setDepthTestEnable(vk::Bool32 enable);
	void setDepthWriteEnable(vk::Bool32 enable);
	void setDepthCompareOp(vk::CompareOp op);
	void setDepthBiasEnable(vk::Bool32 enable);
	void setDepthBias(float constant, float clamp, float slope);
	void setStencilTestEnable(vk::Bool32 enable);
	void setStencilOp(vk::StencilFaceFlags faces, vk::StencilOp fail, vk::StencilOp pass,
	                  vk::StencilOp depth_fail, vk::CompareOp compare);
	void setStencilCompareMask(vk::StencilFaceFlags faces, uint32_t mask);
	void setStencilWriteMask(vk::StencilFaceFlags faces, uint32_t mask);
	void setStencilReference(vk::StencilFaceFlags faces, uint32_t reference);
	void setCullMode(vk::CullModeFlags mode);
	void setFrontFace(vk::FrontFace face);
	void setDepthBoundsTestEnable(vk::Bool32 enable);
	void setDepthBounds(float min, float max);
	void setColorWriteEnableEXT(uint32_t count, const vk::Bool32* enables);
	void setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspects);
	void setFragmentShadingRateKHR(vk::Extent2D texels);

	[[nodiscard]] bool Has(StatePart part) const noexcept { return (m_set & Bit(part)) != 0; }
	// Whether a draw uses the part: the values of a test that is off do not count.
	[[nodiscard]] bool                       Uses(StatePart part) const noexcept;
	[[nodiscard]] std::span<const std::byte> Bytes(StatePart part) const noexcept;
	// Every byte: equal states are equal here, since unset parts stay zero.
	[[nodiscard]] std::span<const std::byte> AllBytes() const noexcept;
	// Records the parts of this state that `before` (null: nothing) does not hold already.
	// Returns how many.
	uint32_t Record(CommandStream::Encoder& encoder, const StateValues* before) const;

private:
	[[nodiscard]] static constexpr uint32_t Bit(StatePart part) noexcept {
		return 1u << static_cast<uint32_t>(part);
	}
	template <typename Change>
	void Faces(vk::StencilFaceFlags faces, const Change& change);

	uint32_t                m_set = 0;
	Viewports               m_viewports;
	Scissors                m_scissors;
	float                   m_line_width = 0.0f;
	std::array<float, 4>    m_blend {};
	vk::Bool32              m_depth_test        = VK_FALSE;
	vk::Bool32              m_depth_write       = VK_FALSE;
	vk::CompareOp           m_depth_compare     = vk::CompareOp::eNever;
	vk::Bool32              m_depth_bias_enable = VK_FALSE;
	std::array<float, 3>    m_depth_bias {};
	vk::Bool32              m_stencil_test = VK_FALSE;
	StencilFace             m_front;
	StencilFace             m_back;
	uint32_t                m_cull_mode   = 0;
	vk::FrontFace           m_front_face  = vk::FrontFace::eCounterClockwise;
	vk::Bool32              m_bounds_test = VK_FALSE;
	std::array<float, 2>    m_bounds {};
	ColorWrites             m_color_writes;
	uint32_t                m_feedback = 0;
	std::array<uint32_t, 2> m_shading_rate {};
};

struct VertexBufferValue {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::DeviceSize size   = 0;

	bool operator==(const VertexBufferValue&) const = default;
};
struct IndexBufferValue {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::IndexType  type   = vk::IndexType::eUint16;

	bool operator==(const IndexBufferValue&) const = default;
};
struct DescriptorValue {
	uint32_t                      binding  = 0;
	uint32_t                      element  = 0;
	vk::DescriptorType            type     = vk::DescriptorType::eSampler;
	bool                          is_image = false;
	bool                          older    = false; // set before the pipeline layout last changed
	CommandStream::DescriptorInfo info;
};

struct DrawValues {
	static constexpr uint32_t MaxPushBytes = 256;

	bool         complete = false; // everything since the command buffer's begin was read
	vk::Pipeline pipeline = nullptr;
	StateValues  state;
	std::vector<VertexBufferValue>    vertex_buffers;
	IndexBufferValue                  index_buffer;
	std::vector<DescriptorValue>      descriptors; // sorted by binding, element
	uint32_t                          push_bytes = 0;
	std::array<uint8_t, MaxPushBytes> push {};
	bool                              indexed = false;
	std::vector<vk::DrawIndexedIndirectCommand>
	    draws; // firstIndex is a first vertex if not indexed
};

// Reads the packets of a command stream in order.
class ValueReader {
public:
	using OnDraw = void (*)(void* context, const DrawValues& values);
	ValueReader(OnDraw on_draw, void* context): m_on_draw(on_draw), m_context(context) {}

	void Read(const CommandStream::Header& packet);
	// Commands went to the command buffer past the stream: nothing is known until the next begin.
	void Lost() noexcept { m_values.complete = false; }

	// CommandStream::Replay's executor.
	void Begin(const CommandStream::BeginPacket& packet);
	void Submit(const CommandStream::SubmitPacket&) {}
	void DrainMarker(uint64_t) {}
	void EnterSite(const void*, const void*) {}
	void LeaveSite() {}
	void bindPipeline(vk::PipelineBindPoint point, vk::Pipeline pipeline);
	void bindDescriptorSets(vk::PipelineBindPoint point, vk::PipelineLayout layout,
	                        uint32_t first_set, uint32_t set_count, const vk::DescriptorSet* sets,
	                        uint32_t dynamic_count, const uint32_t* dynamic_offsets);
	void pushDescriptorSetKHR(vk::PipelineBindPoint point, vk::PipelineLayout layout, uint32_t set,
	                          uint32_t count, const vk::WriteDescriptorSet* writes);
	void updateDescriptorSets(vk::DescriptorSet set, uint32_t count,
	                          const vk::WriteDescriptorSet* writes);
	void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, uint32_t offset,
	                   uint32_t size, const void* data);
	void bindVertexBuffers2(uint32_t first, uint32_t count, const vk::Buffer* buffers,
	                        const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
	                        const vk::DeviceSize* strides);
	void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type);
	void draw(uint32_t vertices, uint32_t instances, uint32_t first_vertex,
	          uint32_t first_instance);
	void drawIndexed(uint32_t indices, uint32_t instances, uint32_t first_index,
	                 int32_t vertex_offset, uint32_t first_instance);
	void drawIndexedRanges(uint32_t count, const vk::DrawIndexedIndirectCommand* draws);
#define KYTY_DRAW_BLOCK_STATE(name)                                                                \
	template <typename... Args>                                                                    \
	void name(Args... args) {                                                                      \
		m_values.state.name(args...);                                                              \
	}
	KYTY_DRAW_BLOCK_STATE(setViewportWithCount)
	KYTY_DRAW_BLOCK_STATE(setScissorWithCount)
	KYTY_DRAW_BLOCK_STATE(setLineWidth)
	KYTY_DRAW_BLOCK_STATE(setBlendConstants)
	KYTY_DRAW_BLOCK_STATE(setDepthTestEnable)
	KYTY_DRAW_BLOCK_STATE(setDepthWriteEnable)
	KYTY_DRAW_BLOCK_STATE(setDepthCompareOp)
	KYTY_DRAW_BLOCK_STATE(setDepthBiasEnable)
	KYTY_DRAW_BLOCK_STATE(setDepthBias)
	KYTY_DRAW_BLOCK_STATE(setStencilTestEnable)
	KYTY_DRAW_BLOCK_STATE(setStencilOp)
	KYTY_DRAW_BLOCK_STATE(setStencilCompareMask)
	KYTY_DRAW_BLOCK_STATE(setStencilWriteMask)
	KYTY_DRAW_BLOCK_STATE(setStencilReference)
	KYTY_DRAW_BLOCK_STATE(setCullMode)
	KYTY_DRAW_BLOCK_STATE(setFrontFace)
	KYTY_DRAW_BLOCK_STATE(setDepthBoundsTestEnable)
	KYTY_DRAW_BLOCK_STATE(setDepthBounds)
	KYTY_DRAW_BLOCK_STATE(setColorWriteEnableEXT)
	KYTY_DRAW_BLOCK_STATE(setAttachmentFeedbackLoopEnableEXT)
#undef KYTY_DRAW_BLOCK_STATE
	void setFragmentShadingRateKHR(vk::Extent2D texels) {
		m_values.state.setFragmentShadingRateKHR(texels);
	}
	// Commands that change nothing a draw reads from the command buffer.
#define KYTY_DRAW_BLOCK_IGNORED(name)                                                              \
	template <typename... Args>                                                                    \
	void name(const Args&...) {}
	KYTY_DRAW_BLOCK_IGNORED(beginRendering)
	KYTY_DRAW_BLOCK_IGNORED(endRendering)
	KYTY_DRAW_BLOCK_IGNORED(pipelineBarrier2)
	KYTY_DRAW_BLOCK_IGNORED(pipelineBarrier)
	KYTY_DRAW_BLOCK_IGNORED(copyBuffer)
	KYTY_DRAW_BLOCK_IGNORED(copyBufferToImage)
	KYTY_DRAW_BLOCK_IGNORED(copyImageToBuffer)
	KYTY_DRAW_BLOCK_IGNORED(copyImage)
	KYTY_DRAW_BLOCK_IGNORED(fillBuffer)
	KYTY_DRAW_BLOCK_IGNORED(drawMeshTasksEXT)
	KYTY_DRAW_BLOCK_IGNORED(drawMeshTasksIndirectEXT)
	KYTY_DRAW_BLOCK_IGNORED(drawMeshTasksIndirectCountEXT)
	KYTY_DRAW_BLOCK_IGNORED(drawIndirect)
	KYTY_DRAW_BLOCK_IGNORED(drawIndexedIndirect)
	KYTY_DRAW_BLOCK_IGNORED(drawIndirectCount)
	KYTY_DRAW_BLOCK_IGNORED(drawIndexedIndirectCount)
	KYTY_DRAW_BLOCK_IGNORED(dispatch)
	KYTY_DRAW_BLOCK_IGNORED(dispatchIndirect)
	KYTY_DRAW_BLOCK_IGNORED(dispatchBase)
	KYTY_DRAW_BLOCK_IGNORED(resetQueryPool)
	KYTY_DRAW_BLOCK_IGNORED(beginQuery)
	KYTY_DRAW_BLOCK_IGNORED(endQuery)
	KYTY_DRAW_BLOCK_IGNORED(copyQueryPoolResults)
	KYTY_DRAW_BLOCK_IGNORED(writeTimestamp2)
	KYTY_DRAW_BLOCK_IGNORED(hostCopy)
	KYTY_DRAW_BLOCK_IGNORED(writeBufferMarkerAMD)
	KYTY_DRAW_BLOCK_IGNORED(clearColorImage)
	KYTY_DRAW_BLOCK_IGNORED(clearDepthStencilImage)
#undef KYTY_DRAW_BLOCK_IGNORED

private:
	using Descriptors = std::vector<DescriptorValue>;
	static void Write(Descriptors& descriptors, uint32_t count,
	                  const vk::WriteDescriptorSet* writes);
	void        Drawn(bool indexed, std::span<const vk::DrawIndexedIndirectCommand> draws);

	OnDraw                                           m_on_draw = nullptr;
	void*                                            m_context = nullptr;
	DrawValues                                       m_values;
	vk::PipelineLayout                               m_layout = nullptr;
	std::unordered_map<VkDescriptorSet, Descriptors> m_sets;
	CommandStream::ReplayState                       m_replay;
};

// Where a bound range lies: the guest address it holds (0: none, a copy), and its bytes (null: not
// readable from here).
struct Place {
	uint64_t       guest = 0;
	const uint8_t* bytes = nullptr;
};
class PlaceFinder {
public:
	virtual ~PlaceFinder() = default;
	[[nodiscard]] virtual Place Find(vk::Buffer buffer, uint64_t offset, uint64_t size) const = 0;
};

enum class Difference : uint8_t {
	None,
	Pipeline,
	State,        // detail: the StatePart
	VertexBuffer, // detail: the binding
	IndexBuffer,
	Descriptor, // another buffer, view, sampler, layout or range; detail: the binding
	Contents,   // the same range of the game's memory, copied with other bytes; detail: the binding
	MissingBinding, // one side has no descriptor there; detail: the binding
	PushConstants,  // detail: the first byte
	Draws,          // counts, offsets, number of draws
};
[[nodiscard]] const char* DifferenceName(Difference difference) noexcept;
struct Comparison {
	Difference difference = Difference::None;
	uint32_t   detail     = 0;
};
// The first difference between the draw as recorded the old way and the block's. A buffer may lie
// elsewhere when `places` shows the same guest range or the same bytes there.
[[nodiscard]] Comparison Compare(const DrawValues& recorded, const DrawValues& block,
                                 const PlaceFinder& places);

} // namespace Libs::Graphics::DrawBlock

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWBLOCK_DRAWVALUES_H_
