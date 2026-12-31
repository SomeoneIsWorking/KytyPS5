#include "graphics/host_gpu/renderer/drawDynamicState.h"

#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/coarseShading.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/drawBlock/drawValues.h"
#include "graphics/host_gpu/renderer/drawPrep/bindingPlan.h"
#include "graphics/host_gpu/renderer/drawPrep/ownedCounters.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

bool DynamicStateShadowEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto                  enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const auto* value = std::getenv("KYTY_DYNAMIC_STATE_SHADOW");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

namespace {

std::atomic_bool g_line_width_logged {false};

float ConvertPolygonOffsetConstantFactor(float guest_factor, const HW::PolyOffset& offset,
                                         vk::Format host_depth_format) {
	if (offset.db_is_float_fmt) {
		return guest_factor;
	}

	int host_depth_bits = 0;
	switch (host_depth_format) {
		case vk::Format::eD16Unorm:
		case vk::Format::eD16UnormS8Uint: host_depth_bits = 16; break;
		case vk::Format::eD24UnormS8Uint: host_depth_bits = 24; break;
		default:
			// A fixed-point guest bias cannot be represented exactly by a floating-point host
			// attachment without VK_EXT_depth_bias_control.
			return guest_factor;
	}
	return std::ldexp(guest_factor, host_depth_bits + offset.neg_num_db_bits);
}

// Records one dynamic-state group unless the shadow proves the command buffer already holds
// exactly these values (see GraphicsDynamicStateShadow for when that holds).
class DynamicStateRecorder {
public:
	DynamicStateRecorder(GraphicsDynamicStateShadow& shadow, bool holds, DynamicStateCounts& counts)
	    : m_counts(counts), m_reuse(holds && shadow.valid && DynamicStateShadowEnabled()) {
		if (!m_reuse) {
			const auto command = shadow.command;
			shadow             = {};
			shadow.command     = command;
		}
		shadow.valid = DynamicStateShadowEnabled();
	}
	DynamicStateRecorder(const DynamicStateRecorder&)            = delete;
	DynamicStateRecorder& operator=(const DynamicStateRecorder&) = delete;

	// Whether the group must be recorded; `current` is the shadow's value for the group and
	// `valid` whether the shadow holds it at all. Stores the new value when recording. Values
	// are compared bitwise (types without padding), so a skipped command would have set
	// bit-identical state.
	template <typename T>
	bool Update(T& current, const T& value, bool valid = true) {
		static_assert(std::is_trivially_copyable_v<T>);
		if (m_reuse && valid && std::memcmp(&current, &value, sizeof(T)) == 0) {
			++m_counts.avoided;
			return false;
		}
		current = value;
		++m_counts.recorded;
		return true;
	}
	[[nodiscard]] bool Reuse() const { return m_reuse; }
	void               Emitted(uint64_t count) { m_counts.recorded += count; }
	void               Avoided(uint64_t count) { m_counts.avoided += count; }

private:
	DynamicStateCounts& m_counts;
	bool                m_reuse = false;
};

// RecordDrawState's viewport for slot `i`, before an empty slot's width is made positive.
vk::Viewport MakeDynamicViewport(const HW::Context& ctx, const vk::PhysicalDeviceLimits& limits,
                                 uint32_t i) {
	const auto&  guest = ctx.GetScreenViewport().viewports[i];
	vk::Viewport viewport {};
	if (ctx.GetClipControl().clip_disable) {
		viewport.width  = static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u));
		viewport.height = static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u));
	} else {
		viewport.x      = guest.xoffset - guest.xscale;
		viewport.y      = guest.yoffset - guest.yscale;
		viewport.width  = guest.xscale * 2.0f;
		viewport.height = guest.yscale * 2.0f;
	}
	viewport.minDepth = guest.zoffset - (ctx.GetClipControl().dx_clip_space ? 0.0f : guest.zscale);
	viewport.maxDepth = guest.zscale + guest.zoffset;
	return viewport;
}

} // namespace

bool DrawPrep::PlanDynamicViewports(const HW::Context& ctx, const vk::PhysicalDeviceLimits& limits,
                                    bool indexed_viewports, DynamicViewportPlan& plan) {
	constexpr uint32_t viewport_slots = std::size(HW::ScreenViewport {}.viewports);
	static_assert(viewport_slots <= DynamicViewportPlan::MaxViewports);
	plan.valid      = false;
	plan.count      = indexed_viewports ? viewport_slots : 1;
	plan.empty_mask = 0;
	for (uint32_t i = 0; i < plan.count; i++) {
		auto& viewport = plan.viewports[i];
		viewport       = MakeDynamicViewport(ctx, limits, i);
		if (!calc_scissor_unclamped(ctx.GetScreenViewport(), ctx.GetScanModeControl(), i,
		                            plan.scissors[i])) {
			return false;
		}
		if (viewport.width == 0.0f) {
			viewport.width = 1.0f;
			plan.empty_mask |= 1u << i;
		}
	}
	plan.valid = true;
	return true;
}

