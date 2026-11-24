#include "graphics/host_gpu/renderer/fsr.h"

#include "common/emulatorConfig.h"
#include "graphics/presentation/window/windowFit.h"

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

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if KYTY_FFX
// AMD FSR SDK 2.4 (KYTY_FFX_SDK_DIR: api/include and framegeneration/include).
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <ffx_framegeneration.h>
#include <vk/ffx_api_framegeneration_vk.h>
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

#if !KYTY_FFX

uint32_t ExtraQueues(uint32_t, uint32_t) {
	return 0;
}
void OnDeviceReady(const DeviceInfo&) {
	if (FrameGenRequested()) {
		std::printf("FSR FG: not built in (KYTY_FFX_SDK_DIR)\n");
	}
}
bool FrameGenActive() {
	return false;
}
void RenderSubmitted(uint64_t) {}
uint64_t CurrentFrame() {
	return 0;
}
void PresentStart(uint64_t) {}
void PresentEnd(uint64_t) {}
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
bool CreateSwapchain(const VkSwapchainCreateInfoKHR&, VkSwapchainKHR*) {
	return false;
}
bool OwnsSwapchain(VkSwapchainKHR) {
	return false;
}
void DestroySwapchain(VkSwapchainKHR) {}
VkResult GetSwapchainImages(VkSwapchainKHR, uint32_t*, VkImage*) {
	return VK_ERROR_INITIALIZATION_FAILED;
}
VkResult AcquireNextImage(VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*) {
	return VK_ERROR_INITIALIZATION_FAILED;
}
VkResult QueuePresent(VkQueue, const VkPresentInfoKHR*) {
	return VK_ERROR_INITIALIZATION_FAILED;
}
uint64_t NoteDisplayFrame(uint64_t, VkFormat, uint32_t, uint32_t) {
	return 0;
}
bool HudlessDraw(uint64_t, uint32_t, uint32_t, bool) {
	return false;
}
bool DisplayAddress(uint64_t) {
	return false;
}
void CaptureHudless(VkCommandBuffer, VkImage, VkFormat, uint32_t, uint32_t, VkImageLayout, VkAccessFlags, uint64_t) {}
void HudlessUnavailable() {}
void SetPresentHudless(uint64_t) {}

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

// HUD-less colour: an image of the swapchain's size and format, or the copy of a display buffer in
// the presenter's frame format it is scaled from.
struct HudImage {
	VkImage        image  = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	uint32_t       width = 0, height = 0;
	VkFormat       format  = VK_FORMAT_UNDEFINED;
	uint64_t       serial  = 0; // the token of the copy it holds (0: none)
	uint64_t       address = 0; // the display buffer it was taken from
};
constexpr uint32_t HUD_COUNT = 4;

// A run of draws into one colour target, for the log's description of the end of a frame.
struct HudRun {
	uint64_t address = 0;
	uint32_t width = 0, height = 0;
	uint32_t opaque = 0, blended = 0;
	bool     display = false;
	bool     copy    = false;
};
constexpr uint32_t HUD_RUNS = 10;

enum class Skip : uint32_t { NoInputs, Repeat, NoContext, Prepare, Dispatch, Larger, Count };
constexpr std::array<const char*, static_cast<size_t>(Skip::Count)> SKIP_NAMES {"no-inputs", "repeat", "no-context",
                                                                               "prepare", "dispatch", "above-display"};

struct State {
	// Library.
	bool                 library_tried = false;
	HMODULE              module        = nullptr;
	PfnFfxCreateContext  create        = nullptr;
	PfnFfxDestroyContext destroy       = nullptr;
	PfnFfxConfigure      configure     = nullptr;
	PfnFfxQuery          query         = nullptr;
	PfnFfxDispatch       dispatch      = nullptr;

	// Device.
	DeviceInfo        device;
	bool              depth_inverted = false;
	float             jitter_sign    = 1.0f;
	bool              async          = true;
	bool              debug          = false;
	std::atomic<bool> frame_gen_active {false};

	// Swapchain and frame generation contexts (context_mutex).
	std::mutex                                     context_mutex;
	ffxCreateContextDescFrameGenerationSwapChainVK        swapchain_desc {};
	ffxCreateContextDescFrameGenerationSwapChainVersionVK swapchain_version {};
	ffxContext                                     swapchain_context = nullptr;
	VkSwapchainKHR                                 swapchain         = VK_NULL_HANDLE;
	ffxQueryDescSwapchainReplacementFunctionsVK    functions {};
	VkExtent2D                                     display {};
	VkFormat                                       display_format = VK_FORMAT_UNDEFINED;
	bool                                           display_hdr    = false;
	ffxCreateBackendVKDesc                         frame_gen_backend {};
	ffxCreateContextDescFrameGeneration            frame_gen_desc {};
	ffxCreateContextDescFrameGenerationVersion     frame_gen_version {};
	ffxContext                                     frame_gen_context = nullptr;
	bool                                           frame_gen_failed  = false;
	bool                                           frame_gen_versions_queried = false;
	bool                                           cap_render_to_display      = false;
	std::vector<uint64_t>                          frame_gen_version_ids;
	std::vector<std::string>                       frame_gen_version_names;
	bool                                           first_configure   = true;
	uint64_t                                       configured_frame  = 0;
	uint64_t                                       generated_frame   = 0;
	bool                                           present_generated = false;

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

