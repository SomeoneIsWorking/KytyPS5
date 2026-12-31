#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWDYNAMICSTATE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWDYNAMICSTATE_H_

// The dynamic state of a draw from its registers and targets.

#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

namespace Libs::Graphics {

namespace DrawPrep {
struct DynamicViewportPlan;
} // namespace DrawPrep
struct RenderDepthInfo;

struct DrawStateInputs {
	const HW::Context&             registers;
	const HW::UserConfig&          user_config;
	const GraphicContext&          graphics;
	const ShaderVertexInputInfo&   vertex_info; // the last vertex stage
	const RenderDepthInfo&         depth;       // its image is not read
	const RenderState&             rendering;
	const PipelineCache::Pipeline& pipeline;
	vk::ImageAspectFlags           feedback {};
	// The viewports and unclamped scissors of the draw's binding plan, or null.
	const DrawPrep::DynamicViewportPlan* planned = nullptr;
};
struct DynamicStateCounts {
	uint64_t recorded = 0;
	uint64_t avoided  = 0;
};

// KYTY_DYNAMIC_STATE_SHADOW.
[[nodiscard]] bool DynamicStateShadowEnabled();

// Records the state into `sink` (a CommandSink, or DrawBlock::StateValues), without the parts that
// `shadow` shows in effect when it `holds`: the commands go to the command buffer it was recorded
// into, with the same pipeline bound. Any thread, with a shadow of its own.
template <typename Sink>
DynamicStateCounts RecordDrawState(const DrawStateInputs& inputs, Sink& sink, bool holds,
                                   GraphicsDynamicStateShadow& shadow);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWDYNAMICSTATE_H_
