#include "graphics/host_gpu/renderer/coarseShading.h"

#include "common/liveSwitch.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/presentation/window/windowPixels.h"

#include <atomic>
#include <cstdlib>

namespace Libs::Graphics::CoarseShading {

// The scene's transparent layers write its colour and at most one more target.
constexpr uint32_t MaxTargets = 2;

static Live::Switch g_transparents("KYTY_COARSE_TRANSPARENTS", Live::ParseDefaultOff);
static Live::Switch g_output("KYTY_COARSE_OUTPUT", Live::ParseDefaultOff);

static std::atomic<uint64_t> g_added_surface {0};
static std::atomic<uint64_t> g_added_output {0};

static bool IsSet(const char* name) {
	const char* const value = std::getenv(name);
	return value != nullptr && value[0] != '\0';
}

bool Requested() {
	return IsSet(g_transparents.Name()) || IsSet(g_output.Name());
}

Kind KindOf(uint64_t pixel_shader_hash) {
	if (pixel_shader_hash == 0) {
		return Kind::Other;
	}
	if (pixel_shader_hash == 0x7ff67fdbf6604603u ||
	    pixel_shader_hash == g_added_surface.load(std::memory_order_relaxed)) {
		return Kind::CostlySurface;
	}
	if (pixel_shader_hash == 0x2c3545445213721eu ||
	    pixel_shader_hash == g_added_output.load(std::memory_order_relaxed)) {
		return Kind::OutputPass;
	}
	return Kind::Other;
}

void AddShader(uint64_t pixel_shader_hash, Kind kind) {
	(kind == Kind::OutputPass ? g_added_output : g_added_surface)
	    .store(pixel_shader_hash, std::memory_order_relaxed);
}

bool PipelineTakesRate(const GraphicContext& graphics, Kind kind, bool blends, uint32_t color_count,
                       bool with_depth) {
	if (!graphics.fragment_shading_rate_enabled || color_count == 0 || color_count > MaxTargets) {
		return false;
	}
	return kind == Kind::OutputPass || (with_depth && (blends || kind == Kind::CostlySurface));
}

// The window shows the picture whole, so its smaller side decides.
static bool WindowShowsHalf(vk::Extent2D picture) {
	const auto window = WindowPixels::Get();
	return window.width != 0 && window.height != 0 &&
	       (window.width * 2u <= picture.width || window.height * 2u <= picture.height);
}

vk::Extent2D DrawRate(const RenderDepthInfo& depth, Kind kind, vk::Extent2D target) {
	const bool coarse = kind == Kind::OutputPass
	                        ? g_output.On() && WindowShowsHalf(target)
	                        : g_transparents.On() &&
	                              (kind == Kind::CostlySurface || !depth.depth_write_enable);
	return coarse ? vk::Extent2D {2, 2} : vk::Extent2D {1, 1};
}

} // namespace Libs::Graphics::CoarseShading
