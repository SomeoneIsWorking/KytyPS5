#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICE_H_

#include "graphics/host_gpu/renderer/frameGen.h"

#include <cstddef>
#include <cstdint>
#include <vulkan/vulkan_core.h>

#if KYTY_FFX
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <vk/ffx_api_vk.h>
#endif

// Kyty's device as AMD FSR 3.1 (3rdparty/FidelityFX-SDK, KYTY_FFX) sees it: what the device enabled
// (FSR's backend picks its shader variants from it), the FFX Vulkan backend description, and the
// images FSR reads, made on the same device.
namespace Libs::Graphics::Ffx {

class Device {
public:
	Device() = delete;

	// Whether an FSR effect is on: upscaling (Config::GetFsrOptions) or frame generation (FrameGenSwitch).
	[[nodiscard]] static bool InUse();

	// Right after vkCreateDevice, then once the device is ready.
	static void OnDeviceCreated(VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info);
	static void OnDeviceReady(VkPhysicalDevice physical_device, VkDevice device);
	[[nodiscard]] static VkDevice         Handle();
	[[nodiscard]] static VkPhysicalDevice PhysicalHandle();
	[[nodiscard]] static size_t           EnabledExtensionCount();

	// Device-local memory this process uses and the driver's budget for it (VK_EXT_memory_budget).
	static void VideoMemory(uint64_t& used, uint64_t& budget);

	static void Barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
	                    VkImageLayout to, VkAccessFlags source_access, VkAccessFlags destination_access);
	// A device-local 2D image with transfer and sampled usage.
	static bool CreateImage(VkFormat format, uint32_t width, uint32_t height, VkImage& image, VkDeviceMemory& memory);

	// Depth FSR can read through a copy: D32_SFLOAT or D32_SFLOAT_S8_UINT (FSR's views are D32_SFLOAT
	// only, and the game's depth has stencil).
	[[nodiscard]] static bool DepthSupported(VkFormat format);
	// The depth aspect of `depth` (in depth.layout, left in it) into the R32_SFLOAT `image` (left in
	// SHADER_READ_ONLY_OPTIMAL) through a staging buffer (a depth-to-colour image copy needs
	// VK_KHR_maintenance8). Render thread: the buffer is reused by every command buffer it records.
	static bool CopyDepth(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, VkImage image, uint32_t width,
	                      uint32_t height);
};

#if KYTY_FFX
// The backend description for an FFX context: Kyty's device, its enabled extensions and features, and
// DeviceFunctions. `backend.header` heads the chain; the object stays put while the chain is used.
struct Backend {
	ffxCreateBackendVKEnabledDeviceDesc enabled {};
	ffxCreateBackendVKDesc              backend {};
	Backend();
	Backend(const Backend&)            = delete;
	Backend& operator=(const Backend&) = delete;
};

FfxApiResource Resource(VkImage image, uint32_t format, uint32_t width, uint32_t height, uint32_t usage,
                        uint32_t state);
// FSR runtime messages, logged.
void Message(uint32_t type, const wchar_t* message);
#endif

} // namespace Libs::Graphics::Ffx

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICE_H_
