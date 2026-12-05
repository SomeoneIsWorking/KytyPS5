#include "graphics/host_gpu/renderer/fsr.h"

#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if KYTY_FFX_FRAMEGEN
// AMD FSR 3.1 frame generation, built from 3rdparty/FidelityFX-SDK (Kits/FidelityFX/linux).
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <ffx_framegeneration.h>
#include <vk/ffx_api_vk.h>
#endif

namespace Libs::Graphics::Fsr {

namespace {

bool EnvIs(const char* name, const char* expected) {
	const char* value = std::getenv(name);
	return value != nullptr && std::strcmp(value, expected) == 0;
}

} // namespace

bool FrameGenRequested() {
	// DLSS Frame Generation owns the swapchain through Streamline when it is requested.
	static const bool requested = EnvIs("ASTROHYBRID_FSRFG", "1") && !EnvIs("ASTROHYBRID_DLSSG", "1");
	return requested;
}

#if !KYTY_FFX_FRAMEGEN

void OnDeviceCreated(VkPhysicalDevice, const VkDeviceCreateInfo&) {}
void OnDeviceReady(VkPhysicalDevice, VkDevice) {
	if (FrameGenRequested()) {
		std::printf("FSR FG: not built in (KYTY_FFX_FRAMEGEN)\n");
	}
}
bool FrameGenActive() {
	return false;
}
void RenderSubmitted(uint64_t) {}
uint64_t CurrentFrame() {
	return 0;
}
void   PresentEnd() {}
double ShownPerGameFrame() {
	return 1.0;
}
bool CameraWanted() {
	return false;
}
void SetCamera(const float*) {}
bool TagFrame(VkCommandBuffer, const FrameGen::ImageInput&, const FrameGen::ImageInput&, const float*, uint32_t,
              uint32_t) {
	return false;
}
bool Generate(VkCommandBuffer, uint64_t, const PresentImage&, VkImage) {
	return false;
}
int64_t RealFrameDue() {
	return 0;
}
#else

namespace {

constexpr uint32_t SLOT_COUNT = 3;

// Depth and motion vectors of one rendered frame, copied at the game's upscale pass.
struct Slot {
	uint64_t       frame = 0;
	bool           valid = false;
	uint32_t       width = 0, height = 0;            // the part in use (the frame's render size)
	uint32_t       image_width = 0, image_height = 0; // the images' size: the largest render size seen
	VkFormat       motion_format = VK_FORMAT_UNDEFINED;
	VkImage        depth         = VK_NULL_HANDLE; // R32_SFLOAT
	VkDeviceMemory depth_memory  = VK_NULL_HANDLE;
	VkImage        motion        = VK_NULL_HANDLE;
	VkDeviceMemory motion_memory = VK_NULL_HANDLE;
	float          jitter[2] {};
	float          frame_ms = 16.7f;
	float          camera_near = 0.1f, camera_far = 1000.0f, camera_fov = 1.0f;
	float          camera_position[3] {}, camera_up[3] {0, 1, 0}, camera_right[3] {1, 0, 0},
	    camera_forward[3] {0, 0, -1};
};

enum class Skip : uint32_t { NoInputs, Format, NoContext, Prepare, Dispatch, Count };
constexpr std::array<const char*, static_cast<size_t>(Skip::Count)> SKIP_NAMES {"no-inputs", "format", "no-context", "prepare",
                                                                               "dispatch"};

// What the application enabled on its device, as FSR's backend reads it
// (ffxCreateBackendVKEnabledDeviceDesc): the extension names and the feature structures FSR looks at,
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

// A frame generation context and what it was created for.
struct Context {
	ffxContext context = nullptr;
	uint32_t   display_width = 0, display_height = 0;
	uint32_t   max_render_width = 0, max_render_height = 0;
	VkFormat   format = VK_FORMAT_UNDEFINED;
	bool       hdr    = false;
};
// A replaced context, freed once the commands that used it are complete (fsr.h: Generate).
struct RetiredContext {
	ffxContext context     = nullptr;
	uint32_t   generations = 0; // Generate calls until it is freed
};

struct State {
	struct Device {
		VkPhysicalDevice physical_device = VK_NULL_HANDLE;
		VkDevice         device          = VK_NULL_HANDLE;
	};
	Device            device;
	EnabledDevice     enabled;
	bool              depth_inverted = false;
	float             jitter_sign    = 1.0f;
	bool              debug          = false;
	std::atomic<bool> frame_gen_active {false};

	// Present thread (context_mutex).
	std::mutex                  context_mutex;
	Context                     current;
	std::vector<RetiredContext> retired_contexts;
	bool                        failed = false; // context creation failed for this display: off
	uint64_t                    generated_frame = 0;
	int64_t                     real_ns         = 0;     // the last new frame's Generate
	double                      real_interval_ns = 0.0;  // between new frames, smoothed
	int64_t                     generated_present_ns = 0;

	// Frames.
	std::atomic<uint64_t>        cp_frame {0};
	std::mutex                   slot_mutex;
	std::array<Slot, SLOT_COUNT> slots {};
	std::vector<Slot>            retired; // replaced by a larger size; freed with the process
	int64_t                      tag_ns = 0;
	// Depth goes through this buffer (render thread only; one command buffer at a time uses it,
	// and the queue runs them in order).
	VkBuffer       staging        = VK_NULL_HANDLE;
	VkDeviceMemory staging_memory = VK_NULL_HANDLE;
	VkDeviceSize   staging_size   = 0;

	// Camera (camera_mutex).
	std::mutex            camera_mutex;
	std::atomic<bool>     camera_wanted {true};
	bool                  camera_valid = false;
	std::array<float, 16> projection {};
	std::array<float, 16> view {};

