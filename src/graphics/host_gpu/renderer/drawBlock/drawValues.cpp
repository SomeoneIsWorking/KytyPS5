#include "graphics/host_gpu/renderer/drawBlock/drawValues.h"

#include <algorithm>
#include <cstring>

namespace Libs::Graphics::DrawBlock {

const char* StatePartName(StatePart part) noexcept {
	static constexpr std::array<const char*, static_cast<size_t>(StatePart::Count)> names {
	    "viewports",     "scissors",     "line width",        "blend constants",
	    "depth test",    "depth write",  "depth compare",     "depth bias enable",
	    "depth bias",    "stencil test", "front stencil",     "back stencil",
	    "cull mode",     "front face",   "depth bounds test", "depth bounds",
	    "colour writes", "feedback",     "shading rate"};
	return part < StatePart::Count ? names[static_cast<size_t>(part)] : "?";
}

const char* DifferenceName(Difference difference) noexcept {
	static constexpr std::array<const char*, 10> names {
	    "none",       "pipeline", "state",           "vertex buffer",  "index buffer",
	    "descriptor", "contents", "missing binding", "push constants", "draws"};
	return names[static_cast<size_t>(difference)];
}

void StateValues::setViewportWithCount(uint32_t count, const vk::Viewport* viewports) {
	EXIT_IF(count > MaxViewports);
	m_viewports       = {};
	m_viewports.count = count;
	std::copy_n(viewports, count, m_viewports.values.begin());
	m_set |= Bit(StatePart::Viewports);
}

void StateValues::setScissorWithCount(uint32_t count, const vk::Rect2D* scissors) {
	EXIT_IF(count > MaxViewports);
	m_scissors       = {};
	m_scissors.count = count;
	std::copy_n(scissors, count, m_scissors.values.begin());
	m_set |= Bit(StatePart::Scissors);
}

void StateValues::setLineWidth(float width) {
	m_line_width = width;
	m_set |= Bit(StatePart::LineWidth);
}

void StateValues::setBlendConstants(const float constants[4]) {
	std::copy_n(constants, 4, m_blend.begin());
	m_set |= Bit(StatePart::BlendConstants);
}

void StateValues::setDepthTestEnable(vk::Bool32 enable) {
	m_depth_test = enable;
	m_set |= Bit(StatePart::DepthTest);
}

void StateValues::setDepthWriteEnable(vk::Bool32 enable) {
	m_depth_write = enable;
	m_set |= Bit(StatePart::DepthWrite);
}

void StateValues::setDepthCompareOp(vk::CompareOp op) {
	m_depth_compare = op;
	m_set |= Bit(StatePart::DepthCompare);
}

void StateValues::setDepthBiasEnable(vk::Bool32 enable) {
	m_depth_bias_enable = enable;
	m_set |= Bit(StatePart::DepthBiasEnable);
}

void StateValues::setDepthBias(float constant, float clamp, float slope) {
	m_depth_bias = {constant, clamp, slope};
	m_set |= Bit(StatePart::DepthBias);
}

void StateValues::setStencilTestEnable(vk::Bool32 enable) {
	m_stencil_test = enable;
	m_set |= Bit(StatePart::StencilTest);
}

template <typename Change>
void StateValues::Faces(vk::StencilFaceFlags faces, const Change& change) {
	if (faces & vk::StencilFaceFlagBits::eFront) {
		change(m_front);
		m_set |= Bit(StatePart::StencilFront);
	}
	if (faces & vk::StencilFaceFlagBits::eBack) {
		change(m_back);
		m_set |= Bit(StatePart::StencilBack);
	}
}

void StateValues::setStencilOp(vk::StencilFaceFlags faces, vk::StencilOp fail, vk::StencilOp pass,
                               vk::StencilOp depth_fail, vk::CompareOp compare) {
	Faces(faces, [&](StencilFace& face) {
		face.fail       = fail;
		face.pass       = pass;
		face.depth_fail = depth_fail;
		face.compare    = compare;
	});
}

void StateValues::setStencilCompareMask(vk::StencilFaceFlags faces, uint32_t mask) {
	Faces(faces, [&](StencilFace& face) { face.compare_mask = mask; });
}

void StateValues::setStencilWriteMask(vk::StencilFaceFlags faces, uint32_t mask) {
	Faces(faces, [&](StencilFace& face) { face.write_mask = mask; });
}

void StateValues::setStencilReference(vk::StencilFaceFlags faces, uint32_t reference) {
	Faces(faces, [&](StencilFace& face) { face.reference = reference; });
}

void StateValues::setCullMode(vk::CullModeFlags mode) {
	m_cull_mode = static_cast<uint32_t>(mode);
	m_set |= Bit(StatePart::CullMode);
}

void StateValues::setFrontFace(vk::FrontFace face) {
	m_front_face = face;
	m_set |= Bit(StatePart::FrontFace);
}

void StateValues::setDepthBoundsTestEnable(vk::Bool32 enable) {
	m_bounds_test = enable;
	m_set |= Bit(StatePart::DepthBoundsTest);
}

void StateValues::setDepthBounds(float min, float max) {
	m_bounds = {min, max};
	m_set |= Bit(StatePart::DepthBounds);
}

void StateValues::setColorWriteEnableEXT(uint32_t count, const vk::Bool32* enables) {
	EXIT_IF(count > m_color_writes.values.size());
	m_color_writes       = {};
	m_color_writes.count = count;
	std::copy_n(enables, count, m_color_writes.values.begin());
	m_set |= Bit(StatePart::ColorWrite);
}

void StateValues::setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspects) {
	m_feedback = static_cast<uint32_t>(aspects);
	m_set |= Bit(StatePart::Feedback);
}

