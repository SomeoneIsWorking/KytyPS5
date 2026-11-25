#include "graphics/host_gpu/renderer/xess.h"

#include "common/threads.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"

// The XeSS 3 SDK's public headers (MIT, 3rdparty/xess). libxess.dll is loaded at run time: the
// prototypes only give the function types. Only kyty_emulator has 3rdparty/xess on its include
// path (CMakeLists.txt); the unit-test targets that compile every renderer source get the stubs
// at the end of this file.
#if defined(_WIN32) && __has_include(<xess/xess_vk.h>)
#define KYTY_XESS_HEADERS 1
#include <xess/xess.h>
#include <xess/xess_vk.h>
#else
#define KYTY_XESS_HEADERS 0
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#if KYTY_XESS_HEADERS

namespace Libs::Graphics {

namespace {

// ---------------------------------------------------------------------------------------------
// libxess.dll

struct Api {
	bool ready = false;
	decltype(&xessGetVersion)                      get_version         = nullptr;
	decltype(&xessGetIntelXeFXVersion)             xefx_version        = nullptr;
	decltype(&xessIsOptimalDriver)                 optimal_driver      = nullptr;
	decltype(&xessSetLoggingCallback)              set_logging         = nullptr;
	decltype(&xessVKGetRequiredInstanceExtensions) instance_extensions = nullptr;
	decltype(&xessVKGetRequiredDeviceExtensions)   device_extensions   = nullptr;
	decltype(&xessVKGetRequiredDeviceFeatures)     device_features     = nullptr;
	decltype(&xessVKCreateContext)                 create_context      = nullptr;
	decltype(&xessVKBuildPipelines)                build_pipelines     = nullptr;
	decltype(&xessGetPipelineBuildStatus)          build_status        = nullptr;
	decltype(&xessGetOptimalInputResolution)       optimal_input       = nullptr;
	decltype(&xessVKInit)                          init                = nullptr;
	decltype(&xessSetVelocityScale)                set_velocity_scale  = nullptr;
	decltype(&xessVKExecute)                       execute             = nullptr;
	decltype(&xessDestroyContext)                  destroy_context     = nullptr;
};

template <typename T>
bool Resolve(HMODULE module, const char* name, T& function) {
	function = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(module, name)));
	if (function == nullptr) {
		std::printf("XeSS: libxess.dll has no %s\n", name);
	}
	return function != nullptr;
}

const Api& GetApi() {
	static const Api api = [] {
		Api result;
		if (!Xess::Requested()) {
			return result;
		}
		// ASTROHYBRID_XESS_PATH: the folder holding libxess.dll; else the game's folder and the
		// usual DLL search order.
		HMODULE     module = nullptr;
		const char* folder = std::getenv("ASTROHYBRID_XESS_PATH");
		if (folder != nullptr && folder[0] != '\0') {
			const std::string path = std::string(folder) + "\\libxess.dll";
			module = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		}
		if (module == nullptr) {
			module = LoadLibraryA("libxess.dll");
		}
		if (module == nullptr) {
			std::printf("XeSS: libxess.dll not found (put it next to the game or set "
			            "ASTROHYBRID_XESS_PATH); the game's own upscaling stays\n");
			std::fflush(stdout);
			return result;
		}
		result.ready = Resolve(module, "xessGetVersion", result.get_version) &&
		               Resolve(module, "xessGetIntelXeFXVersion", result.xefx_version) &&
		               Resolve(module, "xessIsOptimalDriver", result.optimal_driver) &&
		               Resolve(module, "xessSetLoggingCallback", result.set_logging) &&
		               Resolve(module, "xessVKGetRequiredInstanceExtensions", result.instance_extensions) &&
		               Resolve(module, "xessVKGetRequiredDeviceExtensions", result.device_extensions) &&
		               Resolve(module, "xessVKGetRequiredDeviceFeatures", result.device_features) &&
		               Resolve(module, "xessVKCreateContext", result.create_context) &&
		               Resolve(module, "xessVKBuildPipelines", result.build_pipelines) &&
		               Resolve(module, "xessGetPipelineBuildStatus", result.build_status) &&
		               Resolve(module, "xessGetOptimalInputResolution", result.optimal_input) &&
		               Resolve(module, "xessVKInit", result.init) &&
		               Resolve(module, "xessSetVelocityScale", result.set_velocity_scale) &&
		               Resolve(module, "xessVKExecute", result.execute) &&
		               Resolve(module, "xessDestroyContext", result.destroy_context);
		xess_version_t version {};
		if (result.ready && result.get_version(&version) == XESS_RESULT_SUCCESS) {
			std::printf("XeSS: libxess.dll %u.%u.%u loaded\n", version.major, version.minor,
			            version.patch);
		}
		std::fflush(stdout);
		return result;
	}();
	return api;
}

