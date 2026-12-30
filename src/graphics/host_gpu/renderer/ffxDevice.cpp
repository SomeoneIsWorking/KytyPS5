#include "graphics/host_gpu/renderer/ffxDevice.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxDeviceFunctions.h"
#include "graphics/host_gpu/renderer/frameGenSwitch.h"
#include "graphics/host_gpu/renderer/fsrUpscaleSwitch.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstring>
#include <string>
#include <vector>

namespace Libs::Graphics::Ffx {

namespace {

// What the application enabled on its device, as FSR's backend reads it
// (ffxCreateBackendVKEnabledDeviceDesc): extension names and the feature structures FSR looks at,
// copied out of the device's create info and chained again.
struct EnabledDevice {
	std::vector<std::string>                    extension_names;
	std::vector<const char*>                    extensions;
	VkPhysicalDeviceVulkan12Features            features12 {};
	VkPhysicalDeviceVulkan13Features            features13 {};
	VkPhysicalDeviceShaderFloat16Int8Features   float16 {};
	VkPhysicalDeviceSubgroupSizeControlFeatures subgroup_size {};
	VkPhysicalDeviceSynchronization2Features    synchronization2 {};
	VkPhysicalDeviceDescriptorIndexingFeatures  descriptor_indexing {};
	VkPhysicalDeviceCoherentMemoryFeaturesAMD   coherent_memory {};
	VkBaseOutStructure*                         chain = nullptr;
};

class DeviceRecord {
public:
	inline static VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	inline static VkDevice         device          = VK_NULL_HANDLE;
	inline static EnabledDevice    enabled;
	// The depth staging buffer (render thread).
	inline static VkBuffer       staging        = VK_NULL_HANDLE;
	inline static VkDeviceMemory staging_memory = VK_NULL_HANDLE;
	inline static VkDeviceSize   staging_size   = 0;
};

bool Allocate(const VkMemoryRequirements& requirements, VkDeviceMemory& memory) {
	auto&                            d = VULKAN_HPP_DEFAULT_DISPATCHER;
	VkPhysicalDeviceMemoryProperties properties {};
	d.vkGetPhysicalDeviceMemoryProperties(DeviceRecord::physical_device, &properties);
	for (uint32_t i = 0; i < properties.memoryTypeCount; i++) {
		if ((requirements.memoryTypeBits & (1u << i)) != 0 &&
		    (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
			VkMemoryAllocateInfo info {};
			info.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			info.allocationSize  = requirements.size;
			info.memoryTypeIndex = i;
			if (d.vkAllocateMemory(DeviceRecord::device, &info, nullptr, &memory) == VK_SUCCESS) {
				return true;
			}
		}
	}
	return false;
}

bool CreateBuffer(VkDeviceSize size, VkBuffer& buffer, VkDeviceMemory& memory) {
	auto&              d = VULKAN_HPP_DEFAULT_DISPATCHER;
	VkBufferCreateInfo info {};
	info.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	info.size        = size;
	info.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (d.vkCreateBuffer(DeviceRecord::device, &info, nullptr, &buffer) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements requirements {};
	d.vkGetBufferMemoryRequirements(DeviceRecord::device, buffer, &requirements);
	return Allocate(requirements, memory) &&
	       d.vkBindBufferMemory(DeviceRecord::device, buffer, memory, 0) == VK_SUCCESS;
}

VkImageAspectFlags DepthLayoutAspect(VkFormat format) {
	return format == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
	                                               : VK_IMAGE_ASPECT_DEPTH_BIT;
}

// A staging buffer of at least `size`; a replaced one stays alive for the command buffers using it.
bool PrepareStaging(VkDeviceSize size) {
	if (DeviceRecord::staging != VK_NULL_HANDLE && DeviceRecord::staging_size >= size) {
		return true;
	}
	DeviceRecord::staging      = VK_NULL_HANDLE;
	DeviceRecord::staging_size = 0;
	if (!CreateBuffer(size, DeviceRecord::staging, DeviceRecord::staging_memory)) {
		DeviceRecord::staging = VK_NULL_HANDLE;
		Log::WriteToConsoleAndLog(fmt::sprintf("FSR: cannot create a %llu-byte depth staging buffer\n",
		                                       static_cast<unsigned long long>(size)));
		return false;
	}
	DeviceRecord::staging_size = size;
	return true;
}

} // namespace

bool Device::InUse() {
	return Fsr::FrameGenSwitch::Requested() || Fsr::UpscaleSwitch::Wanted();
}

void Device::OnDeviceCreated(VkPhysicalDevice, const VkDeviceCreateInfo& info) {
	auto& e = DeviceRecord::enabled;
	for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
		e.extension_names.emplace_back(info.ppEnabledExtensionNames[i]);
	}
	for (const auto& name: e.extension_names) {
		e.extensions.push_back(name.c_str());
	}
	const auto keep = [](auto& copy, const VkBaseInStructure* found) {
		std::memcpy(&copy, found, sizeof(copy));
		copy.pNext = e.chain;
		e.chain    = reinterpret_cast<VkBaseOutStructure*>(&copy);
	};
	for (const auto* it = static_cast<const VkBaseInStructure*>(info.pNext); it != nullptr; it = it->pNext) {
		switch (it->sType) {
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: keep(e.features12, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: keep(e.features13, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: keep(e.float16, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: keep(e.subgroup_size, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: keep(e.synchronization2, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: keep(e.descriptor_indexing, it); break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD: keep(e.coherent_memory, it); break;
			default: break;
		}
	}
}

void Device::OnDeviceReady(VkPhysicalDevice physical_device, VkDevice device) {
	DeviceRecord::physical_device = physical_device;
	DeviceRecord::device          = device;
}

VkDevice Device::Handle() {
	return DeviceRecord::device;
}

VkPhysicalDevice Device::PhysicalHandle() {
	return DeviceRecord::physical_device;
}

size_t Device::EnabledExtensionCount() {
	return DeviceRecord::enabled.extensions.size();
}

void Device::VideoMemory(uint64_t& used, uint64_t& budget) {
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budgets {};
	budgets.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
	VkPhysicalDeviceMemoryProperties2 properties {};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
	properties.pNext = &budgets;
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties2(DeviceRecord::physical_device, &properties);
	used = budget = 0;
	for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; i++) {
		if ((properties.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
			used += budgets.heapUsage[i];
			budget += budgets.heapBudget[i];
		}
	}
}

void Device::Barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
                     VkImageLayout to, VkAccessFlags source_access, VkAccessFlags destination_access) {
	VkImageMemoryBarrier barrier {};
	barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.srcAccessMask       = source_access;
	barrier.dstAccessMask       = destination_access;
	barrier.oldLayout           = from;
	barrier.newLayout           = to;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image               = image;
	barrier.subresourceRange    = {aspect, 0, 1, 0, 1};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	                                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
	                                                   1, &barrier);
}

bool Device::CreateImage(VkFormat format, uint32_t width, uint32_t height, VkImage& image, VkDeviceMemory& memory) {
	auto&             d = VULKAN_HPP_DEFAULT_DISPATCHER;
	VkImageCreateInfo info {};
	info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType     = VK_IMAGE_TYPE_2D;
	info.format        = format;
	info.extent        = {width, height, 1};
	info.mipLevels     = 1;
	info.arrayLayers   = 1;
	info.samples       = VK_SAMPLE_COUNT_1_BIT;
	info.tiling        = VK_IMAGE_TILING_OPTIMAL;
	info.usage         = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (d.vkCreateImage(DeviceRecord::device, &info, nullptr, &image) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements requirements {};
	d.vkGetImageMemoryRequirements(DeviceRecord::device, image, &requirements);
	return Allocate(requirements, memory) && d.vkBindImageMemory(DeviceRecord::device, image, memory, 0) == VK_SUCCESS;
}

bool Device::DepthSupported(VkFormat format) {
	return format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool Device::CopyDepth(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, VkImage image, uint32_t width,
                       uint32_t height) {
	if (!PrepareStaging(static_cast<VkDeviceSize>(width) * height * 4)) {
		return false;
	}
	auto&      d       = VULKAN_HPP_DEFAULT_DISPATCHER;
	const auto staging = DeviceRecord::staging;
	const auto aspect  = DepthLayoutAspect(depth.format);
	Barrier(cmd, depth.image, aspect, depth.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
	        VK_ACCESS_TRANSFER_READ_BIT);
	VkBufferImageCopy region {};
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.imageExtent      = {width, height, 1};
	d.vkCmdCopyImageToBuffer(cmd, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);
	Barrier(cmd, depth.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth.layout, VK_ACCESS_TRANSFER_READ_BIT,
	        VK_ACCESS_SHADER_READ_BIT);
	VkBufferMemoryBarrier buffer_barrier {};
	buffer_barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	buffer_barrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
	buffer_barrier.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
	buffer_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	buffer_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	buffer_barrier.buffer              = staging;
	buffer_barrier.size                = VK_WHOLE_SIZE;
	d.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1,
	                       &buffer_barrier, 0, nullptr);
	Barrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
	        VK_ACCESS_TRANSFER_WRITE_BIT);
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	d.vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	Barrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
	return true;
}

#if KYTY_FFX

Backend::Backend() {
	auto& e                         = DeviceRecord::enabled;
	enabled.header.type             = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_ENABLED_DEVICE;
	enabled.enabledExtensionCount   = static_cast<uint32_t>(e.extensions.size());
	enabled.ppEnabledExtensionNames = e.extensions.data();
	enabled.pEnabledFeatures        = e.chain;
	backend.header.type                    = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	backend.header.pNext                   = &enabled.header;
	backend.deviceContext.vkDevice         = DeviceRecord::device;
	backend.deviceContext.vkPhysicalDevice = DeviceRecord::physical_device;
	backend.deviceContext.vkDeviceProcAddr = DeviceFunctions::ProcAddr();
}

FfxApiResource Resource(VkImage image, uint32_t format, uint32_t width, uint32_t height, uint32_t usage,
                        uint32_t state) {
	FfxApiResource r {};
	r.resource             = reinterpret_cast<void*>(image);
	r.description.type     = FFX_API_RESOURCE_TYPE_TEXTURE2D;
	r.description.format   = format;
	r.description.width    = width;
	r.description.height   = height;
	r.description.depth    = 1;
	r.description.mipCount = 1;
	r.description.flags    = FFX_API_RESOURCE_FLAGS_NONE;
	r.description.usage    = usage;
	r.state                = state;
	return r;
}

void Message(uint32_t type, const wchar_t* message) {
	// FSR's messages are ASCII.
	std::string text;
	for (const wchar_t* c = message; c != nullptr && *c != L'\0'; c++) {
		text += *c < 0x80 ? static_cast<char>(*c) : '?';
	}
	Log::WriteToConsoleAndLog(
	    fmt::sprintf("FSR runtime %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text));
}

#endif

} // namespace Libs::Graphics::Ffx