void StateValues::setFragmentShadingRateKHR(vk::Extent2D texels) {
	m_shading_rate = {texels.width, texels.height};
	m_set |= Bit(StatePart::ShadingRate);
}

bool StateValues::Uses(StatePart part) const noexcept {
	switch (part) {
		case StatePart::DepthBias: return m_depth_bias_enable != VK_FALSE;
		case StatePart::StencilFront:
		case StatePart::StencilBack: return m_stencil_test != VK_FALSE;
		case StatePart::DepthBounds: return m_bounds_test != VK_FALSE;
		default: return true;
	}
}

std::span<const std::byte> StateValues::Bytes(StatePart part) const noexcept {
	const auto bytes = [](const auto& value) { return std::as_bytes(std::span {&value, 1}); };
	switch (part) {
		case StatePart::Viewports: return bytes(m_viewports);
		case StatePart::Scissors: return bytes(m_scissors);
		case StatePart::LineWidth: return bytes(m_line_width);
		case StatePart::BlendConstants: return bytes(m_blend);
		case StatePart::DepthTest: return bytes(m_depth_test);
		case StatePart::DepthWrite: return bytes(m_depth_write);
		case StatePart::DepthCompare: return bytes(m_depth_compare);
		case StatePart::DepthBiasEnable: return bytes(m_depth_bias_enable);
		case StatePart::DepthBias: return bytes(m_depth_bias);
		case StatePart::StencilTest: return bytes(m_stencil_test);
		case StatePart::StencilFront: return bytes(m_front);
		case StatePart::StencilBack: return bytes(m_back);
		case StatePart::CullMode: return bytes(m_cull_mode);
		case StatePart::FrontFace: return bytes(m_front_face);
		case StatePart::DepthBoundsTest: return bytes(m_bounds_test);
		case StatePart::DepthBounds: return bytes(m_bounds);
		case StatePart::ColorWrite: return bytes(m_color_writes);
		case StatePart::Feedback: return bytes(m_feedback);
		case StatePart::ShadingRate: return bytes(m_shading_rate);
		case StatePart::Count: break;
	}
	return {};
}

std::span<const std::byte> StateValues::AllBytes() const noexcept {
	static_assert(std::is_trivially_copyable_v<StateValues>);
	static_assert(std::has_unique_object_representations_v<StencilFace> &&
	              alignof(StateValues) == 4);
	return std::as_bytes(std::span {this, 1});
}