const char* ResultName(xess_result_t result) {
	switch (result) {
		case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "warning: no dump folder";
		case XESS_RESULT_WARNING_OLD_DRIVER: return "warning: old driver";
		case XESS_RESULT_SUCCESS: return "success";
		case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "unsupported device";
		case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "unsupported driver";
		case XESS_RESULT_ERROR_UNINITIALIZED: return "uninitialized";
		case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "invalid argument";
		case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "out of device memory";
		case XESS_RESULT_ERROR_DEVICE: return "device error";
		case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "not implemented";
		case XESS_RESULT_ERROR_INVALID_CONTEXT: return "invalid context";
		case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "in progress";
		case XESS_RESULT_ERROR_UNSUPPORTED: return "unsupported";
		case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "cannot load library";
		case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "wrong call order";
		default: return "unknown error";
	}
}

void LogCallback(const char* message, xess_logging_level_t level) {
	std::printf("XeSS [%s]: %s\n", level >= XESS_LOGGING_LEVEL_ERROR ? "error" : "warning", message);
	std::fflush(stdout);
}

// ---------------------------------------------------------------------------------------------
// Options and per-size contexts.

enum class Fallback : uint32_t {
	NotLoaded,
	NoContext,
	Warming,
	InitFailed,
	Bindings,
	Sizes,
	NoDepth,
	NoMotionVectors,
	ExecuteFailed,
	Count
};
constexpr std::array<const char*, static_cast<size_t>(Fallback::Count)> FALLBACK_NAMES {
    "not-loaded", "no-context", "warming", "init", "bindings", "sizes", "no-depth", "no-mv", "execute"};

constexpr std::array<xess_quality_settings_t, 7> QUALITIES {
    XESS_QUALITY_SETTING_AA,          XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS,
    XESS_QUALITY_SETTING_ULTRA_QUALITY, XESS_QUALITY_SETTING_QUALITY,
    XESS_QUALITY_SETTING_BALANCED,    XESS_QUALITY_SETTING_PERFORMANCE,
    XESS_QUALITY_SETTING_ULTRA_PERFORMANCE};

const char* QualityName(int quality) {
	switch (quality) {
		case XESS_QUALITY_SETTING_AA: return "native AA";
		case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return "ultra quality plus";
		case XESS_QUALITY_SETTING_ULTRA_QUALITY: return "ultra quality";
		case XESS_QUALITY_SETTING_QUALITY: return "quality";
		case XESS_QUALITY_SETTING_BALANCED: return "balanced";
		case XESS_QUALITY_SETTING_PERFORMANCE: return "performance";
		case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE: return "ultra performance";
		default: return "auto";
	}
}

// One XeSS context per input/output size. Its pipelines are built and it is initialised on a
// worker thread; the game's pass runs until it is ready.
struct Context {
	xess_context_handle_t handle = nullptr;
	uint32_t              in_w = 0, in_h = 0, out_w = 0, out_h = 0;
	std::atomic<int>      quality {0};
	std::atomic<int>      status {0}; // 0 preparing, 1 ready, -1 failed
	std::thread           worker;

	~Context() {
		// The worker holds a reference too: the last one may be dropped on that thread.
		if (worker.joinable()) {
			if (worker.get_id() == std::this_thread::get_id()) {
				worker.detach();
			} else {
				worker.join();
			}
		}
		if (handle != nullptr && GetApi().ready) {
			GetApi().destroy_context(handle);
		}
	}
};

struct State {
	uint64_t pass_hash      = 0x2936e5eca99d75e7ull;
	float    jitter_sign    = 1.0f;
	bool     depth_inverted = false;
	int      quality        = 0; // 0: auto, else xess_quality_settings_t
	bool     log            = false;
	uint32_t init_flags     = 0;

	// Created at device creation (OnDeviceReady) with its pipeline build started; the first size
	// takes it over.
	std::shared_ptr<Context> spare;
	std::shared_ptr<Context> current;
	VkInstance               instance = VK_NULL_HANDLE;
	VkPhysicalDevice         physical = VK_NULL_HANDLE;
	VkDevice                 device   = VK_NULL_HANDLE;

	uint32_t last_frame = 0;
	uint64_t executions = 0;
	std::array<uint64_t, static_cast<size_t>(Fallback::Count)> fallbacks {};
	int64_t  print_ns = 0;
	float    last_jitter[2] {};
};