template <typename Sink>
DynamicStateCounts RecordDrawState(const DrawStateInputs& inputs, Sink& vk_buffer, bool holds,
                                   GraphicsDynamicStateShadow& shadow) {
	KYTY_PROFILER_FUNCTION();
	DynamicStateCounts   counts;
	DynamicStateRecorder recorder(shadow, holds, counts);

	const auto&        ctx       = inputs.registers;
	const auto&        depth     = inputs.depth;
	const auto&        rendering = inputs.rendering;
	const auto*        planned   = inputs.planned;
	const auto&        vp        = ctx.GetScreenViewport();
	const vk::Extent2D framebuffer_extent {rendering.width, rendering.height};
	constexpr uint32_t viewport_slots = std::size(HW::ScreenViewport {}.viewports);
	std::array<vk::Viewport, viewport_slots> viewports {};
	std::array<vk::Rect2D, viewport_slots>   scissors {};
	const auto                               scissor_rect = [](const ScissorRect& final_scissor) {
		return vk::Rect2D {{final_scissor.left, final_scissor.top},
		                   {static_cast<uint32_t>(final_scissor.right - final_scissor.left),
		                    static_cast<uint32_t>(final_scissor.bottom - final_scissor.top)}};
	};
	const bool verify         = planned != nullptr && DrawPrep::BindingsVerifyMode() != 0;
	uint32_t   viewport_count = 0;
	if (planned != nullptr && !verify) {
		viewport_count = planned->count;
		for (uint32_t i = 0; i < viewport_count; i++) {
			viewports[i] = planned->viewports[i];
			scissors[i]  = scissor_rect(clamp_scissor(planned->scissors[i], framebuffer_extent));
			if ((planned->empty_mask & (1u << i)) != 0) {
				scissors[i].extent = vk::Extent2D {0, 0};
			}
		}
		OwnedCounters::Add(DrawPrep::GetBindingTotals().viewports_used, 1);
		Profiler::CountFrameEvent(Profiler::FrameEvent::DrawPrepBindingViewportsUsed);
	} else {
		const auto& outputs = inputs.vertex_info.stage.program->info.outputs;
		const bool  indexed_viewports =
		    std::any_of(outputs.begin(), outputs.end(), [](const auto& output) {
			    return output.kind == ShaderRecompiler::IR::StageOutputKind::ViewportIndex;
		    });
		viewport_count     = indexed_viewports ? viewport_slots : 1;
		const auto& limits = inputs.graphics.GetPhysicalDeviceProperties().limits;
		for (uint32_t i = 0; i < viewport_count; i++) {
			auto& viewport = viewports[i];
			viewport       = MakeDynamicViewport(ctx, limits, i);

			const auto final_scissor =
			    calc_final_scissor(vp, ctx.GetScanModeControl(), framebuffer_extent, i);
			auto& scissor = scissors[i];
			scissor       = scissor_rect(final_scissor);
			if (viewport.width == 0.0f) {
				// Keep empty slots at their guest index; Vulkan requires a positive viewport width.
				viewport.width = 1.0f;
				scissor.extent = vk::Extent2D {0, 0};
			}
		}
		if (verify) {
			DrawPrep::CountBindingVerifyCheck();
			bool same = planned->count == viewport_count;
			for (uint32_t i = 0; same && i < viewport_count; i++) {
				auto scissor =
				    scissor_rect(clamp_scissor(planned->scissors[i], framebuffer_extent));
				if ((planned->empty_mask & (1u << i)) != 0) {
					scissor.extent = vk::Extent2D {0, 0};
				}
				same =
				    std::memcmp(&planned->viewports[i], &viewports[i], sizeof(vk::Viewport)) == 0 &&
				    std::memcmp(&scissor, &scissors[i], sizeof(vk::Rect2D)) == 0;
			}
			if (!same) {
				DrawPrep::ReportBindingMismatch("dynamic viewports", viewport_count);
			}
		}
	}
	static_assert(viewport_slots <= GraphicsDynamicStateShadow::MaxViewports);
	// Bitwise comparisons: a skipped command must leave bit-identical state.
	const bool same_count = recorder.Reuse() && shadow.viewport_count == viewport_count;
	if (same_count && std::memcmp(shadow.viewports.data(), viewports.data(),
	                              sizeof(vk::Viewport) * viewport_count) == 0) {
		recorder.Avoided(1);
	} else {
		vk_buffer.setViewportWithCount(viewport_count, viewports.data());
		std::copy_n(viewports.begin(), viewport_count, shadow.viewports.begin());
		recorder.Emitted(1);
	}
	if (same_count && std::memcmp(shadow.scissors.data(), scissors.data(),
	                              sizeof(vk::Rect2D) * viewport_count) == 0) {
		recorder.Avoided(1);
	} else {
		vk_buffer.setScissorWithCount(viewport_count, scissors.data());
		std::copy_n(scissors.begin(), viewport_count, shadow.scissors.begin());
		recorder.Emitted(1);
	}
	shadow.viewport_count = viewport_count;

	float line_width = ctx.GetLineWidth();
	if (line_width != 1.0f) {
		if (!g_line_width_logged.exchange(true, std::memory_order_relaxed)) {
			LOGF("Render: temporary: clamping Vulkan line width %f to 1.0 because wideLines is "
			     "not enabled\n",
			     line_width);
		}
		line_width = 1.0f;
	}
	if (recorder.Update(shadow.line_width, line_width)) {
		vk_buffer.setLineWidth(line_width);
	}
	const auto&      blend = ctx.GetBlendColor();
	const std::array blend_constants {blend.red, blend.green, blend.blue, blend.alpha};
	if (recorder.Update(shadow.blend_constants, blend_constants)) {
		vk_buffer.setBlendConstants(blend_constants.data());
	}
	const vk::Bool32 depth_test_enable  = depth.depth_test_enable ? VK_TRUE : VK_FALSE;
	const vk::Bool32 depth_write_enable = depth.depth_write_enable ? VK_TRUE : VK_FALSE;
	if (recorder.Update(shadow.depth_test_enable, depth_test_enable)) {
		vk_buffer.setDepthTestEnable(depth_test_enable);
	}
	if (recorder.Update(shadow.depth_write_enable, depth_write_enable)) {
		vk_buffer.setDepthWriteEnable(depth_write_enable);
	}
	if (recorder.Update(shadow.depth_compare_op, depth.depth_compare_op)) {
		vk_buffer.setDepthCompareOp(depth.depth_compare_op);
	}

	const auto&      mode              = ctx.GetModeControl();
	const auto&      poly_offset       = ctx.GetPolyOffset();
	const bool       use_front         = mode.poly_offset_front_enable && !mode.cull_front;
	const bool       use_back          = mode.poly_offset_back_enable && !mode.cull_back;
	const bool       depth_bias_enable = use_front || use_back;
	const vk::Bool32 depth_bias_flag   = depth_bias_enable ? VK_TRUE : VK_FALSE;
	if (recorder.Update(shadow.depth_bias_enable, depth_bias_flag)) {
		vk_buffer.setDepthBiasEnable(depth_bias_flag);
	}
	if (depth_bias_enable) {
		// Vulkan has one bias for both faces. Prefer a visible front face when both are enabled.
		const float guest_constant_factor =
		    use_front ? poly_offset.front_offset : poly_offset.back_offset;
		const float constant_factor = ConvertPolygonOffsetConstantFactor(
		    guest_constant_factor, poly_offset, depth.desc.view_info.format);
		const float slope_factor =
		    (use_front ? poly_offset.front_scale : poly_offset.back_scale) / 16.0f;
		const std::array<float, 3> bias {constant_factor, poly_offset.clamp, slope_factor};
		if (recorder.Update(shadow.depth_bias, bias, shadow.depth_bias_valid)) {
			vk_buffer.setDepthBias(constant_factor, poly_offset.clamp, slope_factor);
			shadow.depth_bias_valid = true;
		}
	}

	const vk::Bool32 stencil_test_enable = depth.stencil_test_enable ? VK_TRUE : VK_FALSE;
	if (recorder.Update(shadow.stencil_test_enable, stencil_test_enable)) {
		vk_buffer.setStencilTestEnable(stencil_test_enable);
	}
	if (depth.stencil_test_enable) {
		const auto set_stencil = [&](vk::StencilFaceFlagBits   face,
		                             const vk::StencilOpState& state) {
			vk_buffer.setStencilOp(face, state.failOp, state.passOp, state.depthFailOp,
			                       state.compareOp);
			vk_buffer.setStencilCompareMask(face, state.compareMask);
			vk_buffer.setStencilWriteMask(face, state.writeMask);
			vk_buffer.setStencilReference(face, state.reference);
		};
		// Each face is recorded as its group of four commands.
		const bool valid = shadow.stencil_valid;
		if (recorder.Update(shadow.stencil_front, depth.stencil_front, valid)) {
			set_stencil(vk::StencilFaceFlagBits::eFront, depth.stencil_front);
		}
		if (recorder.Update(shadow.stencil_back, depth.stencil_back, valid)) {
			set_stencil(vk::StencilFaceFlagBits::eBack, depth.stencil_back);
		}
		shadow.stencil_valid = true;
	}

	if (PipelineDynamicRasterStateEnabled()) {
		// Formerly pipeline-key fields (PipelineCache::GetGraphicsPipeline), from the same
		// registers: rect lists are drawn without culling.
		const bool        rect_list = Prospero::IsRectList(inputs.user_config.GetPrimType());
		vk::CullModeFlags cull_mode = vk::CullModeFlagBits::eNone;
		if (!rect_list && mode.cull_back) {
			cull_mode |= vk::CullModeFlagBits::eBack;
		}
		if (!rect_list && mode.cull_front) {
			cull_mode |= vk::CullModeFlagBits::eFront;
		}
		if (recorder.Update(shadow.cull_mode, cull_mode)) {
			vk_buffer.setCullMode(cull_mode);
		}
		const auto front_face =
		    mode.face ? vk::FrontFace::eClockwise : vk::FrontFace::eCounterClockwise;
		if (recorder.Update(shadow.front_face, front_face)) {
			vk_buffer.setFrontFace(front_face);
		}
#if !defined(__APPLE__)
		const vk::Bool32 bounds_test = depth.depth_bounds_test_enable ? VK_TRUE : VK_FALSE;
		if (recorder.Update(shadow.depth_bounds_test_enable, bounds_test)) {
			vk_buffer.setDepthBoundsTestEnable(bounds_test);
		}
		if (depth.depth_bounds_test_enable) {
			const std::array<float, 2> bounds {depth.depth_min_bounds, depth.depth_max_bounds};
			if (recorder.Update(shadow.depth_bounds, bounds, shadow.depth_bounds_valid)) {
				vk_buffer.setDepthBounds(bounds[0], bounds[1]);
				shadow.depth_bounds_valid = true;
			}
		}
#endif
	}

	// Without VK_EXT_color_write_enable (MoltenVK, older drivers) the pipeline is created without
	// the eColorWriteEnableEXT dynamic state and relies on the static colorWriteMask instead; an
	// attachment without an image view discards its writes.
	if (inputs.graphics.color_write_enable_enabled && rendering.num_color_attachments != 0) {
		std::array<vk::Bool32, RENDER_COLOR_ATTACHMENTS_MAX> enable {};
		for (uint32_t slot = 0; slot < rendering.num_color_attachments; slot++) {
			enable[slot] = rendering.color_attachments[slot].image_view != nullptr;
		}
		const bool same = recorder.Reuse() && shadow.color_write_valid &&
		                  shadow.color_write_count == rendering.num_color_attachments &&
		                  std::memcmp(shadow.color_write.data(), enable.data(),
		                              sizeof(vk::Bool32) * rendering.num_color_attachments) == 0;
		if (same) {
			recorder.Avoided(1);
		} else {
			vk_buffer.setColorWriteEnableEXT(rendering.num_color_attachments, enable.data());
			shadow.color_write       = enable;
			shadow.color_write_count = rendering.num_color_attachments;
			shadow.color_write_valid = true;
			recorder.Emitted(1);
		}
	}
	if (inputs.graphics.attachment_feedback_loop_enabled) {
		// Declared dynamic by every renderer pipeline.
		if (recorder.Update(shadow.feedback, inputs.feedback, shadow.feedback_valid)) {
			vk_buffer.setAttachmentFeedbackLoopEnableEXT(inputs.feedback);
			shadow.feedback_valid = true;
		}
	}
	if (inputs.pipeline.takes_shading_rate) {
		const auto rate = CoarseShading::DrawRate(depth, inputs.pipeline.costly_surface);
		if (recorder.Update(shadow.shading_rate, rate)) {
			vk_buffer.setFragmentShadingRateKHR(rate);
		}
	}
	return counts;
}

template DynamicStateCounts RecordDrawState(const DrawStateInputs&, const CommandSink&, bool,
                                            GraphicsDynamicStateShadow&);
template DynamicStateCounts RecordDrawState(const DrawStateInputs&, DrawBlock::StateValues&, bool,
                                            GraphicsDynamicStateShadow&);

} // namespace Libs::Graphics
