#include "graphics/host_gpu/renderer/ffxDeviceFunctions.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace Libs::Graphics::Ffx {

namespace {

// Every other VkResult call FSR makes is forwarded through Wrappers::Logged, which logs failures.
#define KYTY_FFX_LOGGED_CALLS(X)                                                                       \
	X(0, vkCreateComputePipelines) X(1, vkCreateImage) X(2, vkAllocateMemory) X(3, vkCreateBuffer)    \
	X(4, vkBindBufferMemory) X(5, vkBindImageMemory) X(6, vkCreateShaderModule)                       \
	X(7, vkResetCommandBuffer) X(8, vkCreatePipelineLayout) X(9, vkResetDescriptorPool)             \
	X(10, vkResetCommandPool) X(11, vkCreateImageView) X(12, vkCreateBufferView)                      \
	X(13, vkCreateSampler) X(14, vkCreateRenderPass) X(15, vkCreateFramebuffer)                       \
	X(16, vkCreateCommandPool) X(17, vkAllocateCommandBuffers) X(18, vkCreateSemaphore)               \
	X(19, vkMapMemory) X(20, vkBeginCommandBuffer) X(21, vkEndCommandBuffer) X(22, vkQueueSubmit)     \
	X(23, vkWaitSemaphores) X(24, vkGetSemaphoreCounterValue) X(25, vkQueueWaitIdle)                  \
	X(26, vkDeviceWaitIdle) X(27, vkFlushMappedMemoryRanges)
inline constexpr size_t LOGGED_COUNT = 28;
#define KYTY_FFX_NAME(index, call) #call,
inline constexpr std::array<const char*, LOGGED_COUNT> LOGGED_NAMES {KYTY_FFX_LOGGED_CALLS(KYTY_FFX_NAME)};
#undef KYTY_FFX_NAME

// Measured on FSR 3.1.6 frame generation: 720 sets in all, allocated with the context, the largest with
// 19 descriptors. These pool sizes cover that with room to spare.
inline constexpr std::array<uint32_t, 3> POOL_SETS {4096u, 2048u, 1024u};
inline constexpr uint32_t                POOL_DESCRIPTORS_PER_SET = 32;

class Wrappers {
public:
	template <size_t Index, typename Pfn>
	struct Logged;
	template <size_t Index, typename... Args>
	struct Logged<Index, VkResult(VKAPI_PTR*)(Args...)> {
		static VkResult VKAPI_CALL Call(Args... args) {
			const auto original = reinterpret_cast<VkResult(VKAPI_PTR*)(Args...)>(logged_original[Index]);
			const auto result   = original(args...);
			LogFailure(LOGGED_NAMES[Index], result);
			return result;
		}
	};

	static void LogFailure(const char* call, VkResult result) {
		if (result < VK_SUCCESS) {
			Log::WriteToConsoleAndLog(fmt::sprintf("FSR: %s failed (VkResult %d)\n", call, static_cast<int>(result)));
		}
	}

	static VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
	                                                   const VkGraphicsPipelineCreateInfo* infos,
	                                                   const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
		std::vector<VkGraphicsPipelineCreateInfo>          fixed(infos, infos + count);
		std::vector<VkPipelineRasterizationStateCreateInfo> raster(count);
		for (uint32_t i = 0; i < count; i++) {
			if (fixed[i].pRasterizationState != nullptr && fixed[i].pRasterizationState->lineWidth == 0.0f) {
				raster[i]                    = *fixed[i].pRasterizationState;
				raster[i].lineWidth          = 1.0f;
				fixed[i].pRasterizationState = &raster[i];
			}
		}
		const auto result = create_graphics(device, cache, count, fixed.data(), allocator, pipelines);
		LogFailure("vkCreateGraphicsPipelines", result);
		return result;
	}