State& Get() {
	static State state = [] {
		State      s;
		const auto env = [](const char* xess, const char* dlss) -> const char* {
			const char* value = std::getenv(xess);
			return value != nullptr ? value : std::getenv(dlss);
		};
		if (const char* value = env("ASTROHYBRID_XESS_PASS", "ASTROHYBRID_DLSS_PASS"); value != nullptr) {
			s.pass_hash = std::strtoull(value, nullptr, 16);
		}
		if (const char* value = env("ASTROHYBRID_XESS_JITTER_SIGN", "ASTROHYBRID_DLSS_JITTER_SIGN");
		    value != nullptr) {
			s.jitter_sign = std::strtof(value, nullptr) < 0 ? -1.0f : 1.0f;
		}
		if (const char* value = env("ASTROHYBRID_XESS_DEPTH_INVERTED", "ASTROHYBRID_DLSS_DEPTH_INVERTED");
		    value != nullptr) {
			s.depth_inverted = std::strcmp(value, "0") != 0;
		}
		if (const char* value = std::getenv("ASTROHYBRID_XESS_QUALITY"); value != nullptr) {
			const std::string q = value;
			s.quality = q == "aa" || q == "native" || q == "dlaa" ? XESS_QUALITY_SETTING_AA
			            : q == "ultra_quality_plus"             ? XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS
			            : q == "ultra_quality"                  ? XESS_QUALITY_SETTING_ULTRA_QUALITY
			            : q == "quality"                        ? XESS_QUALITY_SETTING_QUALITY
			            : q == "balanced"                       ? XESS_QUALITY_SETTING_BALANCED
			            : q == "performance"                    ? XESS_QUALITY_SETTING_PERFORMANCE
			            : q == "ultra_performance"              ? XESS_QUALITY_SETTING_ULTRA_PERFORMANCE
			                                                    : 0;
		}
		if (const char* value = std::getenv("ASTROHYBRID_XESS_LOG"); value != nullptr) {
			s.log = std::strcmp(value, "1") == 0;
		}
		// HDR colour (the default), low-resolution motion vectors that include the jitter, auto
		// exposure: as DLSS is created for this pass (dlss.cpp).
		s.init_flags = XESS_INIT_FLAG_JITTERED_MV | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE |
		               (s.depth_inverted ? XESS_INIT_FLAG_INVERTED_DEPTH : 0u);
		return s;
	}();
	return state;
}

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

void Summary(State& s) {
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
	for (size_t i = 0; i < s.fallbacks.size(); i++) {
		if (s.fallbacks[i] != 0) {
			text += " " + std::string(FALLBACK_NAMES[i]) + "=" + std::to_string(s.fallbacks[i]);
		}
	}
	const auto& c = s.current;
	std::printf("XeSS 10s: executions %llu (%ux%u -> %ux%u, %s, jitter %.3f %.3f px) | game pass kept:%s\n",
	            static_cast<unsigned long long>(s.executions), c ? c->in_w : 0, c ? c->in_h : 0,
	            c ? c->out_w : 0, c ? c->out_h : 0, c ? QualityName(c->quality.load()) : "-",
	            static_cast<double>(s.last_jitter[0]), static_cast<double>(s.last_jitter[1]),
	            text.empty() ? " none" : text.c_str());
	std::fflush(stdout);
	s.executions = 0;
	s.fallbacks  = {};
}

bool Fail(State& s, Fallback reason) {
	s.fallbacks[static_cast<size_t>(reason)]++;
	Summary(s);
	return false;
}

std::shared_ptr<Context> CreateContext(State& s) {
	const auto& api     = GetApi();
	auto        context = std::make_shared<Context>();
	const auto  result  = api.create_context(s.instance, s.physical, s.device, &context->handle);
	if (result != XESS_RESULT_SUCCESS || context->handle == nullptr) {
		std::printf("XeSS: context creation failed (%s)\n", ResultName(result));
		std::fflush(stdout);
		context->handle = nullptr;
		return nullptr;
	}
	if (api.set_logging != nullptr) {
		api.set_logging(context->handle, s.log ? XESS_LOGGING_LEVEL_WARNING : XESS_LOGGING_LEVEL_ERROR,
		                LogCallback);
	}
	return context;
}

// The preset whose input range holds the game's input size, closest to its optimal size (or the
// requested one when it accepts this size).
int PickQuality(const State& s, xess_context_handle_t handle, uint32_t in_w, uint32_t in_h,
                uint32_t out_w, uint32_t out_h) {
	const auto&     api = GetApi();
	const xess_2d_t output {out_w, out_h};
	int             best      = 0;
	uint32_t        best_diff = ~0u;
	for (const auto quality: QUALITIES) {
		xess_2d_t optimal {};
		xess_2d_t minimum {};
		xess_2d_t maximum {};
		if (api.optimal_input(handle, &output, quality, &optimal, &minimum, &maximum) !=
		    XESS_RESULT_SUCCESS) {
			continue;
		}
		if (in_w < minimum.x || in_h < minimum.y || in_w > maximum.x || in_h > maximum.y) {
			continue;
		}
		if (s.quality == quality) {
			return quality;
		}
		const uint32_t diff = optimal.x > in_w ? optimal.x - in_w : in_w - optimal.x;
		if (diff < best_diff) {
			best      = quality;
			best_diff = diff;
		}
	}
	if (s.quality != 0 && best != 0) {
		std::printf("XeSS: preset %s does not take %ux%u -> %ux%u, using %s\n", QualityName(s.quality),
		            in_w, in_h, out_w, out_h, QualityName(best));
	}
	return best;
}