	// Statistics (present thread, except the atomics).
	std::atomic<uint64_t>                                  tags {0};
	uint64_t                                               real = 0, generated = 0, presents = 0;
	std::array<uint64_t, static_cast<size_t>(Skip::Count)> skips {};
	std::atomic<double>                                    shown_ratio {1.0};
	int64_t                                                present_ns = 0; // the last present's end
	double                                                 interval_sum = 0.0, interval_squares = 0.0;
	double                                                 interval_min = 0.0, interval_max = 0.0;
	uint64_t                                               intervals = 0;
	std::vector<double>                                    interval_list; // this window's, for percentiles
	int64_t                                                print_ns = 0;
	uint32_t                                               errors_logged = 0;
};

State& Get() {
	static State state;
	return state;
}

// FSR's Vulkan backend asks for some functions by their extension names (it calls
// vkGetBufferMemoryRequirements2KHR without a null check when the GPU supports dedicated
// allocations). Kyty's device has them as core Vulkan 1.1+ functions without those extensions
// enabled, so the loader answers null for the KHR name: the core name is tried then.
// The functions FSR gets for these calls are wrapped so that it works on more than AMD's driver:
//  - its graphics pipelines have a static line width of 0, valid only with the wideLines feature
//    (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00749): the width is set to 1;
//  - its descriptor pools ask for 8,192,000 descriptors of each type, which Intel's driver refuses
//    (VK_ERROR_OUT_OF_HOST_MEMORY, and the frame generation context fails with
//    FFX_API_RETURN_ERROR_RUNTIME_ERROR): fewer descriptors per set are asked for, and frame
//    generation turns off instead of hanging the GPU when FSR cannot allocate its sets;
//  - failures of the other calls are printed (FSR's runtime reports only an error code).
PFN_vkCreateGraphicsPipelines g_ffx_create_graphics = nullptr;

void LogFfxFailure(const char* call, VkResult result) {
	static std::atomic<uint32_t> logged {0};
	if (result < VK_SUCCESS && logged.fetch_add(1) < 16) {
		std::printf("FSR FG: %s for FSR failed (VkResult %d)\n", call, static_cast<int>(result));
		std::fflush(stdout);
	}
}

VkResult VKAPI_CALL FfxCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                               const VkGraphicsPipelineCreateInfo* infos,
                                               const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
	std::vector<VkGraphicsPipelineCreateInfo>          fixed(infos, infos + count);
	std::vector<VkPipelineRasterizationStateCreateInfo> raster(count);
	for (uint32_t i = 0; i < count; i++) {
		if (fixed[i].pRasterizationState != nullptr && fixed[i].pRasterizationState->lineWidth == 0.0f) {
			raster[i]                     = *fixed[i].pRasterizationState;
			raster[i].lineWidth           = 1.0f;
			fixed[i].pRasterizationState = &raster[i];
		}
	}
	const auto result = g_ffx_create_graphics(device, cache, count, fixed.data(), allocator, pipelines);
	LogFfxFailure("vkCreateGraphicsPipelines", result);
	return result;
}

// FFX sizes its descriptor pools for 512 descriptors of each type per set (up to 16,000 sets, 8,192,000
// descriptors of each type); Intel's driver refuses such a pool with VK_ERROR_OUT_OF_HOST_MEMORY, which
// fails the frame generation context (the driver charges per set as well as per descriptor). FFX uses
// far less, so a refused pool is asked for again at a size that still covers FFX's real use. A pool
// that is too small makes vkAllocateDescriptorSets fail (VK_ERROR_OUT_OF_POOL_MEMORY) and the
// interpolation then hangs the GPU, so failed set allocations turn frame generation off
// (g_ffx_descriptor_failures).
PFN_vkCreateDescriptorPool g_ffx_create_pool = nullptr;
std::atomic<uint32_t>      g_ffx_descriptor_failures {0};

VkResult VKAPI_CALL FfxCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* info,
                                            const VkAllocationCallbacks* allocator, VkDescriptorPool* pool) {
	auto result = g_ffx_create_pool(device, info, allocator, pool);
	if (result >= VK_SUCCESS || info == nullptr) {
		return result;
	}
	std::string sizes;
	for (uint32_t i = 0; i < info->poolSizeCount; i++) {
		sizes += " " + std::to_string(info->pPoolSizes[i].type) + ":" + std::to_string(info->pPoolSizes[i].descriptorCount);
	}
	std::printf("FSR FG: vkCreateDescriptorPool for FSR failed (VkResult %d): flags 0x%x, max sets %u, type:count%s\n",
	            static_cast<int>(result), static_cast<unsigned>(info->flags), info->maxSets, sizes.c_str());
	VkDescriptorPoolCreateInfo        smaller = *info;
	std::vector<VkDescriptorPoolSize> pool_sizes(info->pPoolSizes, info->pPoolSizes + info->poolSizeCount);
	smaller.pPoolSizes = pool_sizes.data();
	// Measured on FSR 3.1.6 frame generation: 720 sets in all (allocated with the context, none while
	// running), the largest with 19 descriptors. Pools of at most 4096 / 2048 / 1024 sets with 32
	// descriptors of each type per set cover that with room to spare and cost the driver little.
	for (const uint32_t sets: {4096u, 2048u, 1024u}) {
		smaller.maxSets    = std::min(info->maxSets, sets);
		const uint64_t cap = static_cast<uint64_t>(smaller.maxSets) * 32u;
		for (uint32_t i = 0; i < info->poolSizeCount; i++) {
			pool_sizes[i].descriptorCount =
			    static_cast<uint32_t>(std::min<uint64_t>(info->pPoolSizes[i].descriptorCount, cap));
		}
		result = g_ffx_create_pool(device, &smaller, allocator, pool);
		std::printf("FSR FG: descriptor pool with %u sets of up to 32 descriptors of each type: VkResult %d\n",
		            smaller.maxSets, static_cast<int>(result));
		if (result >= VK_SUCCESS) {
			break;
		}
	}
	std::fflush(stdout);
	return result;
}

