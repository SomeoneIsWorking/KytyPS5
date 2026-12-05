#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_

#include <cstdint>
#include <vulkan/vulkan_core.h>

// The Vulkan device functions AMD FSR's backend gets (its vkDeviceProcAddr): Kyty's dispatcher with
// these changes, so that FSR runs on more than AMD's driver and its failures are logged.
//  - A KHR name the device has only as core Vulkan 1.1+ (FSR calls vkGetBufferMemoryRequirements2KHR
//    unchecked) is answered with the core function.
//  - Graphics pipelines with line width 0 (valid only with wideLines) get width 1.
//  - Descriptor pools are made at sizes that cover FSR's use instead of the 8,192,000 descriptors of
//    each type it asks for (over 1 GB of video memory per context on RADV; Intel's driver refuses it).
//  - Live descriptor sets are counted; a failed allocation is counted too, as a context missing a set
//    hangs the GPU in its dispatches (FrameGeneration turns off on it).
//  - Every other failing VkResult call is logged.
namespace Libs::Graphics::Ffx {

class DeviceFunctions {
public:
	DeviceFunctions() = delete;

	static PFN_vkGetDeviceProcAddr ProcAddr();
	// Descriptor sets FSR holds now (allocated and neither freed nor in a destroyed pool).
	[[nodiscard]] static uint32_t  SetsLive();
	[[nodiscard]] static uint32_t  LargestLayout();
	// Failed descriptor set allocations since the process started.
	[[nodiscard]] static uint32_t DescriptorFailures();
};

} // namespace Libs::Graphics::Ffx

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_