// Worker: waits for (or runs) the pipeline build, picks the preset and initialises the context.
// xessVKInit may upload data through a device queue, so Kyty's queues are held meanwhile.
void Prepare(const std::shared_ptr<Context>& context, GraphicContext* graphics, bool build_started) {
	auto&       s   = Get();
	const auto& api = GetApi();
	const auto  t0  = NowNs();
	if (!build_started) {
		const auto built = api.build_pipelines(context->handle, VK_NULL_HANDLE, true, s.init_flags);
		if (built != XESS_RESULT_SUCCESS) {
			std::printf("XeSS: pipeline build failed (%s)\n", ResultName(built));
			std::fflush(stdout);
			context->status.store(-1, std::memory_order_release);
			return;
		}
	} else {
		while (api.build_status(context->handle) == XESS_RESULT_ERROR_OPERATION_IN_PROGRESS) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	const int quality = PickQuality(s, context->handle, context->in_w, context->in_h, context->out_w,
	                                context->out_h);
	if (quality == 0) {
		std::printf("XeSS: no preset takes %ux%u -> %ux%u; the game's own upscaling stays\n",
		            context->in_w, context->in_h, context->out_w, context->out_h);
		std::fflush(stdout);
		context->status.store(-1, std::memory_order_release);
		return;
	}
	context->quality = quality;
	xess_vk_init_params_t params {};
	params.outputResolution = {context->out_w, context->out_h};
	params.qualitySetting   = static_cast<xess_quality_settings_t>(quality);
	params.initFlags        = s.init_flags;
	xess_result_t result    = XESS_RESULT_ERROR_UNKNOWN;
	{
		graphics->queue_mutex.Lock();
		if (graphics->side_queue != nullptr) {
			graphics->side_queue_mutex.Lock();
		}
		result = api.init(context->handle, &params);
		if (graphics->side_queue != nullptr) {
			graphics->side_queue_mutex.Unlock();
		}
		graphics->queue_mutex.Unlock();
	}
	if (result != XESS_RESULT_SUCCESS) {
		std::printf("XeSS: initialisation failed (%s) for %ux%u -> %ux%u\n", ResultName(result),
		            context->in_w, context->in_h, context->out_w, context->out_h);
		std::fflush(stdout);
		context->status.store(-1, std::memory_order_release);
		return;
	}
	// The game's motion vectors are in UV and point from the previous position to the current
	// one; XeSS wants pixels from the current to the previous (dlss.h).
	api.set_velocity_scale(context->handle, -static_cast<float>(context->in_w),
	                       -static_cast<float>(context->in_h));
	std::printf("XeSS: Super Resolution ready, %ux%u -> %ux%u, preset %s, depth inverted %d, jitter "
	            "sign %+.0f (%.0f ms)\n",
	            context->in_w, context->in_h, context->out_w, context->out_h, QualityName(quality),
	            s.depth_inverted ? 1 : 0, static_cast<double>(s.jitter_sign),
	            static_cast<double>(NowNs() - t0) / 1e6);
	std::fflush(stdout);
	context->status.store(1, std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------
// Device feature merging (Xess::DeviceFeatures).

struct FeatureHeader {
	VkStructureType sType;
	void*           pNext;
};

VkBool32* Bools(void* structure) {
	return reinterpret_cast<VkBool32*>(static_cast<uint8_t*>(structure) + sizeof(FeatureHeader));
}

void Or(VkBool32& target, VkBool32 value) {
	target = (target != VK_FALSE || value != VK_FALSE) ? VK_TRUE : VK_FALSE;
}

// Sizes of the feature structures XeSS may ask for, so they can be checked against the device and
// copied (0: unknown).
size_t FeatureSize(VkStructureType type) {
	switch (type) {
#define KYTY_XESS_SIZE(TYPE, STRUCT)                                                                \
	case TYPE: return sizeof(STRUCT);
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, VkPhysicalDeviceVulkan11Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, VkPhysicalDeviceVulkan12Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, VkPhysicalDeviceVulkan13Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
		               VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, VkPhysicalDevice16BitStorageFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES,
		               VkPhysicalDeviceShaderDrawParametersFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, VkPhysicalDevice8BitStorageFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
		               VkPhysicalDeviceShaderFloat16Int8Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES,
		               VkPhysicalDeviceShaderAtomicInt64Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,
		               VkPhysicalDeviceScalarBlockLayoutFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES,
		               VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
		               VkPhysicalDeviceBufferDeviceAddressFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES,
		               VkPhysicalDeviceVulkanMemoryModelFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
		               VkPhysicalDeviceTimelineSemaphoreFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES,
		               VkPhysicalDeviceUniformBufferStandardLayoutFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,
		               VkPhysicalDeviceShaderIntegerDotProductFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
		               VkPhysicalDeviceSubgroupSizeControlFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
		               VkPhysicalDeviceSynchronization2Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
		               VkPhysicalDeviceDynamicRenderingFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, VkPhysicalDeviceMaintenance4Features)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
		               VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures)
		KYTY_XESS_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
		               VkPhysicalDeviceCooperativeMatrixFeaturesKHR)
#undef KYTY_XESS_SIZE
		default: return 0;
	}
}

struct CoreFeatures {
	VkPhysicalDeviceFeatures*         v10 = nullptr;
	VkPhysicalDeviceVulkan11Features* v11 = nullptr;
	VkPhysicalDeviceVulkan12Features* v12 = nullptr;
	VkPhysicalDeviceVulkan13Features* v13 = nullptr;
};