	// HUD-less colour. Render thread (under the render mutex) unless noted.
	bool                            hud_enabled = true;
	std::atomic<uint32_t>           hud_display_width {0}, hud_display_height {0}, hud_display_format {0};
	std::array<uint64_t, 4>         hud_addresses {}; // the display buffers flipped lately
	uint32_t                        hud_address_next = 0;
	VkFormat                        hud_frame_format = VK_FORMAT_UNDEFINED; // the presenter's frame
	uint32_t                        hud_frame_width = 0, hud_frame_height = 0;
	uint64_t                        hud_opaque_address = 0; // since the last flip: an unblended draw there
	bool                            hud_tried          = false;
	uint64_t                        hud_captured       = 0; // since the last flip: the copy's token
	uint64_t                        hud_captured_address = 0;
	std::mutex                      hud_mutex; // the ring's entries (render and present threads)
	std::array<HudImage, HUD_COUNT> hud_ring {};
	uint32_t                        hud_next   = 0;
	uint64_t                        hud_serial = 0;
	HudImage                        hud_source;
	std::vector<HudImage>           hud_retired; // replaced by another size; freed with the process
	HudImage                        present_hud; // present thread: the next present's
	std::atomic<uint64_t>           hud_copies {0}, hud_unavailable {0};
	uint64_t                        hud_used = 0; // context_mutex
	std::array<HudRun, HUD_RUNS>    hud_runs {};
	uint32_t                        hud_run_total = 0;
	std::array<uint64_t, 16>        hud_tails {}; // frame ends already described in the log
	uint32_t                        hud_tail_count = 0;

	// Camera (camera_mutex).
	std::mutex            camera_mutex;
	std::atomic<bool>     camera_wanted {true};
	bool                  camera_valid = false;
	std::array<float, 16> projection {};
	std::array<float, 16> view {};

	// Statistics (present thread, except the atomics).
	std::atomic<uint64_t>                                  tags {0};
	uint64_t                                               presents = 0, generated = 0;
	std::array<uint64_t, static_cast<size_t>(Skip::Count)> skips {};
	std::atomic<double>                                    shown_ratio {1.0};
	int64_t                                                print_ns = 0;
	uint32_t                                               errors_logged = 0;
};

State& Get() {
	static State state;
	return state;
}

thread_local int t_queue_locked = 0;

// The game queue is externally synchronized by GraphicContext::queue_mutex.
struct QueueScope {
	QueueScope() {
		if (t_queue_locked++ == 0 && Get().device.queue_lock != nullptr) {
			Get().device.queue_lock(true);
		}
	}
	~QueueScope() {
		if (--t_queue_locked == 0 && Get().device.queue_lock != nullptr) {
			Get().device.queue_lock(false);
		}
	}
	QueueScope(const QueueScope&)            = delete;
	QueueScope& operator=(const QueueScope&) = delete;
};

VkResult SubmitGameQueue(uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
	QueueScope lock;
	return VULKAN_HPP_DEFAULT_DISPATCHER.vkQueueSubmit(Get().device.game_queue, count, submits, fence);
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

std::string ModuleFolder() {
	HMODULE self = nullptr;
	char    path[MAX_PATH] {};
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCSTR>(&ModuleFolder), &self) == 0 ||
	    GetModuleFileNameA(self, path, MAX_PATH) == 0) {
		return ".";
	}
	std::string text(path);
	const auto  slash = text.find_last_of("\\/");
	return slash == std::string::npos ? std::string(".") : text.substr(0, slash);
}

bool LoadFfx() {
	auto& s = Get();
	if (s.library_tried) {
		return s.dispatch != nullptr;
	}
	s.library_tried        = true;
	const char*       path = std::getenv("ASTROHYBRID_FSR_PATH");
	const std::string folder = path != nullptr && path[0] != '\0' ? std::string(path) : ModuleFolder();
	const std::string dll    = folder + "\\amd_fidelityfx_loader_vk.dll";
	// The effect itself: the loader looks for it next to the game's executable and next to itself.
	const std::string effect = folder + "\\amd_fidelityfx_framegeneration_vk.dll";
	if (GetFileAttributesA(effect.c_str()) == INVALID_FILE_ATTRIBUTES) {
		std::printf("FSR FG: %s is missing: off\n", effect.c_str());
		std::fflush(stdout);
		return false;
	}
	// The same loader as FSR upscaling (fsr.inc) when both are on: one module, separate contexts.
	s.module = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (s.module == nullptr) {
		std::printf("FSR FG: cannot load %s (%lu): off\n", dll.c_str(), GetLastError());
		std::fflush(stdout);
		return false;
	}
	const auto symbol = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(s.module, name)); };
	s.create    = reinterpret_cast<PfnFfxCreateContext>(symbol("ffxCreateContext"));
	s.destroy   = reinterpret_cast<PfnFfxDestroyContext>(symbol("ffxDestroyContext"));
	s.configure = reinterpret_cast<PfnFfxConfigure>(symbol("ffxConfigure"));
	s.query     = reinterpret_cast<PfnFfxQuery>(symbol("ffxQuery"));
	auto dispatch = reinterpret_cast<PfnFfxDispatch>(symbol("ffxDispatch"));
	if (s.create == nullptr || s.destroy == nullptr || s.configure == nullptr || s.query == nullptr ||
	    dispatch == nullptr) {
		std::printf("FSR FG: %s lacks an entry point: off\n", dll.c_str());
		std::fflush(stdout);
		return false;
	}
	s.dispatch = dispatch;
	if (const char* value = std::getenv("ASTROHYBRID_FSR_DEPTH_INVERTED"); value != nullptr) {
		s.depth_inverted = std::strcmp(value, "0") != 0;
	} else if (const char* dlss = std::getenv("ASTROHYBRID_DLSS_DEPTH_INVERTED"); dlss != nullptr) {
		s.depth_inverted = std::strcmp(dlss, "0") != 0;
	}
	if (const char* value = std::getenv("ASTROHYBRID_DLSS_JITTER_SIGN"); value != nullptr) {
		s.jitter_sign = std::strtof(value, nullptr) < 0 ? -1.0f : 1.0f;
	}
	s.async       = !EnvIs("ASTROHYBRID_FSRFG_ASYNC", "0");
	s.debug       = EnvIs("ASTROHYBRID_FSRFG_DEBUG", "1");
	s.hud_enabled = !EnvIs("ASTROHYBRID_FSRFG_HUD", "0");
	ffxConfigureDescGlobalDebug debug {};
	debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
	debug.effectId    = FFX_API_EFFECT_ID_FRAMEGENERATION;
	debug.fpMessage   = &Message;
	debug.debugLevel  = s.debug ? FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE : FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
	const auto debug_result = s.configure(nullptr, &debug.header);
	if (s.debug) {
		std::printf("FSR FG: runtime messages configured (%u)\n", static_cast<unsigned>(debug_result));
	}
	std::printf("FSR FG: %s loaded (depth inverted %d, jitter sign %+.0f)\n", dll.c_str(), s.depth_inverted ? 1 : 0,
	            static_cast<double>(s.jitter_sign));
	std::fflush(stdout);
	return true;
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