uint32_t StateValues::Record(CommandStream::Encoder& encoder, const StateValues* before) const {
	uint32_t   recorded = 0;
	const auto changed  = [&](StatePart part) {
		if (!Has(part) || !Uses(part)) {
			return false;
		}
		// A part the draw before did not use was not recorded for it.
		if (before != nullptr && before->Has(part) && before->Uses(part) &&
		    std::ranges::equal(Bytes(part), before->Bytes(part))) {
			return false;
		}
		recorded++;
		return true;
	};
	const auto stencil = [&](vk::StencilFaceFlagBits side, const StencilFace& face) {
		encoder.setStencilOp(side, face.fail, face.pass, face.depth_fail, face.compare);
		encoder.setStencilCompareMask(side, face.compare_mask);
		encoder.setStencilWriteMask(side, face.write_mask);
		encoder.setStencilReference(side, face.reference);
	};
	if (changed(StatePart::Viewports)) {
		encoder.setViewportWithCount(m_viewports.count, m_viewports.values.data());
	}
	if (changed(StatePart::Scissors)) {
		encoder.setScissorWithCount(m_scissors.count, m_scissors.values.data());
	}
	if (changed(StatePart::LineWidth)) {
		encoder.setLineWidth(m_line_width);
	}
	if (changed(StatePart::BlendConstants)) {
		encoder.setBlendConstants(m_blend.data());
	}
	if (changed(StatePart::DepthTest)) {
		encoder.setDepthTestEnable(m_depth_test);
	}
	if (changed(StatePart::DepthWrite)) {
		encoder.setDepthWriteEnable(m_depth_write);
	}
	if (changed(StatePart::DepthCompare)) {
		encoder.setDepthCompareOp(m_depth_compare);
	}
	if (changed(StatePart::DepthBiasEnable)) {
		encoder.setDepthBiasEnable(m_depth_bias_enable);
	}
	if (changed(StatePart::DepthBias)) {
		encoder.setDepthBias(m_depth_bias[0], m_depth_bias[1], m_depth_bias[2]);
	}
	if (changed(StatePart::StencilTest)) {
		encoder.setStencilTestEnable(m_stencil_test);
	}
	if (changed(StatePart::StencilFront)) {
		stencil(vk::StencilFaceFlagBits::eFront, m_front);
	}
	if (changed(StatePart::StencilBack)) {
		stencil(vk::StencilFaceFlagBits::eBack, m_back);
	}
	if (changed(StatePart::CullMode)) {
		encoder.setCullMode(vk::CullModeFlags(m_cull_mode));
	}
	if (changed(StatePart::FrontFace)) {
		encoder.setFrontFace(m_front_face);
	}
	if (changed(StatePart::DepthBoundsTest)) {
		encoder.setDepthBoundsTestEnable(m_bounds_test);
	}
	if (changed(StatePart::DepthBounds)) {
		encoder.setDepthBounds(m_bounds[0], m_bounds[1]);
	}
	if (changed(StatePart::ColorWrite)) {
		encoder.setColorWriteEnableEXT(m_color_writes.count, m_color_writes.values.data());
	}
	if (changed(StatePart::Feedback)) {
		encoder.setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags(m_feedback));
	}
	if (changed(StatePart::ShadingRate)) {
		encoder.setFragmentShadingRateKHR({m_shading_rate[0], m_shading_rate[1]});
	}
	return recorded;
}

void ValueReader::Read(const CommandStream::Header& packet) {
	if (packet.op != CommandStream::Op::Wrap) {
		CommandStream::Replay(packet, *this, m_replay, nullptr, nullptr);
	}
}

void ValueReader::Begin(const CommandStream::BeginPacket&) {
	m_values          = {};
	m_values.complete = true;
	m_layout          = nullptr;
	m_sets.clear();
}

void ValueReader::bindPipeline(vk::PipelineBindPoint point, vk::Pipeline pipeline) {
	if (point == vk::PipelineBindPoint::eGraphics) {
		m_values.pipeline = pipeline;
	}
}

void ValueReader::bindDescriptorSets(vk::PipelineBindPoint point, vk::PipelineLayout layout,
                                     uint32_t first_set, uint32_t set_count,
                                     const vk::DescriptorSet* sets, uint32_t, const uint32_t*) {
	if (point != vk::PipelineBindPoint::eGraphics || first_set != 0 || set_count == 0) {
		return;
	}
	const auto found = m_sets.find(static_cast<VkDescriptorSet>(sets[0]));
	if (found == m_sets.end()) {
		Lost(); // written before this command buffer began
		return;
	}
	m_values.descriptors = found->second;
	m_layout             = layout;
}

void ValueReader::Write(Descriptors& descriptors, uint32_t count,
                        const vk::WriteDescriptorSet* writes) {
	for (const auto& write: std::span {writes, count}) {
		for (uint32_t i = 0; i < write.descriptorCount; i++) {
			DescriptorValue value {.binding  = write.dstBinding,
			                       .element  = write.dstArrayElement + i,
			                       .type     = write.descriptorType,
			                       .is_image = write.pImageInfo != nullptr};
			std::memcpy(&value.info,
			            value.is_image ? static_cast<const void*>(write.pImageInfo + i)
			                           : static_cast<const void*>(write.pBufferInfo + i),
			            sizeof(value.info));
			const auto place = std::ranges::lower_bound(
			    descriptors, std::pair {value.binding, value.element}, {},
			    [](const DescriptorValue& v) { return std::pair {v.binding, v.element}; });
			if (place != descriptors.end() && place->binding == value.binding &&
			    place->element == value.element) {
				*place = value;
			} else {
				descriptors.insert(place, value);
			}
		}
	}
}

