#include "graphics/host_gpu/renderer/coarseShading.h"

#include "common/liveSwitch.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"

#include <atomic>
#include <cstdlib>

namespace Libs::Graphics::CoarseShading {

// The scene's transparent layers write its colour and at most one more target.
constexpr uint32_t MaxTargets = 2;

static Live::Switch g_transparents("KYTY_COARSE_TRANSPARENTS", Live::ParseDefaultOff);

static std::atomic<uint64_t> g_added_surface {0};

bool Requested() {
	const char* const value = std::getenv("KYTY_COARSE_TRANSPARENTS");
	return value != nullptr && value[0] != '\0';
}

bool IsCostlySurface(uint64_t pixel_shader_hash) {
	return pixel_shader_hash == 0x7ff67fdbf6604603u ||
	       (pixel_shader_hash != 0 &&
	        pixel_shader_hash == g_added_surface.load(std::memory_order_relaxed));
}

void AddCostlySurface(uint64_t pixel_shader_hash) {
	g_added_surface.store(pixel_shader_hash, std::memory_order_relaxed);
}

bool PipelineTakesRate(const GraphicContext& graphics, bool blends, bool costly_surface,
                       uint32_t color_count, bool with_depth) {
	return graphics.fragment_shading_rate_enabled && (blends || costly_surface) && color_count != 0 &&
	       color_count <= MaxTargets && with_depth;
}

vk::Extent2D DrawRate(const RenderDepthInfo& depth, bool costly_surface) {
	const bool coarse = costly_surface || !depth.depth_write_enable;
	return g_transparents.On() && coarse ? vk::Extent2D {2, 2} : vk::Extent2D {1, 1};
}

} // namespace Libs::Graphics::CoarseShading
