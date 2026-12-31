#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CONTACTSHADOWS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CONTACTSHADOWS_H_

#include <atomic>
#include <cstdint>

namespace Libs::Graphics {

// Astro Bot's sun shadows of small things near the camera, marched through the depth buffer by one compute
// shader. Left out, its image holds the 1.0 the shader writes where there is no shadow, for the light passes
// and for the shader's own next frame.
class ContactShadows {
public:
	static constexpr uint64_t ShaderHash = 0xcae1421118b2e920;

	ContactShadows() = delete;

	// Any thread; from the next such pass on.
	static void               Draw(bool on) { s_drawn.store(on, std::memory_order_relaxed); }
	[[nodiscard]] static bool LeavesOut(uint64_t compute_shader_hash) {
		return compute_shader_hash == ShaderHash && !s_drawn.load(std::memory_order_relaxed);
	}

private:
	inline static constinit std::atomic<bool> s_drawn {true};
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CONTACTSHADOWS_H_