// FSR's descriptor use: sets allocated and the largest set layout, printed with the context.
PFN_vkAllocateDescriptorSets      g_ffx_allocate_sets = nullptr;
PFN_vkCreateDescriptorSetLayout   g_ffx_create_layout = nullptr;
std::atomic<uint32_t>             g_ffx_sets_allocated {0};
std::atomic<uint32_t>             g_ffx_largest_layout {0};

VkResult VKAPI_CALL FfxAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* info,
                                              VkDescriptorSet* sets) {
	const auto result = g_ffx_allocate_sets(device, info, sets);
	if (result >= VK_SUCCESS) {
		g_ffx_sets_allocated.fetch_add(info->descriptorSetCount);
	} else {
		g_ffx_descriptor_failures.fetch_add(1);
		LogFfxFailure("vkAllocateDescriptorSets", result);
	}
	return result;
}

VkResult VKAPI_CALL FfxCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info,
                                                 const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout) {
	uint32_t descriptors = 0;
	for (uint32_t i = 0; i < info->bindingCount; i++) {
		descriptors += info->pBindings[i].descriptorCount;
	}
	uint32_t largest = g_ffx_largest_layout.load();
	while (descriptors > largest && !g_ffx_largest_layout.compare_exchange_weak(largest, descriptors)) {
	}
	const auto result = g_ffx_create_layout(device, info, allocator, layout);
	LogFfxFailure("vkCreateDescriptorSetLayout", result);
	return result;
}

// Every other VkResult call FFX makes is forwarded through LoggedCall, which prints failures.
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
constexpr size_t FFX_LOGGED_COUNT = 28;
std::array<PFN_vkVoidFunction, FFX_LOGGED_COUNT> g_ffx_logged_original {};
#define KYTY_FFX_NAME(index, call) #call,
constexpr std::array<const char*, FFX_LOGGED_COUNT> FFX_LOGGED_NAMES {KYTY_FFX_LOGGED_CALLS(KYTY_FFX_NAME)};
#undef KYTY_FFX_NAME

template <size_t Index, typename Pfn>
struct LoggedCall;
template <size_t Index, typename... Args>
struct LoggedCall<Index, VkResult(VKAPI_PTR*)(Args...)> {
	static VkResult VKAPI_CALL Call(Args... args) {
		const auto original = reinterpret_cast<VkResult(VKAPI_PTR*)(Args...)>(g_ffx_logged_original[Index]);
		const auto result   = original(args...);
		LogFfxFailure(FFX_LOGGED_NAMES[Index], result);
		return result;
	}
};

