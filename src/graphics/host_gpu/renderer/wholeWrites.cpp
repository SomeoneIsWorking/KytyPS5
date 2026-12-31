#include "graphics/host_gpu/renderer/wholeWrites.h"

#include "common/liveSwitch.h"

#include <atomic>

namespace Libs::Graphics {

namespace {

struct Shader {
	uint64_t hash   = 0;
	uint32_t texels = 0; // a side of the square one workgroup writes
};

// Astro Bot's: sharpening after the temporal upscale, the bloom's first step and its smaller ones.
constexpr std::array Known {Shader {0x28fa3fb19df0370d, 16}, Shader {0x0078153a1c1fb171, 8},
                            Shader {0xd628f0b7b6613891, 8}};

Live::Switch g_skip_loads("KYTY_SKIP_OVERWRITTEN_LOADS", Live::ParseDefaultOn);

std::atomic<uint64_t> g_added_hash {0};
std::atomic<uint32_t> g_added_texels {0};

uint32_t TexelsOf(uint64_t hash) {
	for (const auto& shader: Known) {
		if (shader.hash == hash) {
			return shader.texels;
		}
	}
	return hash == g_added_hash.load(std::memory_order_acquire)
	           ? g_added_texels.load(std::memory_order_relaxed)
			   : 0;
}

} // namespace

bool WholeWrites::Covers(uint64_t compute_shader_hash, const std::array<uint32_t, 3>& groups,
                         vk::Extent2D image) {
	const uint64_t texels = compute_shader_hash != 0 ? TexelsOf(compute_shader_hash) : 0;
	return texels != 0 && g_skip_loads.On() && groups[2] == 1 &&
	       groups[0] * texels >= image.width && groups[1] * texels >= image.height;
}

void WholeWrites::AddShader(uint64_t compute_shader_hash, uint32_t texels) {
	g_added_texels.store(texels, std::memory_order_relaxed);
	g_added_hash.store(compute_shader_hash, std::memory_order_release);
}

} // namespace Libs::Graphics