// A structure promoted to Vulkan 1.1/1.2/1.3 must not be chained next to that version's
// VkPhysicalDeviceVulkan1xFeatures: its fields go there. False: not a promoted structure this
// knows, or that version's structure is not in the chain.
bool MergePromoted(const FeatureHeader* source, const CoreFeatures& core) {
#define KYTY_XESS_FIELD(CORE, STRUCT, FIELD) Or(core.CORE->FIELD, reinterpret_cast<const STRUCT*>(source)->FIELD)
	switch (source->sType) {
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES:
			if (core.v11 == nullptr) return false;
			KYTY_XESS_FIELD(v11, VkPhysicalDevice16BitStorageFeatures, storageBuffer16BitAccess);
			KYTY_XESS_FIELD(v11, VkPhysicalDevice16BitStorageFeatures, uniformAndStorageBuffer16BitAccess);
			KYTY_XESS_FIELD(v11, VkPhysicalDevice16BitStorageFeatures, storagePushConstant16);
			KYTY_XESS_FIELD(v11, VkPhysicalDevice16BitStorageFeatures, storageInputOutput16);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES:
			if (core.v11 == nullptr) return false;
			KYTY_XESS_FIELD(v11, VkPhysicalDeviceShaderDrawParametersFeatures, shaderDrawParameters);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDevice8BitStorageFeatures, storageBuffer8BitAccess);
			KYTY_XESS_FIELD(v12, VkPhysicalDevice8BitStorageFeatures, uniformAndStorageBuffer8BitAccess);
			KYTY_XESS_FIELD(v12, VkPhysicalDevice8BitStorageFeatures, storagePushConstant8);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceShaderFloat16Int8Features, shaderFloat16);
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceShaderFloat16Int8Features, shaderInt8);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceShaderAtomicInt64Features, shaderBufferInt64Atomics);
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceShaderAtomicInt64Features, shaderSharedInt64Atomics);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceScalarBlockLayoutFeatures, scalarBlockLayout);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures, shaderSubgroupExtendedTypes);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceBufferDeviceAddressFeatures, bufferDeviceAddress);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceVulkanMemoryModelFeatures, vulkanMemoryModel);
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceVulkanMemoryModelFeatures, vulkanMemoryModelDeviceScope);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceTimelineSemaphoreFeatures, timelineSemaphore);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES:
			if (core.v12 == nullptr) return false;
			KYTY_XESS_FIELD(v12, VkPhysicalDeviceUniformBufferStandardLayoutFeatures, uniformBufferStandardLayout);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceShaderIntegerDotProductFeatures, shaderIntegerDotProduct);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceSubgroupSizeControlFeatures, subgroupSizeControl);
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceSubgroupSizeControlFeatures, computeFullSubgroups);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceSynchronization2Features, synchronization2);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceDynamicRenderingFeatures, dynamicRendering);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceMaintenance4Features, maintenance4);
			return true;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES:
			if (core.v13 == nullptr) return false;
			KYTY_XESS_FIELD(v13, VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures,
			                shaderDemoteToHelperInvocation);
			return true;
		default: return false;
	}
#undef KYTY_XESS_FIELD
}

} // namespace

// ---------------------------------------------------------------------------------------------