	static VkResult VKAPI_CALL CreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* info,
	                                                const VkAllocationCallbacks* allocator, VkDescriptorPool* pool) {
		auto result = create_pool(device, info, allocator, pool);
		if (result >= VK_SUCCESS || info == nullptr) {
			return result;
		}
		std::string sizes;
		for (uint32_t i = 0; i < info->poolSizeCount; i++) {
			sizes += " " + std::to_string(info->pPoolSizes[i].type) + ":" + std::to_string(info->pPoolSizes[i].descriptorCount);
		}
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR: vkCreateDescriptorPool failed (VkResult %d): flags 0x%x, max sets %u, type:count%s\n",
		    static_cast<int>(result), static_cast<unsigned>(info->flags), info->maxSets, sizes));
		VkDescriptorPoolCreateInfo        smaller = *info;
		std::vector<VkDescriptorPoolSize> pool_sizes(info->pPoolSizes, info->pPoolSizes + info->poolSizeCount);
		smaller.pPoolSizes = pool_sizes.data();
		for (const uint32_t sets: POOL_SETS) {
			smaller.maxSets    = std::min(info->maxSets, sets);
			const uint64_t cap = static_cast<uint64_t>(smaller.maxSets) * POOL_DESCRIPTORS_PER_SET;
			for (uint32_t i = 0; i < info->poolSizeCount; i++) {
				pool_sizes[i].descriptorCount =
				    static_cast<uint32_t>(std::min<uint64_t>(info->pPoolSizes[i].descriptorCount, cap));
			}
			result = create_pool(device, &smaller, allocator, pool);
			Log::WriteToConsoleAndLog(fmt::sprintf("FSR: descriptor pool with %u sets of up to %u descriptors of each type: VkResult %d\n",
			                                       smaller.maxSets, POOL_DESCRIPTORS_PER_SET, static_cast<int>(result)));
			if (result >= VK_SUCCESS) {
				break;
			}
		}
		return result;
	}

	static VkResult VKAPI_CALL AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* info,
	                                                  VkDescriptorSet* sets) {
		const auto result = allocate_sets(device, info, sets);
		if (result >= VK_SUCCESS) {
			sets_allocated.fetch_add(info->descriptorSetCount);
		} else {
			descriptor_failures.fetch_add(1);
			LogFailure("vkAllocateDescriptorSets", result);
		}
		return result;
	}

	static VkResult VKAPI_CALL CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info,
	                                                     const VkAllocationCallbacks* allocator,
	                                                     VkDescriptorSetLayout*       layout) {
		uint32_t descriptors = 0;
		for (uint32_t i = 0; i < info->bindingCount; i++) {
			descriptors += info->pBindings[i].descriptorCount;
		}
		uint32_t largest = largest_layout.load();
		while (descriptors > largest && !largest_layout.compare_exchange_weak(largest, descriptors)) {
		}
		const auto result = create_layout(device, info, allocator, layout);
		LogFailure("vkCreateDescriptorSetLayout", result);
		return result;
	}

	static PFN_vkVoidFunction VKAPI_CALL ProcAddr(VkDevice device, const char* name) {
		const auto real     = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
		auto       function = real(device, name);
		if (function != nullptr && name != nullptr) {
			const auto wrap = [&](const char* wanted, auto& original, auto wrapper) {
				if (std::strcmp(name, wanted) == 0) {
					original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(function);
					function = reinterpret_cast<PFN_vkVoidFunction>(wrapper);
				}
			};
			wrap("vkCreateGraphicsPipelines", create_graphics, &CreateGraphicsPipelines);
			wrap("vkCreateDescriptorPool", create_pool, &CreateDescriptorPool);
			wrap("vkAllocateDescriptorSets", allocate_sets, &AllocateDescriptorSets);
			wrap("vkCreateDescriptorSetLayout", create_layout, &CreateDescriptorSetLayout);
#define KYTY_FFX_WRAP(index, call)                                                                       \
	if (std::strcmp(name, #call) == 0) {                                                                 \
		logged_original[index] = function;                                                               \
		return reinterpret_cast<PFN_vkVoidFunction>(&Logged<index, PFN_##call>::Call);                    \
	}
			KYTY_FFX_LOGGED_CALLS(KYTY_FFX_WRAP)
#undef KYTY_FFX_WRAP
		}
		if (function == nullptr && name != nullptr) {
			const size_t length = std::strlen(name);
			if (length > 3 && std::strcmp(name + length - 3, "KHR") == 0) {
				const std::string core(name, length - 3);
				function = real(device, core.c_str());
			}
			// AMD's buffer markers are optional (FSR asks for them on every GPU).
			if (function == nullptr && std::strstr(name, "BufferMarker") == nullptr) {
				Log::WriteToConsoleAndLog(fmt::sprintf("FSR: device function %s is unavailable\n", name));
			}
		}
		return function;
	}

	inline static PFN_vkCreateGraphicsPipelines           create_graphics = nullptr;
	inline static PFN_vkCreateDescriptorPool              create_pool     = nullptr;
	inline static PFN_vkAllocateDescriptorSets            allocate_sets   = nullptr;
	inline static PFN_vkCreateDescriptorSetLayout         create_layout   = nullptr;
	inline static std::array<PFN_vkVoidFunction, LOGGED_COUNT> logged_original {};
	inline static std::atomic<uint32_t>                   sets_allocated {0};
	inline static std::atomic<uint32_t>                   largest_layout {0};
	inline static std::atomic<uint32_t>                   descriptor_failures {0};
};

} // namespace

PFN_vkGetDeviceProcAddr DeviceFunctions::ProcAddr() {
	return &Wrappers::ProcAddr;
}

uint32_t DeviceFunctions::SetsAllocated() {
	return Wrappers::sets_allocated.load();
}

uint32_t DeviceFunctions::LargestLayout() {
	return Wrappers::largest_layout.load();
}

uint32_t DeviceFunctions::DescriptorFailures() {
	return Wrappers::descriptor_failures.load();
}

} // namespace Libs::Graphics::Ffx