void ValueReader::pushDescriptorSetKHR(vk::PipelineBindPoint point, vk::PipelineLayout layout,
                                       uint32_t set, uint32_t count,
                                       const vk::WriteDescriptorSet* writes) {
	if (point != vk::PipelineBindPoint::eGraphics || set != 0) {
		return;
	}
	if (layout != m_layout) {
		for (auto& descriptor: m_values.descriptors) {
			descriptor.older = true;
		}
		m_layout = layout;
	}
	Write(m_values.descriptors, count, writes);
}

void ValueReader::updateDescriptorSets(vk::DescriptorSet set, uint32_t count,
                                       const vk::WriteDescriptorSet* writes) {
	Write(m_sets[static_cast<VkDescriptorSet>(set)], count, writes);
}

void ValueReader::pushConstants(vk::PipelineLayout, vk::ShaderStageFlags stages, uint32_t offset,
                                uint32_t size, const void* data) {
	if (stages & vk::ShaderStageFlagBits::eCompute) {
		return;
	}
	EXIT_IF(offset + size > DrawValues::MaxPushBytes);
	std::memcpy(m_values.push.data() + offset, data, size);
	m_values.push_bytes = std::max(m_values.push_bytes, offset + size);
}

void ValueReader::bindVertexBuffers2(uint32_t first, uint32_t count, const vk::Buffer* buffers,
                                     const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
                                     const vk::DeviceSize*) {
	auto& bound = m_values.vertex_buffers;
	bound.resize(std::max<size_t>(bound.size(), first + count));
	for (uint32_t i = 0; i < count; i++) {
		bound[first + i] = {buffers[i], offsets[i], sizes != nullptr ? sizes[i] : VK_WHOLE_SIZE};
	}
}

void ValueReader::bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) {
	m_values.index_buffer = {buffer, offset, type};
}

void ValueReader::Drawn(bool indexed, std::span<const vk::DrawIndexedIndirectCommand> draws) {
	m_values.indexed = indexed;
	m_values.draws.assign(draws.begin(), draws.end());
	m_on_draw(m_context, m_values);
}

void ValueReader::draw(uint32_t vertices, uint32_t instances, uint32_t first_vertex,
                       uint32_t first_instance) {
	const vk::DrawIndexedIndirectCommand draw {vertices, instances, first_vertex, 0,
	                                           first_instance};
	Drawn(false, {&draw, 1});
}

void ValueReader::drawIndexed(uint32_t indices, uint32_t instances, uint32_t first_index,
                              int32_t vertex_offset, uint32_t first_instance) {
	const vk::DrawIndexedIndirectCommand draw {indices, instances, first_index, vertex_offset,
	                                           first_instance};
	Drawn(true, {&draw, 1});
}

void ValueReader::drawIndexedRanges(uint32_t count, const vk::DrawIndexedIndirectCommand* draws) {
	Drawn(true, {draws, count});
}