namespace Xess {

bool Requested() {
	static const bool requested = [] {
		const char* value = std::getenv("ASTROHYBRID_XESS");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return requested;
}

std::vector<const char*> InstanceExtensions() {
	std::vector<const char*> names;
	const auto&              api = GetApi();
	if (!api.ready) {
		return names;
	}
	uint32_t           count       = 0;
	const char* const* extensions  = nullptr;
	uint32_t           min_version = 0;
	const auto         result      = api.instance_extensions(&count, &extensions, &min_version);
	if (result != XESS_RESULT_SUCCESS) {
		std::printf("XeSS: no Vulkan instance requirements (%s)\n", ResultName(result));
		std::fflush(stdout);
		return names;
	}
	for (uint32_t i = 0; i < count; i++) {
		std::printf("XeSS: instance extension %s\n", extensions[i]);
		names.push_back(extensions[i]);
	}
	if (min_version > VK_API_VERSION_1_3) {
		std::printf("XeSS: needs Vulkan %u.%u, Kyty creates 1.3\n", VK_API_VERSION_MAJOR(min_version),
		            VK_API_VERSION_MINOR(min_version));
	}
	std::fflush(stdout);
	return names;
}

std::vector<const char*> DeviceExtensions(VkInstance instance, VkPhysicalDevice physical) {
	std::vector<const char*> names;
	const auto&              api = GetApi();
	if (!api.ready) {
		return names;
	}
	uint32_t           count      = 0;
	const char* const* extensions = nullptr;
	const auto         result     = api.device_extensions(instance, physical, &count, &extensions);
	if (result != XESS_RESULT_SUCCESS) {
		std::printf("XeSS: this GPU cannot run XeSS (%s); the game's own upscaling stays\n",
		            ResultName(result));
		std::fflush(stdout);
		return names;
	}
	for (uint32_t i = 0; i < count; i++) {
		names.push_back(extensions[i]);
	}
	return names;
}

struct DeviceFeatures::Impl {
	std::vector<std::unique_ptr<uint8_t[]>> copies;
};

DeviceFeatures::DeviceFeatures(): m_impl(std::make_unique<Impl>()) {}

DeviceFeatures::~DeviceFeatures() = default;

void DeviceFeatures::Merge(VkInstance instance, VkPhysicalDevice physical, VkDeviceCreateInfo& info,
                           VkPhysicalDeviceFeatures& features) {
	const auto& api = GetApi();
	if (!api.ready) {
		return;
	}
	void*      requested = nullptr;
	const auto result    = api.device_features(instance, physical, &requested);
	if (result != XESS_RESULT_SUCCESS) {
		std::printf("XeSS: no device feature requirements (%s)\n", ResultName(result));
		std::fflush(stdout);
		return;
	}
	CoreFeatures core;
	core.v10 = &features;
	for (auto* node = static_cast<FeatureHeader*>(const_cast<void*>(info.pNext)); node != nullptr;
	     node       = static_cast<FeatureHeader*>(node->pNext)) {
		switch (node->sType) {
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
				core.v11 = reinterpret_cast<VkPhysicalDeviceVulkan11Features*>(node);
				break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
				core.v12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(node);
				break;
			case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
				core.v13 = reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(node);
				break;
			default: break;
		}
	}
	const auto find = [&](VkStructureType type) -> FeatureHeader* {
		for (auto* node = static_cast<FeatureHeader*>(const_cast<void*>(info.pNext)); node != nullptr;
		     node       = static_cast<FeatureHeader*>(node->pNext)) {
			if (node->sType == type) {
				return node;
			}
		}
		return nullptr;
	};

	// XeSS's chain is walked first: appending copies to Kyty's chain must not change it.
	std::vector<FeatureHeader*> nodes;
	for (auto* node = static_cast<FeatureHeader*>(requested); node != nullptr;
	     node       = static_cast<FeatureHeader*>(node->pNext)) {
		nodes.push_back(node);
	}
	for (auto* node: nodes) {
		// What the device supports of it: only those features are turned on.
		if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
			VkPhysicalDeviceFeatures2 supported {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(physical, &supported);
			const auto* wanted = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(node);
			auto*       target = reinterpret_cast<VkBool32*>(&features);
			const auto* want   = reinterpret_cast<const VkBool32*>(&wanted->features);
			const auto* have   = reinterpret_cast<const VkBool32*>(&supported.features);
			for (size_t i = 0; i < sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32); i++) {
				Or(target[i], want[i] != VK_FALSE && have[i] != VK_FALSE ? VK_TRUE : VK_FALSE);
			}
			continue;
		}
		const size_t size = FeatureSize(node->sType);
		if (size == 0) {
			// Unknown to this build: chained as XeSS gave it, unless Kyty has one.
			if (find(node->sType) == nullptr) {
				std::printf("XeSS: device feature structure %d chained unchecked\n",
				            static_cast<int>(node->sType));
				node->pNext = const_cast<void*>(info.pNext);
				info.pNext  = node;
			}
			continue;
		}
		auto copy = std::make_unique<uint8_t[]>(size);
		std::memcpy(copy.get(), node, size);
		auto* wanted = reinterpret_cast<FeatureHeader*>(copy.get());
		{
			auto query = std::make_unique<uint8_t[]>(size);
			std::memset(query.get(), 0, size);
			reinterpret_cast<FeatureHeader*>(query.get())->sType = node->sType;
			VkPhysicalDeviceFeatures2 chain {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			chain.pNext = query.get();
			VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(physical, &chain);
			auto*       want  = Bools(wanted);
			const auto* have  = Bools(query.get());
			const auto  count = (size - sizeof(FeatureHeader)) / sizeof(VkBool32);
			for (size_t i = 0; i < count; i++) {
				want[i] = want[i] != VK_FALSE && have[i] != VK_FALSE ? VK_TRUE : VK_FALSE;
			}
		}
		if (auto* existing = find(node->sType); existing != nullptr) {
			auto*       target = Bools(existing);
			const auto* want   = Bools(wanted);
			for (size_t i = 0; i < (size - sizeof(FeatureHeader)) / sizeof(VkBool32); i++) {
				Or(target[i], want[i]);
			}
			continue;
		}
		if (MergePromoted(wanted, core)) {
			continue;
		}
		wanted->pNext = const_cast<void*>(info.pNext);
		info.pNext    = wanted;
		m_impl->copies.push_back(std::move(copy));
	}
	std::printf("XeSS: device features merged\n");
	std::fflush(stdout);
}

void OnDeviceReady(VkInstance instance, VkPhysicalDevice physical, VkDevice device) {
	const auto& api = GetApi();
	if (!api.ready) {
		return;
	}
	auto& s    = Get();
	s.instance = instance;
	s.physical = physical;
	s.device   = device;
	auto context = CreateContext(s);
	if (context == nullptr) {
		return;
	}
	xess_version_t xefx {};
	if (api.xefx_version(context->handle, &xefx) == XESS_RESULT_SUCCESS && xefx.major != 0) {
		std::printf("XeSS: Intel XeFX %u.%u.%u (XMX path)\n", xefx.major, xefx.minor, xefx.patch);
	}
	if (api.optimal_driver(context->handle) == XESS_RESULT_WARNING_OLD_DRIVER) {
		std::printf("XeSS: the graphics driver is older than XeSS recommends\n");
	}
	// Non-blocking: the pipelines compile while the game boots.
	const auto result = api.build_pipelines(context->handle, VK_NULL_HANDLE, false, s.init_flags);
	if (result != XESS_RESULT_SUCCESS) {
		std::printf("XeSS: pipeline build failed to start (%s)\n", ResultName(result));
		std::fflush(stdout);
		return;
	}
	std::printf("XeSS: context created, pipelines building\n");
	std::fflush(stdout);
	s.spare = std::move(context);
}

} // namespace Xess

bool RenderExecutor::TryXessUpscale(CommandBuffer& buffer, PreparedBindings& pixel, ImageId output) {
	if (!Xess::Requested() || pixel.runtime == nullptr || !*pixel.runtime) {
		return false;
	}
	auto& s = Get();
	if (pixel.runtime->program->shader_hash != s.pass_hash) {
		return false;
	}
	const auto& api = GetApi();
	if (!api.ready) {
		return Fail(s, Fallback::NotLoaded);
	}
	if (s.device == VK_NULL_HANDLE) {
		return Fail(s, Fallback::NoContext);
	}
	// The pass's bindings: motion vectors, colour, history; its constants (dlss.h).
	if (pixel.images.size() < 2 || !output || pixel.buffer_sources.empty() ||
	    pixel.buffer_sources[0].address == 0 || pixel.buffer_sources[0].size < 56) {
		return Fail(s, Fallback::Bindings);
	}
	const auto* cb = reinterpret_cast<const uint32_t*>(pixel.buffer_sources[0].address);
	float       jitter_uv[2];
	std::memcpy(jitter_uv, cb, sizeof(jitter_uv));
	const uint32_t out_w = cb[4], out_h = cb[5], in_w = cb[6], in_h = cb[7], frame = cb[11];
	if (cb[13] == 0) {
		return Fail(s, Fallback::NoMotionVectors);
	}
	auto&      cache    = m_context.GetTextureCache();
	const auto mv_id    = pixel.images[0].image_id;
	const auto color_id = pixel.images[1].image_id;
	const auto depth_id = UpscalerDepthFor(mv_id);
	if (!depth_id || cache.m_slot_images.try_get(depth_id) == nullptr) {
		return Fail(s, Fallback::NoDepth);
	}
	auto&      mv    = cache.GetImage(mv_id);
	auto&      color = cache.GetImage(color_id);
	auto&      depth = cache.GetImage(depth_id);
	auto&      out   = cache.GetImage(output);
	const auto same  = [](const Image& image, uint32_t w, uint32_t h) {
		return image.info.extent.width == w && image.info.extent.height == h &&
		       image.backing.image != nullptr && image.info.samples == 1;
	};
	if (!same(mv, in_w, in_h) || !same(color, in_w, in_h) || !same(depth, in_w, in_h) ||
	    !same(out, out_w, out_h) || !depth.info.IsDepth() ||
	    !(out.backing.usage & vk::ImageUsageFlagBits::eStorage)) {
		return Fail(s, Fallback::Sizes);
	}

	// A context for this size: the spare one from device creation, else a new one; both get
	// ready on a worker while the game's pass keeps running.
	auto& graphics = m_context.GetGraphics();
	if (s.current == nullptr || s.current->in_w != in_w || s.current->in_h != in_h ||
	    s.current->out_w != out_w || s.current->out_h != out_h) {
		std::shared_ptr<Context> context;
		bool                     build_started = false;
		if (s.spare != nullptr) {
			context       = std::move(s.spare);
			build_started = true;
		} else {
			context = CreateContext(s);
		}
		if (context == nullptr) {
			return Fail(s, Fallback::NoContext);
		}
		if (s.current != nullptr) {
			// Destroyed once this command buffer completed: its earlier executions did too.
			auto old = std::move(s.current);
			m_context.GetCommandScheduler().DeferOperation([old]() mutable { old.reset(); });
		}
		context->in_w   = in_w;
		context->in_h   = in_h;
		context->out_w  = out_w;
		context->out_h  = out_h;
		auto* raw       = context.get();
		auto* target    = &graphics;
		raw->worker     = std::thread(
            [context, target, build_started]() { Prepare(context, target, build_started); });
		s.current    = std::move(context);
		s.last_frame = 0;
	}
	const int status = s.current->status.load(std::memory_order_acquire);
	if (status == 0) {
		return Fail(s, Fallback::Warming);
	}
	if (status < 0) {
		return Fail(s, Fallback::InitFailed);
	}

	// Native recording: outside rendering, the recorder drained (CommandBuffer::Handle). Layouts
	// as XeSS needs them: inputs sampled, output storage (GENERAL), compute stage.
	buffer.EndRendering();
	const auto cmd = buffer.Handle();
	mv.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {}, cmd);
	color.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {},
	              cmd);
	depth.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {},
	              cmd);
	out.Transit(vk::ImageLayout::eGeneral,
	            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite, {},
	            cmd);

	// Views for this execution, destroyed once the command buffer completed.
	const auto                   device = graphics.device;
	std::array<vk::ImageView, 4> views {};
	const auto make_view = [&](const Image& image, vk::ImageAspectFlags aspect) {
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = image.backing.image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = image.backing.format;
		view_info.subresourceRange = vk::ImageSubresourceRange {aspect, 0, 1, 0, 1};
		vk::ImageView view;
		return device.createImageView(&view_info, nullptr, &view) == vk::Result::eSuccess ? view
		                                                                                   : vk::ImageView {};
	};
	views[0] = make_view(color, vk::ImageAspectFlagBits::eColor);
	views[1] = make_view(mv, vk::ImageAspectFlagBits::eColor);
	views[2] = make_view(depth, vk::ImageAspectFlagBits::eDepth);
	views[3] = make_view(out, vk::ImageAspectFlagBits::eColor);
	const auto resource = [](const Image& image, vk::ImageView view, vk::ImageAspectFlags aspect) {
		xess_vk_image_view_info info {};
		info.imageView        = static_cast<VkImageView>(view);
		info.image            = static_cast<VkImage>(image.backing.image);
		info.subresourceRange = {static_cast<VkImageAspectFlags>(aspect), 0, 1, 0, 1};
		info.format           = static_cast<VkFormat>(image.backing.format);
		info.width            = image.info.extent.width;
		info.height           = image.info.extent.height;
		return info;
	};
	bool execute_ok = views[0] && views[1] && views[2] && views[3];
	if (execute_ok) {
		xess_vk_execute_params_t params {};
		params.colorTexture    = resource(color, views[0], vk::ImageAspectFlagBits::eColor);
		params.velocityTexture = resource(mv, views[1], vk::ImageAspectFlagBits::eColor);
		params.depthTexture    = resource(depth, views[2], vk::ImageAspectFlagBits::eDepth);
		params.outputTexture   = resource(out, views[3], vk::ImageAspectFlagBits::eColor);
		// Jitter in input pixels, as for DLSS (dlss.h).
		params.jitterOffsetX = s.jitter_sign * jitter_uv[0] * static_cast<float>(in_w);
		params.jitterOffsetY = s.jitter_sign * jitter_uv[1] * static_cast<float>(in_h);
		params.exposureScale = 1.0f;
		params.resetHistory  = (s.last_frame == 0 || frame != s.last_frame + 1) ? 1u : 0u;
		params.inputWidth    = in_w;
		params.inputHeight   = in_h;
		s.last_frame         = frame;
		s.last_jitter[0]     = params.jitterOffsetX;
		s.last_jitter[1]     = params.jitterOffsetY;
		const auto result = api.execute(s.current->handle, static_cast<VkCommandBuffer>(cmd), &params);
		if (result != XESS_RESULT_SUCCESS) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1) < 8) {
				std::printf("XeSS: execution failed (%s)\n", ResultName(result));
				std::fflush(stdout);
			}
			execute_ok = false;
		}
	}
	buffer.ForgetBoundState();
	m_context.GetCommandScheduler().DeferOperation([device, views]() {
		for (const auto view: views) {
			if (view) {
				device.destroyImageView(view);
			}
		}
	});
	if (!execute_ok) {
		// The layouts changed, nothing was written: the game's pass still draws the output.
		return Fail(s, Fallback::ExecuteFailed);
	}
	// The output now holds XeSS's image: a GPU write of the target, as the draw's would be.
	out.NoteContentWrite();
	cache.CommitGpuWrite(out);
	s.executions++;
	Summary(s);
	return true;
}

} // namespace Libs::Graphics

#else // KYTY_XESS_HEADERS

// Without the SDK headers (unit-test targets): XeSS is never requested and the game's pass runs.
namespace Libs::Graphics {

namespace Xess {

bool Requested() {
	return false;
}

std::vector<const char*> InstanceExtensions() {
	return {};
}

std::vector<const char*> DeviceExtensions(VkInstance /*instance*/, VkPhysicalDevice /*physical*/) {
	return {};
}

struct DeviceFeatures::Impl {};

DeviceFeatures::DeviceFeatures(): m_impl(std::make_unique<Impl>()) {}

DeviceFeatures::~DeviceFeatures() = default;

void DeviceFeatures::Merge(VkInstance /*instance*/, VkPhysicalDevice /*physical*/,
                           VkDeviceCreateInfo& /*info*/, VkPhysicalDeviceFeatures& /*features*/) {}

void OnDeviceReady(VkInstance /*instance*/, VkPhysicalDevice /*physical*/, VkDevice /*device*/) {}

} // namespace Xess

bool RenderExecutor::TryXessUpscale(CommandBuffer& /*buffer*/, PreparedBindings& /*pixel*/,
                                    ImageId /*output*/) {
	return false;
}

} // namespace Libs::Graphics

#endif // KYTY_XESS_HEADERS