// ---- HUD-less colour. ----

// The image in this format and size. A replaced image is retired, not destroyed: a submitted
// command buffer may still use it.
bool EnsureHudImage(HudImage& image, VkFormat format, uint32_t width, uint32_t height) {
	auto& s = Get();
	if (image.image != VK_NULL_HANDLE && image.format == format && image.width == width && image.height == height) {
		return true;
	}
	if (image.image != VK_NULL_HANDLE) {
		s.hud_retired.push_back(image);
	}
	image = {};
	if (!CreateImage(format, width, height, image.image, image.memory)) {
		image = {};
		return false;
	}
	image.format = format;
	image.width  = width;
	image.height = height;
	return true;
}

// Once per kind of frame end: the last colour targets drawn into before the flip, with their
// unblended (o) and blended (b) draws, the display buffers (D) and where the copy was taken.
void LogFrameTail(uint64_t address, uint32_t width, uint32_t height, bool copied) {
	auto&          s     = Get();
	const uint32_t first = s.hud_run_total > HUD_RUNS ? s.hud_run_total - HUD_RUNS : 0;
	uint64_t       hash  = 1469598103934665603ull;
	const auto     mix   = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
	for (uint32_t i = first; i < s.hud_run_total; i++) {
		const auto& run = s.hud_runs[i % HUD_RUNS];
		mix((static_cast<uint64_t>(run.width) << 32) | run.height);
		mix((run.display ? 1u : 0u) | (run.opaque != 0 ? 2u : 0u) | (run.blended != 0 ? 4u : 0u) | (run.copy ? 8u : 0u));
	}
	mix(copied ? 3 : 2);
	for (uint32_t i = 0; i < s.hud_tail_count; i++) {
		if (s.hud_tails[i] == hash) {
			return;
		}
	}
	if (s.hud_tail_count >= s.hud_tails.size()) {
		return;
	}
	s.hud_tails[s.hud_tail_count++] = hash;
	std::string text;
	for (uint32_t i = first; i < s.hud_run_total; i++) {
		const auto& run = s.hud_runs[i % HUD_RUNS];
		char        part[96];
		std::snprintf(part, sizeof(part), "%s%s%ux%u o%u b%u%s", text.empty() ? "" : " > ", run.display ? "D " : "",
		              run.width, run.height, run.opaque, run.blended, run.copy ? " (copy)" : "");
		text += part;
	}
	std::printf("FSR FG: frame end before the flip of %llx (%ux%u), HUD-less copy %s: %s\n",
	            static_cast<unsigned long long>(address), width, height, copied ? "taken" : "not taken",
	            text.empty() ? "no draws" : text.c_str());
	std::fflush(stdout);
}

void LogError(const char* what, ffxReturnCode_t code) {
	auto& s = Get();
	if (s.errors_logged < 40) {
		s.errors_logged++;
		std::printf("FSR FG: %s failed (%u)\n", what, static_cast<unsigned>(code));
		std::fflush(stdout);
	}
}

// ---- Frame generation (context_mutex held). ----

// Frame generation is turned off on the swapchain first (that waits for the interpolation and
// composition work that uses the context), then the context is destroyed.
void DestroyFrameGenContext() {
	auto& s = Get();
	if (s.frame_gen_context != nullptr) {
		ffxConfigureDescFrameGeneration off {};
		off.header.type            = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
		off.swapChain              = reinterpret_cast<void*>(s.swapchain);
		off.frameGenerationEnabled = false;
		(void)s.configure(&s.frame_gen_context, &off.header);
		(void)s.destroy(&s.frame_gen_context, nullptr);
		s.frame_gen_context = nullptr;
	}
}

