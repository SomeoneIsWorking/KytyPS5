#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_

#include <cstdint>
#include <vulkan/vulkan_core.h>

// The Vulkan device functions AMD FSR's backend gets (its vkDeviceProcAddr): Kyty's dispatcher with
// these changes, so that FSR runs on more than AMD's driver and its failures are logged.
//  - A KHR name the device has only as core Vulkan 1.1+ (FSR calls vkGetBufferMemoryRequirements2KHR
//    unchecked) is answered with the core function.
//  - Graphics pipelines with line width 0 (valid only with wideLines) get width 1.
//  - A refused descriptor pool (FSR asks for 8,192,000 descriptors of each type; Intel's driver
//    refuses) is asked for again smaller, at sizes that still cover FSR's use.
//  - Descriptor sets are counted; a failed allocation is counted too, as a context missing a set
//    hangs the GPU in its dispatches (FrameGeneration turns off on it).
//  - Every other failing VkResult call is logged.
namespace Libs::Graphics::Ffx {

class DeviceFunctions {
public:
	DeviceFunctions() = delete;

	static PFN_vkGetDeviceProcAddr ProcAddr();
	[[nodiscard]] static uint32_t  SetsAllocated();
	[[nodiscard]] static uint32_t  LargestLayout();
	// Failed descriptor set allocations since the process started.
	[[nodiscard]] static uint32_t DescriptorFailures();
};

} // namespace Libs::Graphics::Ffx

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FFXDEVICEFUNCTIONS_H_