namespace {

// `size` 0: the end of the range is not part of the binding (an index buffer).
Difference CompareBuffers(const PlaceFinder& places, vk::Buffer a, uint64_t a_offset, vk::Buffer b,
                          uint64_t b_offset, uint64_t size, Difference elsewhere) {
	if (a == b && a_offset == b_offset) {
		return Difference::None;
	}
	const auto one = places.Find(a, a_offset, size);
	const auto two = places.Find(b, b_offset, size);
	if (one.guest != 0 && one.guest == two.guest) {
		return Difference::None;
	}
	if (size == 0 || size == VK_WHOLE_SIZE || one.bytes == nullptr || two.bytes == nullptr ||
	    (one.guest != 0 && two.guest != 0)) {
		return elsewhere;
	}
	return std::memcmp(one.bytes, two.bytes, size) == 0 ? Difference::None : Difference::Contents;
}

Comparison CompareDescriptors(const DrawValues& recorded, const DrawValues& block,
                              const PlaceFinder& places) {
	const auto key = [](const DescriptorValue& v) { return std::pair {v.binding, v.element}; };
	auto       a   = recorded.descriptors.begin();
	auto       b   = block.descriptors.begin();
	while (a != recorded.descriptors.end() || b != block.descriptors.end()) {
		const bool a_only =
		    b == block.descriptors.end() || (a != recorded.descriptors.end() && key(*a) < key(*b));
		const bool b_only = !a_only && (a == recorded.descriptors.end() || key(*b) < key(*a));
		if (a_only || b_only) {
			const auto& one = a_only ? *a : *b;
			// Left from a draw with another layout: whether this one reads it is not known here.
			if (!one.older) {
				return {Difference::MissingBinding, one.binding};
			}
			a_only ? ++a : ++b;
			continue;
		}
		if (a->type != b->type || a->is_image != b->is_image) {
			return {Difference::Descriptor, a->binding};
		}
		if (a->is_image) {
			if (std::memcmp(&a->info, &b->info, sizeof(a->info)) != 0) {
				return {Difference::Descriptor, a->binding};
			}
		} else {
			vk::DescriptorBufferInfo one;
			vk::DescriptorBufferInfo two;
			std::memcpy(static_cast<void*>(&one), &a->info, sizeof(one));
			std::memcpy(static_cast<void*>(&two), &b->info, sizeof(two));
			const auto difference =
			    one.range != two.range
			        ? Difference::Descriptor
			        : CompareBuffers(places, one.buffer, one.offset, two.buffer, two.offset,
			                         one.range, Difference::Descriptor);
			if (difference != Difference::None) {
				return {difference, a->binding};
			}
		}
		++a;
		++b;
	}
	return {};
}

Comparison CompareGeometry(const DrawValues& recorded, const DrawValues& block,
                           const PlaceFinder& places) {
	// The recorded side may hold bindings of earlier draws beyond the ones this draw has.
	if (recorded.vertex_buffers.size() < block.vertex_buffers.size()) {
		return {Difference::VertexBuffer, static_cast<uint32_t>(recorded.vertex_buffers.size())};
	}
	for (uint32_t i = 0; i < block.vertex_buffers.size(); i++) {
		const auto& a = recorded.vertex_buffers[i];
		const auto& b = block.vertex_buffers[i];
		if (a.size != b.size) {
			return {Difference::VertexBuffer, i};
		}
		if (a.size == 0) {
			continue; // nothing is read
		}
		if (const auto difference = CompareBuffers(places, a.buffer, a.offset, b.buffer, b.offset,
		                                           a.size, Difference::VertexBuffer);
		    difference != Difference::None) {
			return {difference, i};
		}
	}
	if (block.indexed) {
		const auto& a = recorded.index_buffer;
		const auto& b = block.index_buffer;
		if (a.type != b.type || CompareBuffers(places, a.buffer, a.offset, b.buffer, b.offset, 0,
		                                       Difference::IndexBuffer) != Difference::None) {
			return {Difference::IndexBuffer, 0};
		}
	}
	return {};
}

} // namespace

Comparison Compare(const DrawValues& recorded, const DrawValues& block, const PlaceFinder& places) {
	if (recorded.pipeline != block.pipeline) {
		return {Difference::Pipeline, 0};
	}
	for (uint32_t i = 0; i < static_cast<uint32_t>(StatePart::Count); i++) {
		const auto part        = static_cast<StatePart>(i);
		const bool in_recorded = recorded.state.Has(part) && recorded.state.Uses(part);
		const bool in_block    = block.state.Has(part) && block.state.Uses(part);
		// Not every pipeline has these; the recorded side may keep them from an earlier draw.
		const bool may_be_left = part == StatePart::ColorWrite || part == StatePart::ShadingRate;
		if (in_block ? !in_recorded ||
		                   !std::ranges::equal(recorded.state.Bytes(part), block.state.Bytes(part))
		             : in_recorded && !may_be_left) {
			return {Difference::State, i};
		}
	}
	if (recorded.indexed != block.indexed || recorded.draws != block.draws) {
		return {Difference::Draws, 0};
	}
	if (const auto geometry = CompareGeometry(recorded, block, places);
	    geometry.difference != Difference::None) {
		return geometry;
	}
	if (const auto descriptors = CompareDescriptors(recorded, block, places);
	    descriptors.difference != Difference::None) {
		return descriptors;
	}
	const auto now    = std::span(block.push).first(block.push_bytes);
	const auto pushed = std::ranges::mismatch(std::span(recorded.push).first(recorded.push_bytes), now);
	const auto same   = static_cast<uint32_t>(pushed.in2 - now.begin());
	return same == block.push_bytes ? Comparison {} : Comparison {Difference::PushConstants, same};
}

} // namespace Libs::Graphics::DrawBlock
