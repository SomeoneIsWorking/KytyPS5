#include "graphics/host_gpu/renderer/coarseShading.h"

#include "common/liveSwitch.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"

#include <cstdlib>

namespace Libs::Graphics::CoarseShading {

// The scene's transparent layers write its colour and at most one more target.
constexpr uint32_t MaxTargets = 2;

static Live::Switch g_transparents("KYTY_COARSE_TRANSPARENTS", Live::ParseDefaultOff);

bool Requested() {
	const char* const value = std::getenv("KYTY_COARSE_TRANSPARENTS");
	return value != nullptr && value[0] != '\0';
}

bool PipelineTakesRate(const GraphicContext& graphics, bool blends, uint32_t color_count,
                       bool with_depth) {
	return graphics.fragment_shading_rate_enabled && blends && color_count != 0 &&
	       color_count <= MaxTargets && with_depth;
}

vk::Extent2D DrawRate(const RenderDepthInfo& depth) {
	return g_transparents.On() && !depth.depth_write_enable ? vk::Extent2D {2, 2}
	                                                        : vk::Extent2D {1, 1};
}

} // namespace Libs::Graphics::CoarseShading