PFN_vkVoidFunction VKAPI_CALL DeviceProcAddr(VkDevice device, const char* name) {
	const auto real     = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	auto       function = real(device, name);
	if (function != nullptr && name != nullptr) {
		const auto wrap = [&](const char* wanted, auto& original, auto wrapper) {
			if (std::strcmp(name, wanted) == 0) {
				original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(function);
				function = reinterpret_cast<PFN_vkVoidFunction>(wrapper);
			}
		};
		wrap("vkCreateGraphicsPipelines", g_ffx_create_graphics, &FfxCreateGraphicsPipelines);
		wrap("vkCreateDescriptorPool", g_ffx_create_pool, &FfxCreateDescriptorPool);
		wrap("vkAllocateDescriptorSets", g_ffx_allocate_sets, &FfxAllocateDescriptorSets);
		wrap("vkCreateDescriptorSetLayout", g_ffx_create_layout, &FfxCreateDescriptorSetLayout);
#define KYTY_FFX_WRAP(index, call)                                                                       \
	if (std::strcmp(name, #call) == 0) {                                                                 \
		g_ffx_logged_original[index] = function;                                                         \
		return reinterpret_cast<PFN_vkVoidFunction>(&LoggedCall<index, PFN_##call>::Call);                \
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
		// AMD's buffer markers are optional (asked for on every GPU); other missing functions are printed.
		if (function == nullptr && std::strstr(name, "BufferMarker") == nullptr) {
			static std::atomic<uint32_t> missing {0};
			if (missing.fetch_add(1) < 32) {
				std::printf("FSR FG: device function %s for FSR is unavailable\n", name);
				std::fflush(stdout);
			}
		}
	}
	return function;
}

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

void Message(uint32_t type, const wchar_t* message) {
	auto& s = Get();
	if (s.errors_logged < 40) {
		s.errors_logged++;
		std::printf("FSR FG runtime %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
		std::fflush(stdout);
	}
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

// ---- Vulkan helpers (Kyty's dispatcher: the loader's functions, no prototypes). ----

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
             VkAccessFlags source_access, VkAccessFlags destination_access) {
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

bool Allocate(const VkMemoryRequirements& requirements, VkDeviceMemory& memory) {
	auto&                            s = Get();
	auto&                            d = VULKAN_HPP_DEFAULT_DISPATCHER;
	VkPhysicalDeviceMemoryProperties properties {};
	d.vkGetPhysicalDeviceMemoryProperties(s.device.physical_device, &properties);
	for (uint32_t i = 0; i < properties.memoryTypeCount; i++) {
		if ((requirements.memoryTypeBits & (1u << i)) != 0 &&
		    (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
			VkMemoryAllocateInfo info {};
			info.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			info.allocationSize  = requirements.size;
			info.memoryTypeIndex = i;
			if (d.vkAllocateMemory(s.device.device, &info, nullptr, &memory) == VK_SUCCESS) {
				return true;
			}
		}
	}
	return false;
}

bool CreateImage(VkFormat format, uint32_t width, uint32_t height, VkImage& image, VkDeviceMemory& memory) {
	auto&             s = Get();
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
	if (d.vkCreateImage(s.device.device, &info, nullptr, &image) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements requirements {};
	d.vkGetImageMemoryRequirements(s.device.device, image, &requirements);
	return Allocate(requirements, memory) && d.vkBindImageMemory(s.device.device, image, memory, 0) == VK_SUCCESS;
}

bool CreateBuffer(VkDeviceSize size, VkBuffer& buffer, VkDeviceMemory& memory) {
	auto&              s = Get();
	auto&              d = VULKAN_HPP_DEFAULT_DISPATCHER;
	VkBufferCreateInfo info {};
	info.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	info.size        = size;
	info.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (d.vkCreateBuffer(s.device.device, &info, nullptr, &buffer) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements requirements {};
	d.vkGetBufferMemoryRequirements(s.device.device, buffer, &requirements);
	return Allocate(requirements, memory) && d.vkBindBufferMemory(s.device.device, buffer, memory, 0) == VK_SUCCESS;
}

bool DepthSupported(VkFormat format) {
	return format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

VkImageAspectFlags DepthLayoutAspect(VkFormat format) {
	return format == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
	                                               : VK_IMAGE_ASPECT_DEPTH_BIT;
}

// The slot's images for this render size and motion format (motion VK_FORMAT_UNDEFINED: depth
// only). The game's render size changes while playing (dynamic resolution), so the images only
// grow: a smaller frame uses their top-left part. Replaced images are retired, not destroyed: a
// submitted command buffer may still read them.
bool PrepareSlot(Slot& slot, uint32_t width, uint32_t height, VkFormat motion_format) {
	auto&              s    = Get();
	const VkDeviceSize size = static_cast<VkDeviceSize>(width) * height * 4;
	if (s.staging == VK_NULL_HANDLE || s.staging_size < size) {
		// The old buffer (if any) stays alive for the command buffers that use it.
		s.staging        = VK_NULL_HANDLE;
		s.staging_memory = VK_NULL_HANDLE;
		if (!CreateBuffer(size, s.staging, s.staging_memory)) {
			s.staging = VK_NULL_HANDLE;
			std::printf("FSR FG: cannot create the %ux%u depth staging buffer\n", width, height);
			std::fflush(stdout);
			return false;
		}
		s.staging_size = size;
	}
	if (slot.depth != VK_NULL_HANDLE && slot.image_width >= width && slot.image_height >= height &&
	    slot.motion_format == motion_format) {
		slot.width  = width;
		slot.height = height;
		return true;
	}
	const uint32_t image_width  = std::max(width, slot.image_width);
	const uint32_t image_height = std::max(height, slot.image_height);
	if (slot.depth != VK_NULL_HANDLE) {
		s.retired.push_back(slot);
	}
	slot               = Slot {};
	slot.width         = width;
	slot.height        = height;
	slot.image_width   = image_width;
	slot.image_height  = image_height;
	slot.motion_format = motion_format;
	const bool ok = CreateImage(VK_FORMAT_R32_SFLOAT, image_width, image_height, slot.depth, slot.depth_memory) &&
	                (motion_format == VK_FORMAT_UNDEFINED ||
	                 CreateImage(motion_format, image_width, image_height, slot.motion, slot.motion_memory));
	if (!ok) {
		std::printf("FSR FG: cannot create the %ux%u input copies\n", image_width, image_height);
		std::fflush(stdout);
		slot.depth = VK_NULL_HANDLE;
	}
	return ok;
}

// The depth aspect into the slot's R32F image, through the staging buffer (a depth-to-colour image
// copy needs VK_KHR_maintenance8). The source is in `layout` and is left in it.
void CopyDepth(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, Slot& slot) {
	auto&      d       = VULKAN_HPP_DEFAULT_DISPATCHER;
	const auto staging = Get().staging;
	const auto aspect  = DepthLayoutAspect(depth.format);
	Barrier(cmd, depth.image, aspect, depth.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
	        VK_ACCESS_TRANSFER_READ_BIT);
	VkBufferImageCopy region {};
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.imageExtent      = {slot.width, slot.height, 1};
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
	Barrier(cmd, slot.depth, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        0, VK_ACCESS_TRANSFER_WRITE_BIT);
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	d.vkCmdCopyBufferToImage(cmd, staging, slot.depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	Barrier(cmd, slot.depth, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

void CopyMotion(VkCommandBuffer cmd, const FrameGen::ImageInput& motion, Slot& slot) {
	auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
	Barrier(cmd, motion.image, VK_IMAGE_ASPECT_COLOR_BIT, motion.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	Barrier(cmd, slot.motion, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        0, VK_ACCESS_TRANSFER_WRITE_BIT);
	VkImageCopy region {};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent         = {slot.width, slot.height, 1};
	d.vkCmdCopyImage(cmd, motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.motion,
	                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	Barrier(cmd, motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, motion.layout,
	        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
	Barrier(cmd, slot.motion, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

// The camera of the frame being rendered into the slot (the game's per-view constants: the
// projection, then the view matrix, row-major with row vectors, as frameGen.cpp reads them).
void FillCamera(Slot& slot) {
	auto&            s = Get();
	std::scoped_lock lock(s.camera_mutex);
	if (s.camera_valid) {
		const auto& p = s.projection;
		const auto& v = s.view;
		const float a = p[10];
		const float b = p[14];
		const float near_plane = a != 0.0f ? std::fabs(b / a) : 0.1f;
		const float far_plane  = a + 1.0f != 0.0f ? std::fabs(b / (a + 1.0f)) : 1000.0f;
		if (std::isfinite(near_plane) && std::isfinite(far_plane) && near_plane > 0.0f && far_plane > 0.0f) {
			slot.camera_near = std::min(near_plane, far_plane);
			slot.camera_far  = std::max(near_plane, far_plane);
		}
		if (p[5] > 0.0f) {
			slot.camera_fov = 2.0f * std::atan(1.0f / p[5]);
		}
		// The view matrix is a rotation and a translation: its inverse's rows are the camera's
		// axes and position in world space.
		for (int i = 0; i < 3; i++) {
			slot.camera_right[i]    = v[i * 4 + 0];
			slot.camera_up[i]       = v[i * 4 + 1];
			slot.camera_forward[i]  = -v[i * 4 + 2];
			slot.camera_position[i] = -(v[12] * v[i * 4 + 0] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]);
		}
	}
	s.camera_wanted.store(true, std::memory_order_release);
}

void LogError(const char* what, ffxReturnCode_t code) {
	auto& s = Get();
	if (s.errors_logged < 40) {
		s.errors_logged++;
		std::printf("FSR FG: %s failed (%u)\n", what, static_cast<unsigned>(code));
		std::fflush(stdout);
	}
}
// What this process has allocated on the video card's own heaps and what the driver lets it have
// (VK_EXT_memory_budget; zeros without it): a session that slows down as it goes on shows here.
void VideoMemory(uint64_t& used, uint64_t& budget) {
	auto& s = Get();
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budgets {};
	budgets.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
	VkPhysicalDeviceMemoryProperties2 properties {};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
	properties.pNext = &budgets;
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties2(s.device.physical_device, &properties);
	used = budget = 0;
	for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; i++) {
		if ((properties.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
			used += budgets.heapUsage[i];
			budget += budgets.heapBudget[i];
		}
	}
}

// ---- Frame generation context (present thread, context_mutex held). ----

void FreeRetiredContexts() {
	auto& s = Get();
	for (auto it = s.retired_contexts.begin(); it != s.retired_contexts.end();) {
		if (it->generations == 0) {
			(void)ffxDestroyContext(&it->context, nullptr);
			it = s.retired_contexts.erase(it);
		} else {
			it->generations--;
			++it;
		}
	}
}

// The context for this display (the presenter's frame) and render size. A context for another display
// or a smaller render size is retired; it may still be in use by submitted commands.
bool EnsureContext(const PresentImage& real, uint32_t render_width, uint32_t render_height) {
	auto&      s       = Get();
	auto&      current = s.current;
	const bool same_display = current.display_width == real.width && current.display_height == real.height &&
	                          current.format == real.format && current.hdr == real.hdr;
	if (current.context != nullptr && same_display && current.max_render_width >= render_width &&
	    current.max_render_height >= render_height) {
		return true;
	}
	if (s.failed && same_display) {
		return false;
	}
	if (current.context != nullptr) {
		// Its last commands are in the output the presenter passes two calls from now (fsr.h).
		s.retired_contexts.push_back({current.context, 2});
		current.context = nullptr;
	}
	Context next;
	next.display_width     = real.width;
	next.display_height    = real.height;
	next.format            = real.format;
	next.hdr               = real.hdr;
	next.max_render_width  = std::max({render_width, real.width, same_display ? current.max_render_width : 0u});
	next.max_render_height = std::max({render_height, real.height, same_display ? current.max_render_height : 0u});

	ffxCreateBackendVKEnabledDeviceDesc enabled {};
	enabled.header.type             = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_ENABLED_DEVICE;
	enabled.enabledExtensionCount   = static_cast<uint32_t>(s.enabled.extensions.size());
	enabled.ppEnabledExtensionNames = s.enabled.extensions.data();
	enabled.pEnabledFeatures        = s.enabled.chain;
	ffxCreateBackendVKDesc backend {};
	backend.header.type                    = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	backend.header.pNext                   = &enabled.header;
	backend.deviceContext.vkDevice         = s.device.device;
	backend.deviceContext.vkPhysicalDevice = s.device.physical_device;
	backend.deviceContext.vkDeviceProcAddr = &DeviceProcAddr;
	ffxCreateContextDescFrameGenerationVersion version {};
	version.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
	version.header.pNext = &backend.header;
	version.version      = FFX_FRAMEGENERATION_VERSION;
	ffxCreateContextDescFrameGeneration desc {};
	desc.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
	desc.header.pNext = &version.header;
	desc.flags        = FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
	             (s.depth_inverted ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
	             (real.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
	             (s.debug ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0u);
	desc.displaySize      = {real.width, real.height};
	desc.maxRenderSize    = {next.max_render_width, next.max_render_height};
	desc.backBufferFormat = ffxApiGetSurfaceFormatVK(real.format);
	g_ffx_descriptor_failures.store(0);
	auto result = ffxCreateContext(&next.context, &desc.header, nullptr);
	if (result == FFX_API_RETURN_OK && g_ffx_descriptor_failures.load() != 0) {
		// Created, but without all of its descriptor sets: its dispatches would hang the GPU.
		std::printf("FSR FG: FSR could not allocate %u descriptor set(s); dropping the context\n",
		            g_ffx_descriptor_failures.load());
		(void)ffxDestroyContext(&next.context, nullptr);
		result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
	}
	if (result != FFX_API_RETURN_OK) {
		s.failed       = true;
		next.context   = nullptr;
		current        = next;
		std::printf("FSR FG: frame generation context creation failed (%u) for display %ux%u (format %d), render up "
		            "to %ux%u: off for this display\n",
		            static_cast<unsigned>(result), real.width, real.height, static_cast<int>(real.format),
		            next.max_render_width, next.max_render_height);
		std::fflush(stdout);
		return false;
	}
	s.failed = false;
	current  = next;
	std::printf("FSR FG: frame generation context created, display %ux%u (format %d%s), render up to %ux%u; FSR "
	            "descriptor sets %u (largest layout %u descriptors)\n",
	            real.width, real.height, static_cast<int>(real.format), real.hdr ? ", HDR" : "", next.max_render_width,
	            next.max_render_height, g_ffx_sets_allocated.load(), g_ffx_largest_layout.load());
	std::fflush(stdout);
	return true;
}

void Summary() {
	auto&      s   = Get();
	const auto now = NowNs();
	if (s.print_ns == 0) {
		s.print_ns = now;
		return;
	}
	const double seconds = static_cast<double>(now - s.print_ns) / 1e9;
	if (seconds < 10.0) {
		return;
	}
	s.print_ns = now;
	std::string text;
	for (size_t i = 0; i < s.skips.size(); i++) {
		if (s.skips[i] != 0) {
			text += " " + std::string(SKIP_NAMES[i]) + "=" + std::to_string(s.skips[i]);
		}
	}
	Slot last {};
	{
		std::scoped_lock slots(s.slot_mutex);
		last = s.slots[s.generated_frame % SLOT_COUNT];
	}
	const double count    = static_cast<double>(s.intervals);
	const double mean     = count == 0 ? 0.0 : s.interval_sum / count;
	const double variance = count == 0 ? 0.0 : std::max(0.0, s.interval_squares / count - mean * mean);
	const auto   percentile = [&](double fraction) {
		if (s.interval_list.empty()) {
			return 0.0;
		}
		const auto nth = s.interval_list.begin() +
		                 static_cast<std::ptrdiff_t>(fraction * static_cast<double>(s.interval_list.size() - 1));
		std::nth_element(s.interval_list.begin(), nth, s.interval_list.end());
		return *nth;
	};
	const double p50 = percentile(0.5);
	const double p99 = percentile(0.99);
	uint64_t     video_used = 0, video_budget = 0;
	VideoMemory(video_used, video_budget);
	std::printf("FSR FG 10s: %llu presents (%.1f/s), %llu rendered (%.1f/s), %llu generated | not generated:%s | "
	            "present interval mean %.2f ms, sd %.2f, p50 %.2f, p99 %.2f, min %.2f, max %.2f | inputs %llu, %ux%u, jitter %.3f %.3f px, "
	            "frame %.1f ms, camera near %.3f far %.1f vfov %.1f deg | FSR descriptor sets %u | video memory %llu of %llu MiB\n",
	            static_cast<unsigned long long>(s.presents), static_cast<double>(s.presents) / seconds,
	            static_cast<unsigned long long>(s.real), static_cast<double>(s.real) / seconds,
	            static_cast<unsigned long long>(s.generated), text.empty() ? " none" : text.c_str(), mean / 1e6,
	            std::sqrt(variance) / 1e6, p50 / 1e6, p99 / 1e6, s.interval_min / 1e6, s.interval_max / 1e6,
	            static_cast<unsigned long long>(s.tags.exchange(0, std::memory_order_relaxed)), last.width, last.height,
	            static_cast<double>(last.jitter[0]), static_cast<double>(last.jitter[1]),
	            static_cast<double>(last.frame_ms), static_cast<double>(last.camera_near),
	            static_cast<double>(last.camera_far), static_cast<double>(last.camera_fov) * 57.29577951308232,
	            g_ffx_sets_allocated.load(), static_cast<unsigned long long>(video_used >> 20),
	            static_cast<unsigned long long>(video_budget >> 20));
	std::fflush(stdout);
	s.real      = s.generated = s.presents = 0;
	s.skips     = {};
	s.intervals = 0;
	s.interval_list.clear();
	s.interval_sum = s.interval_squares = s.interval_min = s.interval_max = 0.0;
}

} // namespace

// ---- Device. ----

void OnDeviceCreated(VkPhysicalDevice, const VkDeviceCreateInfo& info) {
	if (!FrameGenRequested()) {
		return;
	}
	auto& e = Get().enabled;
	for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
		e.extension_names.emplace_back(info.ppEnabledExtensionNames[i]);
	}
	for (const auto& name: e.extension_names) {
		e.extensions.push_back(name.c_str());
	}
	const auto keep = [&e](auto& copy, const VkBaseInStructure* found) {
		std::memcpy(&copy, found, sizeof(copy));
		copy.pNext = e.chain;
		e.chain    = reinterpret_cast<VkBaseOutStructure*>(&copy);
	};
	for (auto* it = static_cast<const VkBaseInStructure*>(info.pNext); it != nullptr; it = it->pNext) {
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

void OnDeviceReady(VkPhysicalDevice physical_device, VkDevice device) {
	auto& s = Get();
	s.device.physical_device = physical_device;
	s.device.device          = device;
	if (!FrameGenRequested()) {
		return;
	}
	if (const char* value = std::getenv("ASTROHYBRID_FSR_DEPTH_INVERTED"); value != nullptr) {
		s.depth_inverted = std::strcmp(value, "0") != 0;
	} else if (const char* dlss = std::getenv("ASTROHYBRID_DLSS_DEPTH_INVERTED"); dlss != nullptr) {
		s.depth_inverted = std::strcmp(dlss, "0") != 0;
	}
	if (const char* value = std::getenv("ASTROHYBRID_DLSS_JITTER_SIGN"); value != nullptr) {
		s.jitter_sign = std::strtof(value, nullptr) < 0 ? -1.0f : 1.0f;
	}
	s.debug       = EnvIs("ASTROHYBRID_FSRFG_DEBUG", "1");
	ffxConfigureDescGlobalDebug debug {};
	debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
	debug.effectId    = FFX_API_EFFECT_ID_FRAMEGENERATION;
	debug.fpMessage   = &Message;
	debug.debugLevel  = s.debug ? FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE : FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
	(void)ffxConfigure(nullptr, &debug.header);
	s.frame_gen_active.store(true, std::memory_order_release);
	std::printf("FSR FG: frame generation on (FSR frame generation API %u.%u.%u built in, depth inverted %d, jitter sign %+.0f, %zu "
	            "device extensions)\n",
	            FFX_FRAMEGENERATION_VERSION_MAJOR, FFX_FRAMEGENERATION_VERSION_MINOR, FFX_FRAMEGENERATION_VERSION_PATCH,
	            s.depth_inverted ? 1 : 0, static_cast<double>(s.jitter_sign), s.enabled.extensions.size());
	std::fflush(stdout);
}

// ---- Frame generation. ----

bool FrameGenActive() {
	return Get().frame_gen_active.load(std::memory_order_acquire);
}

void RenderSubmitted(uint64_t frame) {
	Get().cp_frame.store(frame, std::memory_order_release);
}

uint64_t CurrentFrame() {
	return Get().cp_frame.load(std::memory_order_acquire) + 1;
}

bool CameraWanted() {
	auto& s = Get();
	return FrameGenActive() && s.camera_wanted.load(std::memory_order_acquire);
}

void SetCamera(const float* constants) {
	auto& s = Get();
	if (!CameraWanted()) {
		return;
	}
	std::scoped_lock lock(s.camera_mutex);
	std::memcpy(s.projection.data(), constants, sizeof(s.projection));
	std::memcpy(s.view.data(), constants + 16, sizeof(s.view));
	if (!s.camera_valid) {
		std::printf("FSR FG: camera projection m[5]=%.5f m[10]=%.6f m[14]=%.6f m[11]=%.1f\n",
		            static_cast<double>(s.projection[5]), static_cast<double>(s.projection[10]),
		            static_cast<double>(s.projection[14]), static_cast<double>(s.projection[11]));
		std::fflush(stdout);
	}
	s.camera_valid = true;
	s.camera_wanted.store(false, std::memory_order_release);
}

bool TagFrame(VkCommandBuffer cmd, const FrameGen::ImageInput& depth, const FrameGen::ImageInput& motion,
              const float jitter_uv[2], uint32_t width, uint32_t height) {
	auto& s = Get();
	if (!FrameGenActive() || cmd == VK_NULL_HANDLE) {
		return false;
	}
	static bool reported = false;
	if (!DepthSupported(depth.format) || ffxApiGetSurfaceFormatVK(motion.format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
	    depth.width != width || depth.height != height || motion.width != width || motion.height != height) {
		if (!reported) {
			reported = true;
			std::printf("FSR FG: inputs not usable: depth format %d %ux%u, motion format %d %ux%u, pass %ux%u\n",
			            static_cast<int>(depth.format), depth.width, depth.height, static_cast<int>(motion.format),
			            motion.width, motion.height, width, height);
			std::fflush(stdout);
		}
		return false;
	}
	const uint64_t   frame = CurrentFrame();
	std::scoped_lock lock(s.slot_mutex);
	auto&            slot = s.slots[frame % SLOT_COUNT];
	if (slot.valid && slot.frame == frame) {
		return true; // the first upscale pass of the frame
	}
	slot.valid = false;
	if (!PrepareSlot(slot, width, height, motion.format)) {
		return false;
	}
	CopyDepth(cmd, depth, slot);
	CopyMotion(cmd, motion, slot);
	const auto now  = NowNs();
	slot.frame_ms   = s.tag_ns == 0 ? 16.7f
	                                : std::clamp(static_cast<float>(static_cast<double>(now - s.tag_ns) / 1e6), 1.0f, 250.0f);
	s.tag_ns        = now;
	slot.jitter[0]  = s.jitter_sign * jitter_uv[0] * static_cast<float>(width);
	slot.jitter[1]  = s.jitter_sign * jitter_uv[1] * static_cast<float>(height);
	FillCamera(slot);
	slot.frame = frame;
	slot.valid = true;
	if (!reported) {
		reported = true;
		std::printf("FSR FG: frame inputs %ux%u, depth format %d, motion format %d\n", width, height,
		            static_cast<int>(depth.format), static_cast<int>(motion.format));
		std::fflush(stdout);
	}
	s.tags.fetch_add(1, std::memory_order_relaxed);
	return true;
}

void PresentEnd() {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	const auto       now = NowNs();
	if (s.present_ns != 0) {
		const auto interval = static_cast<double>(now - s.present_ns);
		s.interval_min      = s.intervals == 0 ? interval : std::min(s.interval_min, interval);
		s.interval_max      = std::max(s.interval_max, interval);
		s.interval_sum += interval;
		s.interval_squares += interval * interval;
		s.intervals++;
		s.interval_list.push_back(interval);
	}
	s.present_ns = now;
	s.presents++;
	Summary();
}

double ShownPerGameFrame() {
	return FrameGenActive() ? Get().shown_ratio.load(std::memory_order_relaxed) : 1.0;
}

bool Generate(VkCommandBuffer cmd, uint64_t frame, const PresentImage& real, VkImage output) {
	auto& s = Get();
	if (!FrameGenActive() || cmd == VK_NULL_HANDLE || frame == 0 || real.image == VK_NULL_HANDLE ||
	    output == VK_NULL_HANDLE) {
		return false;
	}
	std::scoped_lock lock(s.context_mutex);
	FreeRetiredContexts();
	const auto now = NowNs();
	if (s.real_ns != 0) {
		const auto interval = static_cast<double>(now - s.real_ns);
		s.real_interval_ns  = s.real_interval_ns == 0.0 ? interval : s.real_interval_ns + (interval - s.real_interval_ns) * 0.1;
	}
	s.real_ns = now;
	s.real++;

	Slot slot {};
	{
		std::scoped_lock slots(s.slot_mutex);
		const auto&      found = s.slots[frame % SLOT_COUNT];
		if (found.valid && found.frame == frame && found.depth != VK_NULL_HANDLE && found.motion != VK_NULL_HANDLE) {
			slot = found;
		}
	}
	Skip skip = Skip::Count;
	if (!slot.valid) {
		skip = Skip::NoInputs;
	} else if (ffxApiGetSurfaceFormatVK(real.format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
		skip = Skip::Format;
	} else if (!EnsureContext(real, slot.width, slot.height)) {
		skip = Skip::NoContext;
	}
	if (skip == Skip::Count) {
		ffxConfigureDescFrameGeneration config {};
		config.header.type            = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
		config.frameGenerationEnabled = true;
		config.flags                  = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY |
		               (s.debug ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW : 0u);
		config.generationRect = {0, 0, static_cast<int32_t>(real.width), static_cast<int32_t>(real.height)};
		config.frameID        = frame;
		ffxDispatchDescFrameGenerationPrepareV2 prepare {};
		std::memcpy(prepare.cameraPosition, slot.camera_position, sizeof(prepare.cameraPosition));
		std::memcpy(prepare.cameraUp, slot.camera_up, sizeof(prepare.cameraUp));
		std::memcpy(prepare.cameraRight, slot.camera_right, sizeof(prepare.cameraRight));
		std::memcpy(prepare.cameraForward, slot.camera_forward, sizeof(prepare.cameraForward));
		prepare.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
		// A gap in the frame IDs (a frame without inputs) resets the generation by itself.
		prepare.reset                   = false;
		prepare.frameID                 = frame;
		prepare.flags                   = config.flags;
		prepare.commandList             = cmd;
		prepare.renderSize              = {slot.width, slot.height};
		prepare.jitterOffset            = {slot.jitter[0], slot.jitter[1]};
		prepare.motionVectorScale       = {-static_cast<float>(slot.width), -static_cast<float>(slot.height)};
		prepare.frameTimeDelta          = slot.frame_ms;
		prepare.cameraNear              = slot.camera_near;
		prepare.cameraFar               = slot.camera_far;
		prepare.cameraFovAngleVertical  = slot.camera_fov;
		prepare.viewSpaceToMetersFactor = 1.0f;
		prepare.depth = Resource(slot.depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, slot.image_width, slot.image_height,
		                         FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		prepare.motionVectors = Resource(slot.motion, ffxApiGetSurfaceFormatVK(slot.motion_format), slot.image_width,
		                                 slot.image_height, FFX_API_RESOURCE_USAGE_READ_ONLY,
		                                 FFX_API_RESOURCE_STATE_COMPUTE_READ);
		ffxDispatchDescFrameGeneration dispatch {};
		dispatch.header.type  = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
		dispatch.commandList  = cmd;
		dispatch.presentColor = Resource(real.image, ffxApiGetSurfaceFormatVK(real.format), real.width, real.height,
		                                 FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.outputs[0]   = Resource(output, ffxApiGetSurfaceFormatVK(real.format), real.width, real.height,
		                                 FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		dispatch.numGeneratedFrames         = 1;
		dispatch.reset                      = false;
		dispatch.backbufferTransferFunction = real.hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
		                                               : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
		dispatch.minMaxLuminance[0] = 0.0f;
		dispatch.minMaxLuminance[1] = 1000.0f;
		dispatch.generationRect     = config.generationRect;
		dispatch.frameID            = frame;
		if (const auto result = ffxConfigure(&s.current.context, &config.header); result != FFX_API_RETURN_OK) {
			LogError("frame generation configure", result);
			skip = Skip::Prepare;
		} else if (const auto prepared = ffxDispatch(&s.current.context, &prepare.header);
		           prepared != FFX_API_RETURN_OK) {
			LogError("frame generation prepare", prepared);
			skip = Skip::Prepare;
		} else if (const auto generated = ffxDispatch(&s.current.context, &dispatch.header);
		           generated != FFX_API_RETURN_OK) {
			LogError("frame generation dispatch", generated);
			skip = Skip::Dispatch;
		}
	}
	const double shown = skip == Skip::Count ? 2.0 : 1.0;
	const double old   = s.shown_ratio.load(std::memory_order_relaxed);
	s.shown_ratio.store(old + (shown - old) * 0.1, std::memory_order_relaxed);
	if (skip != Skip::Count) {
		s.skips[static_cast<size_t>(skip)]++;
		return false;
	}
	s.generated_frame = frame;
	s.generated++;
	return true;
}

int64_t RealFrameDue() {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	// Half the interval between rendered frames after this one reached Generate, so the real frame
	// lands midway between generated ones; a stall (a loading hitch) is not waited out.
	const double half = std::clamp(s.real_interval_ns * 0.5, 0.0, 50e6);
	return s.real_ns + static_cast<int64_t>(half);
}

#endif

} // namespace Libs::Graphics::Fsr