void EnsureFrameGenContext(uint32_t render_width, uint32_t render_height) {
	auto& s = Get();
	if (s.swapchain_context == nullptr || s.frame_gen_failed) {
		return;
	}
	if (s.frame_gen_context != nullptr && g_ffx_descriptor_failures.load() != 0) {
		// FSR failed to allocate descriptor sets after its context was created: stop before it hangs.
		QueueScope                                               queue;
		ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait {};
		wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
		(void)s.dispatch(&s.swapchain_context, &wait.header);
		DestroyFrameGenContext();
		s.frame_gen_failed = true;
		std::printf("FSR FG: FSR could not allocate descriptor sets while running; frame generation off\n");
		std::fflush(stdout);
		return;
	}
	// A context for a render size above the display size (the game's 3840x2160 menu passes in a
	// smaller window) is asked for as before. If creating one fails, the display size is the cap
	// from then on instead of turning generation off for the session: larger frames are shown as
	// they are (Skip::Larger).
	if (s.cap_render_to_display && (render_width > s.display.width || render_height > s.display.height)) {
		return;
	}
	const uint32_t max_width  = s.cap_render_to_display ? s.display.width : std::max(s.display.width, render_width);
	const uint32_t max_height = s.cap_render_to_display ? s.display.height : std::max(s.display.height, render_height);
	if (s.frame_gen_context != nullptr && s.frame_gen_desc.maxRenderSize.width >= render_width &&
	    s.frame_gen_desc.maxRenderSize.height >= render_height) {
		return;
	}
	if (s.frame_gen_context != nullptr) {
		// A larger render size: nothing of the old context may be in flight.
		QueueScope                                           queue;
		ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait {};
		wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
		(void)s.dispatch(&s.swapchain_context, &wait.header);
		DestroyFrameGenContext();
	}
	s.frame_gen_backend                                = {};
	s.frame_gen_backend.header.type                    = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	s.frame_gen_backend.deviceContext.vkDevice         = s.device.device;
	s.frame_gen_backend.deviceContext.vkPhysicalDevice = s.device.physical_device;
	s.frame_gen_backend.deviceContext.vkDeviceProcAddr = &DeviceProcAddr;

	// The runtime may offer several frame generation versions; the newest can need hardware other
	// vendors lack (context creation then fails with FFX_API_RETURN_ERROR_RUNTIME_ERROR, as on Intel
	// Arc). Each offered version is tried, newest first; ASTROHYBRID_FSRFG_VERSION=<prefix> picks
	// one (e.g. "3.1"). Without async workload support last, for drivers that refuse it.
	if (!s.frame_gen_versions_queried) {
		s.frame_gen_versions_queried = true;
		uint64_t                count = 0;
		ffxQueryDescGetVersions query {};
		query.header.type    = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		query.device         = &s.frame_gen_backend.deviceContext;
		query.outputCount    = &count;
		if (s.query != nullptr && s.query(nullptr, &query.header) == FFX_API_RETURN_OK && count > 0) {
			std::vector<uint64_t>    ids(count);
			std::vector<const char*> names(count);
			query.versionIds   = ids.data();
			query.versionNames = names.data();
			(void)s.query(nullptr, &query.header);
			const char* wanted = std::getenv("ASTROHYBRID_FSRFG_VERSION");
			std::string offered;
			for (uint64_t i = 0; i < count; i++) {
				const std::string name = names[i] != nullptr ? names[i] : "?";
				offered += (i == 0 ? "" : ", ") + name;
				if (wanted != nullptr && wanted[0] != '\0' && std::strcmp(wanted, "auto") != 0 &&
				    name.compare(0, std::strlen(wanted), wanted) != 0) {
					continue;
				}
				s.frame_gen_version_ids.push_back(ids[i]);
				s.frame_gen_version_names.push_back(name);
			}
			std::printf("FSR FG: frame generation versions offered: %s (ASTROHYBRID_FSRFG_VERSION=%s)\n",
			            offered.c_str(), wanted != nullptr ? wanted : "auto");
		} else {
			std::printf("FSR FG: the runtime lists no frame generation versions; using its default\n");
		}
		std::fflush(stdout);
	}

	struct Attempt {
		int  version; // index into frame_gen_version_ids, -1: the runtime's default
		bool async_workload;
	};
	std::vector<Attempt> attempts;
	if (s.frame_gen_version_ids.empty()) {
		attempts.push_back({-1, true});
	}
	for (size_t i = 0; i < s.frame_gen_version_ids.size(); i++) {
		attempts.push_back({static_cast<int>(i), true});
	}
	const size_t with_async = attempts.size();
	for (size_t i = 0; i < with_async; i++) {
		attempts.push_back({attempts[i].version, false});
	}

	ffxReturnCode_t    result = FFX_API_RETURN_ERROR;
	ffxOverrideVersion override_version {};
	for (const auto& attempt: attempts) {
		// Since SDK 2.1 the version structure is required (without it the newer API is refused).
		s.frame_gen_version              = {};
		s.frame_gen_version.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
		s.frame_gen_version.header.pNext = &s.frame_gen_backend.header;
		s.frame_gen_version.version      = FFX_FRAMEGENERATION_VERSION;
		s.frame_gen_backend.header.pNext = nullptr;
		if (attempt.version >= 0) {
			override_version             = {};
			override_version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
			override_version.versionId   = s.frame_gen_version_ids[static_cast<size_t>(attempt.version)];
			s.frame_gen_backend.header.pNext = &override_version.header;
		}
		s.frame_gen_desc              = {};
		s.frame_gen_desc.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		s.frame_gen_desc.header.pNext = &s.frame_gen_version.header;
		s.frame_gen_desc.flags = (attempt.async_workload ? FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT : 0u) |
		                         FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
		                         (s.depth_inverted ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
		                         (s.display_hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
		                         (s.debug ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0u);
		s.frame_gen_desc.displaySize      = {s.display.width, s.display.height};
		s.frame_gen_desc.maxRenderSize    = {max_width, max_height};
		s.frame_gen_desc.backBufferFormat = ffxApiGetSurfaceFormatVK(s.display_format);
		s.frame_gen_context               = nullptr;
		g_ffx_descriptor_failures.store(0);
		result = s.create(&s.frame_gen_context, &s.frame_gen_desc.header, nullptr);
		const char* name = attempt.version >= 0 ? s.frame_gen_version_names[static_cast<size_t>(attempt.version)].c_str()
		                                        : "default";
		if (result == FFX_API_RETURN_OK) {
			std::printf("FSR FG: frame generation version %s%s\n", name,
			            attempt.async_workload ? "" : " (without async workload support)");
			s.async = s.async && attempt.async_workload;
			break;
		}
		std::printf("FSR FG: frame generation version %s%s could not be created (%u)\n", name,
		            attempt.async_workload ? "" : " without async workload support", static_cast<unsigned>(result));
		std::fflush(stdout);
	}
	s.frame_gen_backend.header.pNext = nullptr; // override_version goes out of scope
	if (result == FFX_API_RETURN_OK && g_ffx_descriptor_failures.load() != 0) {
		// Created, but without all of its descriptor sets: its dispatches would hang the GPU.
		std::printf("FSR FG: FSR could not allocate %u descriptor set(s) (driver memory); dropping the context\n",
		            g_ffx_descriptor_failures.load());
		DestroyFrameGenContext();
		result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
	}
	if (result != FFX_API_RETURN_OK && !s.cap_render_to_display &&
	    (max_width > s.display.width || max_height > s.display.height)) {
		s.frame_gen_context     = nullptr;
		s.cap_render_to_display = true;
		std::printf("FSR FG: frame generation context creation failed (%u) for display %ux%u, render up to %ux%u; "
		            "trying again at the display size (larger frames shown without generation)\n",
		            static_cast<unsigned>(result), s.display.width, s.display.height, max_width, max_height);
	} else if (result != FFX_API_RETURN_OK) {
		s.frame_gen_context = nullptr;
		s.frame_gen_failed  = true;
		std::printf("FSR FG: frame generation context creation failed (%u) for display %ux%u, render up to %ux%u: off\n",
		            static_cast<unsigned>(result), s.display.width, s.display.height, max_width, max_height);
	} else {
		s.first_configure = true;
		std::printf("FSR FG: FSR allocated %u descriptor sets so far (largest set layout: %u descriptors)\n",
		            g_ffx_sets_allocated.load(), g_ffx_largest_layout.load());
		std::printf("FSR FG: frame generation context created, display %ux%u (format %d%s), render up to %ux%u, %s\n",
		            s.display.width, s.display.height, static_cast<int>(s.display_format), s.display_hdr ? ", HDR" : "",
		            max_width, max_height, s.async ? "async compute queue" : "game queue");
	}
	std::fflush(stdout);
}

// Without inputs for the presented frame the swapchain still shows whatever is in the output:
// the real frame again.
void CopyPresentColor(const ffxDispatchDescFrameGeneration& params) {
	auto&      d      = VULKAN_HPP_DEFAULT_DISPATCHER;
	const auto cmd    = static_cast<VkCommandBuffer>(params.commandList);
	const auto source = reinterpret_cast<VkImage>(params.presentColor.resource);
	const auto target = reinterpret_cast<VkImage>(params.outputs[0].resource);
	if (cmd == VK_NULL_HANDLE || source == VK_NULL_HANDLE || target == VK_NULL_HANDLE) {
		return;
	}
	Barrier(cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	VkImageCopy region {};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent         = {params.presentColor.description.width, params.presentColor.description.height, 1};
	d.vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
	Barrier(cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
}

// The swapchain's frame-generation callback: called inside QueuePresent on the present thread,
// with the command buffer the interpolation is submitted in.
ffxReturnCode_t FrameGenerationCallback(ffxDispatchDescFrameGeneration* params, void*) {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	Skip             skip  = Skip::Count;
	Slot             frame {};
	if (s.frame_gen_context == nullptr) {
		skip = Skip::NoContext;
	} else if (params->frameID == s.generated_frame) {
		skip = Skip::Repeat;
	} else {
		std::scoped_lock slots(s.slot_mutex);
		const auto&      slot = s.slots[params->frameID % SLOT_COUNT];
		if (slot.valid && slot.frame == params->frameID && slot.depth != VK_NULL_HANDLE &&
		    slot.motion != VK_NULL_HANDLE &&
		    (slot.width > s.frame_gen_desc.maxRenderSize.width || slot.height > s.frame_gen_desc.maxRenderSize.height)) {
			skip = Skip::Larger;
		} else if (slot.valid && slot.frame == params->frameID && slot.depth != VK_NULL_HANDLE &&
		           slot.motion != VK_NULL_HANDLE) {
			frame = slot;
		} else {
			skip = Skip::NoInputs;
		}
	}
	if (skip == Skip::Count) {
		ffxDispatchDescFrameGenerationPrepareV2 prepare {};
		std::memcpy(prepare.cameraPosition, frame.camera_position, sizeof(prepare.cameraPosition));
		std::memcpy(prepare.cameraUp, frame.camera_up, sizeof(prepare.cameraUp));
		std::memcpy(prepare.cameraRight, frame.camera_right, sizeof(prepare.cameraRight));
		std::memcpy(prepare.cameraForward, frame.camera_forward, sizeof(prepare.cameraForward));
		prepare.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
		// A gap in the frame IDs (a frame without inputs) resets the generation by itself.
		prepare.reset                   = false;
		prepare.frameID                 = params->frameID;
		prepare.flags                   = s.debug ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW : 0u;
		prepare.commandList             = params->commandList;
		prepare.renderSize              = {frame.width, frame.height};
		prepare.jitterOffset            = {frame.jitter[0], frame.jitter[1]};
		prepare.motionVectorScale       = {-static_cast<float>(frame.width), -static_cast<float>(frame.height)};
		prepare.frameTimeDelta          = frame.frame_ms;
		prepare.cameraNear              = frame.camera_near;
		prepare.cameraFar               = frame.camera_far;
		prepare.cameraFovAngleVertical  = frame.camera_fov;
		prepare.viewSpaceToMetersFactor = 1.0f;
		prepare.depth = Resource(frame.depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, frame.image_width, frame.image_height,
		                         FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		prepare.motionVectors = Resource(frame.motion, ffxApiGetSurfaceFormatVK(frame.motion_format),
		                                 frame.image_width, frame.image_height, FFX_API_RESOURCE_USAGE_READ_ONLY,
		                                 FFX_API_RESOURCE_STATE_COMPUTE_READ);
		if (const auto result = s.dispatch(&s.frame_gen_context, &prepare.header); result != FFX_API_RETURN_OK) {
			LogError("frame generation prepare", result);
			skip = Skip::Prepare;
		} else if (const auto generated = s.dispatch(&s.frame_gen_context, &params->header);
		           generated != FFX_API_RETURN_OK) {
			LogError("frame generation dispatch", generated);
			skip = Skip::Dispatch;
		}
	}
	if (skip != Skip::Count) {
		s.skips[static_cast<size_t>(skip)]++;
		CopyPresentColor(*params);
	} else {
		s.generated_frame   = params->frameID;
		s.present_generated = true;
		s.generated++;
	}
	return FFX_API_RETURN_OK;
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

void Summary() {
	auto&      s   = Get();
	const auto now = NowNs();
	if (s.print_ns == 0) {
		s.print_ns = now;
		return;
	}
	if (now - s.print_ns < 10'000'000'000LL) {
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
		last = s.slots[s.configured_frame % SLOT_COUNT];
	}
	uint64_t video_used = 0, video_budget = 0;
	VideoMemory(video_used, video_budget);
	std::printf("FSR FG 10s: %llu game presents, %llu generated (%.2f shown per game frame) | not generated:%s | "
	            "inputs %llu, %ux%u, jitter %.3f %.3f px, frame %.1f ms, camera near %.3f far %.1f vfov %.1f deg | "
	            "HUD-less: %llu copies, %llu used, %llu unavailable | FSR descriptor sets %u | video memory %llu of %llu MiB\n",
	            static_cast<unsigned long long>(s.presents), static_cast<unsigned long long>(s.generated),
	            s.presents == 0 ? 1.0 : 1.0 + static_cast<double>(s.generated) / static_cast<double>(s.presents),
	            text.empty() ? " none" : text.c_str(),
	            static_cast<unsigned long long>(s.tags.exchange(0, std::memory_order_relaxed)), last.width, last.height,
	            static_cast<double>(last.jitter[0]), static_cast<double>(last.jitter[1]),
	            static_cast<double>(last.frame_ms), static_cast<double>(last.camera_near),
	            static_cast<double>(last.camera_far), static_cast<double>(last.camera_fov) * 57.29577951308232,
	            static_cast<unsigned long long>(s.hud_copies.exchange(0, std::memory_order_relaxed)),
	            static_cast<unsigned long long>(s.hud_used),
	            static_cast<unsigned long long>(s.hud_unavailable.exchange(0, std::memory_order_relaxed)),
	            g_ffx_sets_allocated.load(), static_cast<unsigned long long>(video_used >> 20), static_cast<unsigned long long>(video_budget >> 20));
	std::fflush(stdout);
	s.hud_used = 0;
	s.presents = s.generated = 0;
	s.skips                  = {};
}

} // namespace

// ---- Device. ----

uint32_t ExtraQueues(uint32_t family_queue_count, uint32_t used) {
	if (!FrameGenRequested()) {
		return 0;
	}
	if (family_queue_count < used + 3) {
		std::printf("FSR FG: frame generation needs 3 more queues of the graphics family (it has %u, %u in use): off\n",
		            family_queue_count, used);
		std::fflush(stdout);
		return 0;
	}
	return 3;
}

void OnDeviceReady(const DeviceInfo& info) {
	auto& s  = Get();
	s.device = info;
	if (!FrameGenRequested()) {
		return;
	}
	if (!LoadFfx()) {
		return;
	}
	if (FrameGenRequested()) {
		if (info.extra_count == 3) {
			s.frame_gen_active.store(true, std::memory_order_release);
			std::printf("FSR FG: frame generation on, queues %p (game, family %u) %p %p %p (family %u)\n",
			            reinterpret_cast<void*>(info.game_queue), info.queue_family,
			            reinterpret_cast<void*>(info.extra_queues[0]), reinterpret_cast<void*>(info.extra_queues[1]),
			            reinterpret_cast<void*>(info.extra_queues[2]), info.extra_families[0]);
			// Queues of another family: the interpolation reads Kyty's images, which belong to the
			// graphics family, so it runs on the game queue unless ASTROHYBRID_FSRFG_ASYNC=1.
			if (info.extra_families[0] != info.queue_family && !EnvIs("ASTROHYBRID_FSRFG_ASYNC", "1") && s.async) {
				s.async = false;
				std::printf("FSR FG: interpolation on the game queue (FSR's queues are of another family; "
				            "ASTROHYBRID_FSRFG_ASYNC=1 to try async compute)\n");
			}
		} else {
			std::printf("FSR FG: frame generation off (no extra queues)\n");
		}
		std::fflush(stdout);
	}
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

void PresentStart(uint64_t frame) {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	s.present_generated = false;
	if (s.swapchain_context == nullptr || frame == 0 || frame == s.configured_frame) {
		return; // a present without a new frame keeps the last configuration
	}
	uint32_t render_width = 0, render_height = 0;
	{
		std::scoped_lock slots(s.slot_mutex);
		const auto&      slot = s.slots[frame % SLOT_COUNT];
		if (slot.valid && slot.frame == frame) {
			render_width  = slot.width;
			render_height = slot.height;
		}
	}
	if (render_width != 0) {
		EnsureFrameGenContext(render_width, render_height);
	}
	if (s.frame_gen_context == nullptr) {
		return;
	}
	ffxConfigureDescFrameGeneration config {};
	config.header.type             = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
	config.swapChain               = reinterpret_cast<void*>(s.swapchain);
	config.frameGenerationCallback = &FrameGenerationCallback;
	config.frameGenerationEnabled  = true;
	config.allowAsyncWorkloads     = s.async;
	config.flags = s.debug ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW | FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES
	                       : 0u;
	config.onlyPresentGenerated = false;
	config.generationRect       = {0, 0, static_cast<int32_t>(s.display.width), static_cast<int32_t>(s.display.height)};
	config.frameID              = frame;
	// The presented frame without its HUD (fsr.h), when one was taken for it at this size.
	const auto hud = std::exchange(s.present_hud, HudImage {});
	if (hud.image != VK_NULL_HANDLE && hud.width == s.display.width && hud.height == s.display.height &&
	    hud.format == s.display_format) {
		config.HUDLessColor = Resource(hud.image, ffxApiGetSurfaceFormatVK(hud.format), hud.width, hud.height,
		                               FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		s.hud_used++;
	}
	ffxReturnCode_t result      = FFX_API_RETURN_OK;
	if (s.first_configure) {
		// Turning interpolation on waits for the queues to be idle.
		QueueScope queue;
		result = s.configure(&s.frame_gen_context, &config.header);
	} else {
		result = s.configure(&s.frame_gen_context, &config.header);
	}
	if (result != FFX_API_RETURN_OK) {
		LogError("frame generation configure", result);
		return;
	}
	s.first_configure  = false;
	s.configured_frame = frame;
}

void PresentEnd(uint64_t) {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	if (s.swapchain_context == nullptr) {
		return;
	}
	s.presents++;
	const double shown = s.present_generated ? 2.0 : 1.0;
	const double old   = s.shown_ratio.load(std::memory_order_relaxed);
	s.shown_ratio.store(old + (shown - old) * 0.1, std::memory_order_relaxed);
	Summary();
}

double ShownPerGameFrame() {
	return FrameGenActive() ? Get().shown_ratio.load(std::memory_order_relaxed) : 1.0;
}

// ---- Swapchain. ----

bool CreateSwapchain(const VkSwapchainCreateInfoKHR& info, VkSwapchainKHR* swapchain) {
	auto& s = Get();
	if (!FrameGenActive() || swapchain == nullptr) {
		return false;
	}
	std::scoped_lock lock(s.context_mutex);
	if (s.swapchain_context != nullptr) {
		std::printf("FSR FG: a second swapchain is created normally\n");
		return false;
	}
	const auto queue = [&](VkQueue handle, uint32_t family, PFN_vkQueueSubmitFFXAPI submit) {
		VkQueueInfoFFXAPI q {};
		q.queue       = handle;
		q.familyIndex = family;
		q.submitFunc  = submit;
		return q;
	};
	VkSwapchainKHR handle              = VK_NULL_HANDLE;
	s.swapchain_desc                   = {};
	s.swapchain_desc.header.type       = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
	s.swapchain_desc.physicalDevice    = s.device.physical_device;
	s.swapchain_desc.device            = s.device.device;
	s.swapchain_desc.swapchain         = &handle;
	s.swapchain_desc.allocator         = nullptr;
	s.swapchain_desc.createInfo        = info;
	s.swapchain_desc.gameQueue         = queue(s.device.game_queue, s.device.queue_family, &SubmitGameQueue);
	s.swapchain_desc.asyncComputeQueue = queue(s.device.extra_queues[0], s.device.extra_families[0], nullptr);
	s.swapchain_desc.presentQueue      = queue(s.device.extra_queues[1], s.device.extra_families[1], nullptr);
	s.swapchain_desc.imageAcquireQueue = queue(s.device.extra_queues[2], s.device.extra_families[2], nullptr);
	s.swapchain_version                = {};
	s.swapchain_version.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
	s.swapchain_version.version        = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
	s.swapchain_desc.header.pNext      = &s.swapchain_version.header;
	ffxReturnCode_t result             = FFX_API_RETURN_OK;
	{
		QueueScope queue_lock;
		result = s.create(&s.swapchain_context, &s.swapchain_desc.header, nullptr);
	}
	s.swapchain_desc.swapchain = nullptr;
	if (result != FFX_API_RETURN_OK || handle == VK_NULL_HANDLE) {
		s.swapchain_context = nullptr;
		std::printf("FSR FG: frame generation swapchain creation failed (%u): normal swapchain\n",
		            static_cast<unsigned>(result));
		std::fflush(stdout);
		return false;
	}
	s.functions             = {};
	s.functions.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
	result                  = s.query(&s.swapchain_context, &s.functions.header);
	if (result != FFX_API_RETURN_OK || s.functions.pOutGetSwapchainImagesKHR == nullptr ||
	    s.functions.pOutAcquireNextImageKHR == nullptr || s.functions.pOutQueuePresentKHR == nullptr) {
		std::printf("FSR FG: swapchain replacement functions unavailable (%u): normal swapchain\n",
		            static_cast<unsigned>(result));
		std::fflush(stdout);
		QueueScope queue_lock;
		(void)s.destroy(&s.swapchain_context, nullptr);
		s.swapchain_context = nullptr;
		return false;
	}
	s.swapchain        = handle;
	s.display          = info.imageExtent;
	s.display_format   = info.imageFormat;
	s.display_hdr      = info.imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	s.frame_gen_failed = false;
	s.configured_frame = 0;
	s.generated_frame  = 0;
	s.hud_display_width.store(info.imageExtent.width, std::memory_order_relaxed);
	s.hud_display_height.store(info.imageExtent.height, std::memory_order_relaxed);
	s.hud_display_format.store(static_cast<uint32_t>(info.imageFormat), std::memory_order_release);
	*swapchain         = handle;
	std::printf("FSR FG: frame generation swapchain %ux%u, format %d, %u images, present mode %d\n", info.imageExtent.width,
	            info.imageExtent.height, static_cast<int>(info.imageFormat), info.minImageCount,
	            static_cast<int>(info.presentMode));
	std::fflush(stdout);
	return true;
}

bool OwnsSwapchain(VkSwapchainKHR swapchain) {
	auto& s = Get();
	return swapchain != VK_NULL_HANDLE && s.swapchain == swapchain;
}

void DestroySwapchain(VkSwapchainKHR swapchain) {
	auto&            s = Get();
	std::scoped_lock lock(s.context_mutex);
	if (s.swapchain_context == nullptr || s.swapchain != swapchain) {
		return;
	}
	QueueScope queue_lock;
	ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait {};
	wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
	(void)s.dispatch(&s.swapchain_context, &wait.header);
	DestroyFrameGenContext();
	(void)s.destroy(&s.swapchain_context, nullptr);
	s.swapchain_context = nullptr;
	// SDK 2.x: the swapchain handle outlives its context and is destroyed through the replacement
	// function afterwards (its context argument is unused).
	if (s.functions.pOutDestroySwapchainFFXAPI != nullptr) {
		s.functions.pOutDestroySwapchainFFXAPI(s.device.device, swapchain, nullptr, nullptr);
	}
	s.functions         = {};
	s.swapchain         = VK_NULL_HANDLE;
	s.configured_frame  = 0;
	s.generated_frame   = 0;
	s.present_hud       = {};
	s.hud_display_format.store(0, std::memory_order_release);
}

// ---- HUD-less colour. ----

uint64_t NoteDisplayFrame(uint64_t address, VkFormat frame_format, uint32_t width, uint32_t height) {
	auto& s = Get();
	if (!s.hud_enabled || !FrameGenActive() || address == 0) {
		return 0;
	}
	if (std::find(s.hud_addresses.begin(), s.hud_addresses.end(), address) == s.hud_addresses.end()) {
		s.hud_addresses[s.hud_address_next++ % s.hud_addresses.size()] = address;
	}
	s.hud_frame_format   = frame_format;
	s.hud_frame_width    = width;
	s.hud_frame_height   = height;
	const uint64_t token = s.hud_captured != 0 && s.hud_captured_address == address ? s.hud_captured : 0;
	LogFrameTail(address, width, height, token != 0);
	s.hud_captured       = 0;
	s.hud_opaque_address = 0;
	s.hud_tried          = false;
	s.hud_run_total      = 0;
	return token;
}

bool DisplayAddress(uint64_t address) {
	const auto& s = Get();
	return address != 0 && std::find(s.hud_addresses.begin(), s.hud_addresses.end(), address) != s.hud_addresses.end();
}

bool HudlessDraw(uint64_t address, uint32_t width, uint32_t height, bool blended) {
	auto& s = Get();
	if (!s.hud_enabled || !FrameGenActive()) {
		return false;
	}
	const bool display = std::find(s.hud_addresses.begin(), s.hud_addresses.end(), address) != s.hud_addresses.end();
	HudRun*    run     = s.hud_run_total != 0 ? &s.hud_runs[(s.hud_run_total - 1) % HUD_RUNS] : nullptr;
	if (run == nullptr || run->address != address) {
		run          = &s.hud_runs[s.hud_run_total++ % HUD_RUNS];
		*run         = {};
		run->address = address;
		run->width   = width;
		run->height  = height;
		run->display = display;
	}
	(blended ? run->blended : run->opaque)++;
	if (!display || s.hud_tried) {
		return false;
	}
	if (!blended) {
		s.hud_opaque_address = address;
		return false;
	}
	if (s.hud_opaque_address != address) {
		return false;
	}
	// The first blended draw over the picture the last full-screen pass left: the HUD starts.
	s.hud_tried = true;
	run->copy   = true;
	return true;
}

void HudlessUnavailable() {
	Get().hud_unavailable.fetch_add(1, std::memory_order_relaxed);
}

void CaptureHudless(VkCommandBuffer cmd, VkImage source, VkFormat format, uint32_t width, uint32_t height,
                    VkImageLayout layout, VkAccessFlags access, uint64_t address) {
	auto&          s              = Get();
	auto&          d              = VULKAN_HPP_DEFAULT_DISPATCHER;
	const uint32_t display_width  = s.hud_display_width.load(std::memory_order_relaxed);
	const uint32_t display_height = s.hud_display_height.load(std::memory_order_relaxed);
	const auto     display_format = static_cast<VkFormat>(s.hud_display_format.load(std::memory_order_acquire));
	if (cmd == VK_NULL_HANDLE || source == VK_NULL_HANDLE || display_format == VK_FORMAT_UNDEFINED ||
	    display_width == 0 || display_height == 0 || s.hud_frame_format == VK_FORMAT_UNDEFINED ||
	    width != s.hud_frame_width || height != s.hud_frame_height || layout == VK_IMAGE_LAYOUT_UNDEFINED) {
		HudlessUnavailable();
		return;
	}
	// The presenter copies the display buffer into a frame of its own format (no conversion) and
	// scales that into the swapchain image: the same two steps, the first one only when the
	// formats differ, give the same pixels wherever the HUD does not draw.
	const bool direct = format == s.hud_frame_format;
	if (!direct && !EnsureHudImage(s.hud_source, s.hud_frame_format, width, height)) {
		HudlessUnavailable();
		return;
	}
	HudImage target;
	uint32_t index = 0;
	{
		std::scoped_lock lock(s.hud_mutex);
		index      = s.hud_next;
		s.hud_next = (s.hud_next + 1) % HUD_COUNT;
		auto& slot = s.hud_ring[index];
		slot.serial = 0;
		if (!EnsureHudImage(slot, display_format, display_width, display_height)) {
			HudlessUnavailable();
			return;
		}
		target = slot;
	}
	Barrier(cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access,
	        VK_ACCESS_TRANSFER_READ_BIT);
	VkImage from = source;
	if (!direct) {
		Barrier(cmd, s.hud_source.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
		        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
		VkImageCopy copy {};
		copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		copy.extent         = {width, height, 1};
		d.vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.hud_source.image,
		                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
		Barrier(cmd, s.hud_source.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		from = s.hud_source.image;
	}
	Barrier(cmd, target.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
	// The same placement as the presented picture (swapchain.cpp): letterbox bars are black in both.
	const auto picture = Libs::Graphics::WindowFit::FitPicture(
	    static_cast<int>(Config::GetScreenWidth()), static_cast<int>(Config::GetScreenHeight()),
	    static_cast<int>(display_width), static_cast<int>(display_height));
	if (picture.width != static_cast<int>(display_width) || picture.height != static_cast<int>(display_height)) {
		const VkClearColorValue       black {};
		const VkImageSubresourceRange range {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		d.vkCmdClearColorImage(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
		VkMemoryBarrier clear_done {};
		clear_done.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		clear_done.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		clear_done.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		d.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &clear_done, 0,
		                       nullptr, 0, nullptr);
	}
	VkImageBlit blit {};
	blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	blit.srcOffsets[1]  = {static_cast<int32_t>(width), static_cast<int32_t>(height), 1};
	blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	blit.dstOffsets[0]  = {picture.x, picture.y, 0};
	blit.dstOffsets[1]  = {picture.x + picture.width, picture.y + picture.height, 1};
	d.vkCmdBlitImage(cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                 1, &blit, VK_FILTER_LINEAR);
	Barrier(cmd, target.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
	Barrier(cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout,
	        VK_ACCESS_TRANSFER_READ_BIT, access);
	{
		std::scoped_lock lock(s.hud_mutex);
		auto&            slot = s.hud_ring[index];
		slot.serial           = ++s.hud_serial;
		slot.address          = address;
		s.hud_captured        = slot.serial;
		s.hud_captured_address = address;
	}
	s.hud_copies.fetch_add(1, std::memory_order_relaxed);
}

void SetPresentHudless(uint64_t token) {
	auto&    s = Get();
	HudImage found {};
	if (token != 0) {
		std::scoped_lock lock(s.hud_mutex);
		for (const auto& slot: s.hud_ring) {
			if (slot.serial == token) {
				found = slot;
			}
		}
	}
	s.present_hud = found;
}

VkResult GetSwapchainImages(VkSwapchainKHR swapchain, uint32_t* count, VkImage* images) {
	auto& s = Get();
	return s.functions.pOutGetSwapchainImagesKHR(s.device.device, swapchain, count, images);
}

VkResult AcquireNextImage(VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                          uint32_t* index) {
	auto& s = Get();
	return s.functions.pOutAcquireNextImageKHR(s.device.device, swapchain, timeout, semaphore, fence, index);
}

VkResult QueuePresent(VkQueue queue, const VkPresentInfoKHR* present) {
	return Get().functions.pOutQueuePresentKHR(queue, present);
}

#endif

} // namespace Libs::Graphics::Fsr
