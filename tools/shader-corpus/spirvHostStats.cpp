// Compiles one SPIR-V module the way kyty_gpu does (a vertex shader as a pre-rasterization
// pipeline library, a pixel shader as a fragment-shader library, a compute shader as a compute
// pipeline) so the driver reports its host statistics; with RADV, run under
// RADV_DEBUG=shaderstats MESA_SHADER_CACHE_DISABLE=true and read stderr.
// Usage: kyty_spirv_host_stats <vs|ps|cs> <file.spv> [monolithic]
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <vector>

namespace Kyty::Tools::SpirvHostStats {

struct Binding {
	uint32_t         set     = 0;
	uint32_t         binding = 0;
	VkDescriptorType type {};
	uint32_t         count = 1;
};

struct Reflection {
	std::vector<Binding>                           bindings;
	std::vector<VkVertexInputAttributeDescription> attributes;
};

// The tool compiles one module per process, so a failure ends it.
[[noreturn]] void Fail(const char* what) {
	std::fprintf(stderr, "failed: %s\n", what);
	std::exit(1);
}

void Check(VkResult result, const char* what) {
	if (result != VK_SUCCESS) {
		std::fprintf(stderr, "%s: VkResult %d\n", what, static_cast<int>(result));
		Fail(what);
	}
}

// The descriptor bindings and vertex inputs a module declares, enough for a layout the driver
// accepts; the types follow the SPIR-V declarations, not the guest resources.
Reflection Reflect(const std::vector<uint32_t>& code) {
	std::map<uint32_t, std::vector<uint32_t>>  defs;
	std::map<uint32_t, uint32_t>               set_of;
	std::map<uint32_t, uint32_t>               binding_of;
	std::map<uint32_t, uint32_t>               location_of;
	std::set<uint32_t>                         builtin;
	std::vector<std::pair<uint32_t, uint32_t>> variables;
	std::map<uint32_t, uint32_t>               var_type;
	for (size_t i = 5; i < code.size();) {
		const uint32_t count  = code[i] >> 16u;
		const uint32_t opcode = code[i] & 0xffffu;
		if (count == 0 || i + count > code.size()) {
			break;
		}
		const std::vector<uint32_t> ins(code.begin() + static_cast<std::ptrdiff_t>(i),
		                                code.begin() + static_cast<std::ptrdiff_t>(i + count));
		switch (opcode) {
			case 71: // OpDecorate
				if (ins[2] == 34) {
					set_of[ins[1]] = ins[3];
				}
				if (ins[2] == 33) {
					binding_of[ins[1]] = ins[3];
				}
				if (ins[2] == 30) {
					location_of[ins[1]] = ins[3];
				}
				if (ins[2] == 11) {
					builtin.insert(ins[1]);
				}
				break;
			case 59: // OpVariable
				variables.emplace_back(ins[2], ins[3]);
				var_type[ins[2]] = ins[1];
				break;
			case 21:
			case 22:
			case 23:
			case 25:
			case 26:
			case 27:
			case 28:
			case 29:
			case 30:
			case 32:
			case 5341: defs[ins[1]] = ins; break;
			case 43: defs[ins[2]] = ins; break;
			default: break;
		}
		i += count;
	}
	Reflection reflection;
	for (const auto [id, storage_class]: variables) {
		const auto     pointer = defs[var_type[id]];
		const uint32_t type    = pointer[3];
		if (storage_class == 1) { // Input
			if (location_of.count(id) != 0u && builtin.count(id) == 0u) {
				const auto     vector    = defs[type];
				const uint32_t component = (vector[0] & 0xffffu) == 23 ? vector[2] : type;
				const auto     scalar    = defs[component];
				VkFormat       format    = VK_FORMAT_R32G32B32A32_SFLOAT;
				if ((scalar[0] & 0xffffu) == 21) {
					format = scalar[3] != 0u ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT;
				}
				reflection.attributes.push_back({location_of[id], 0, format, 0});
			}
			continue;
		}
		if (set_of.count(id) == 0u) {
			continue;
		}
		Binding binding;
		binding.set         = set_of[id];
		binding.binding     = binding_of[id];
		auto           t    = defs[type];
		const uint32_t kind = t[0] & 0xffffu;
		if (kind == 28) { // OpTypeArray
			binding.count = defs[t[3]][3];
			t             = defs[t[2]];
		} else if (kind == 29) { // OpTypeRuntimeArray
			binding.count = 64;
			t             = defs[t[2]];
		}
		switch (t[0] & 0xffffu) {
			case 25: {
				const bool buffer  = t[3] == 5;
				const bool storage = t[7] == 2;
				binding.type       = buffer ? (storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
				                                       : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER)
				                            : (storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
				                                       : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
				break;
			}
			case 26: binding.type = VK_DESCRIPTOR_TYPE_SAMPLER; break;
			case 27: binding.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; break;
			case 5341: binding.type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; break;
			default:
				binding.type = storage_class == 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
				                                  : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				break;
		}
		reflection.bindings.push_back(binding);
	}
	return reflection;
}

class Device {
public:
	Device() {
		VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
		app.apiVersion = VK_API_VERSION_1_3;
		VkInstanceCreateInfo instance_info {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		instance_info.pApplicationInfo = &app;
		Check(vkCreateInstance(&instance_info, nullptr, &m_instance), "vkCreateInstance");
		uint32_t count = 0;
		vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
		std::vector<VkPhysicalDevice> devices(count);
		vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
		VkPhysicalDevice physical = VK_NULL_HANDLE;
		for (auto* candidate: devices) {
			VkPhysicalDeviceProperties properties;
			vkGetPhysicalDeviceProperties(candidate, &properties);
			if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
				physical = candidate;
				std::fprintf(stderr, "device: %s\n", properties.deviceName);
				break;
			}
		}
		if (physical == VK_NULL_HANDLE) {
			Fail("no GPU device");
		}
		VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl {
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
		VkPhysicalDeviceRobustness2FeaturesEXT robustness {
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &gpl};
		VkPhysicalDeviceVulkan13Features features13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		                                             &robustness};
		VkPhysicalDeviceVulkan12Features features12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
		                                             &features13};
		VkPhysicalDeviceVulkan11Features features11 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
		                                             &features12};
		VkPhysicalDeviceFeatures2 features {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features11};
		vkGetPhysicalDeviceFeatures2(physical, &features);
		const float             priority = 1.0F;
		VkDeviceQueueCreateInfo queue {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
		queue.queueCount       = 1;
		queue.pQueuePriorities = &priority;
		const char* extensions[] = {"VK_EXT_graphics_pipeline_library", "VK_KHR_pipeline_library",
		                            "VK_EXT_robustness2"};
		VkDeviceCreateInfo device_info {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
		device_info.queueCreateInfoCount    = 1;
		device_info.pQueueCreateInfos       = &queue;
		device_info.enabledExtensionCount   = 3;
		device_info.ppEnabledExtensionNames = extensions;
		Check(vkCreateDevice(physical, &device_info, nullptr, &m_device), "vkCreateDevice");
	}
	Device(const Device&)            = delete;
	Device& operator=(const Device&) = delete;
	~Device() {
		for (auto* pipeline: m_pipelines) {
			vkDestroyPipeline(m_device, pipeline, nullptr);
		}
		for (auto* module: m_modules) {
			vkDestroyShaderModule(m_device, module, nullptr);
		}
		for (auto* layout: m_pipeline_layouts) {
			vkDestroyPipelineLayout(m_device, layout, nullptr);
		}
		for (auto* layout: m_set_layouts) {
			vkDestroyDescriptorSetLayout(m_device, layout, nullptr);
		}
		if (m_device != VK_NULL_HANDLE) {
			vkDestroyDevice(m_device, nullptr);
		}
		vkDestroyInstance(m_instance, nullptr);
	}

	VkPipelineLayout Layout(const std::vector<Binding>& bindings) {
		std::map<uint32_t, std::vector<VkDescriptorSetLayoutBinding>> sets;
		uint32_t                                                      set_count = 0;
		for (const auto& binding: bindings) {
			sets[binding.set].push_back(
			    {binding.binding, binding.type, binding.count, VK_SHADER_STAGE_ALL, nullptr});
			set_count = std::max(set_count, binding.set + 1);
		}
		std::vector<VkDescriptorSetLayout> layouts(set_count);
		for (uint32_t set = 0; set < set_count; set++) {
			VkDescriptorSetLayoutCreateInfo info {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
			info.bindingCount = static_cast<uint32_t>(sets[set].size());
			info.pBindings    = sets[set].data();
			Check(vkCreateDescriptorSetLayout(m_device, &info, nullptr, &layouts[set]), "set layout");
			m_set_layouts.push_back(layouts[set]);
		}
		const VkPushConstantRange  push {VK_SHADER_STAGE_ALL, 0, 256};
		VkPipelineLayoutCreateInfo info {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		info.setLayoutCount         = set_count;
		info.pSetLayouts            = layouts.data();
		info.pushConstantRangeCount = 1;
		info.pPushConstantRanges    = &push;
		VkPipelineLayout layout     = VK_NULL_HANDLE;
		Check(vkCreatePipelineLayout(m_device, &info, nullptr, &layout), "pipeline layout");
		m_pipeline_layouts.push_back(layout);
		return layout;
	}

	VkShaderModule Module(const std::vector<uint32_t>& code) {
		VkShaderModuleCreateInfo info {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		info.codeSize         = code.size() * sizeof(uint32_t);
		info.pCode            = code.data();
		VkShaderModule module = VK_NULL_HANDLE;
		Check(vkCreateShaderModule(m_device, &info, nullptr, &module), "shader module");
		m_modules.push_back(module);
		return module;
	}

	void Graphics(const VkGraphicsPipelineCreateInfo& info) {
		VkPipeline pipeline = VK_NULL_HANDLE;
		Check(vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
		      "graphics pipeline");
		m_pipelines.push_back(pipeline);
	}

	void Compute(const VkComputePipelineCreateInfo& info) {
		VkPipeline pipeline = VK_NULL_HANDLE;
		Check(vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
		      "compute pipeline");
		m_pipelines.push_back(pipeline);
	}

private:
	VkInstance                         m_instance = VK_NULL_HANDLE;
	VkDevice                           m_device   = VK_NULL_HANDLE;
	std::vector<VkDescriptorSetLayout> m_set_layouts;
	std::vector<VkPipelineLayout>      m_pipeline_layouts;
	std::vector<VkShaderModule>        m_modules;
	std::vector<VkPipeline>            m_pipelines;
};

enum class Stage : uint8_t { Vertex, Pixel, Compute };

void Compile(Device& device, Stage stage, const std::vector<uint32_t>& code, bool monolithic) {
	const auto reflection = Reflect(code);
	auto*      layout     = device.Layout(reflection.bindings);
	VkPipelineShaderStageCreateInfo shader {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
	shader.module = device.Module(code);
	shader.pName  = "main";
	if (stage == Stage::Compute) {
		shader.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		// KYTY_HOST_STATS_CS_SUBGROUP=<n>: require that subgroup size, as kyty_gpu does on AMD (64).
		VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup {
		    VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
		if (const char* size = std::getenv("KYTY_HOST_STATS_CS_SUBGROUP"); size != nullptr) {
			subgroup.requiredSubgroupSize = static_cast<uint32_t>(std::strtoul(size, nullptr, 10));
			shader.pNext                  = &subgroup;
		}
		VkComputePipelineCreateInfo info {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
		info.stage              = shader;
		info.layout             = layout;
		info.basePipelineIndex  = -1;
		device.Compute(info);
		return;
	}
	shader.stage = stage == Stage::Vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
	const VkVertexInputBindingDescription vertex_binding {0, 64, VK_VERTEX_INPUT_RATE_VERTEX};
	VkPipelineVertexInputStateCreateInfo  vertex_input {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vertex_input.vertexBindingDescriptionCount   = 1;
	vertex_input.pVertexBindingDescriptions      = &vertex_binding;
	vertex_input.vertexAttributeDescriptionCount = static_cast<uint32_t>(reflection.attributes.size());
	vertex_input.pVertexAttributeDescriptions    = reflection.attributes.data();
	VkPipelineInputAssemblyStateCreateInfo assembly {
	    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	viewport.viewportCount = 1;
	viewport.scissorCount  = 1;
	VkPipelineRasterizationStateCreateInfo raster {
	    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	raster.lineWidth                 = 1.0F;
	raster.rasterizerDiscardEnable   = monolithic && stage == Stage::Vertex ? VK_TRUE : VK_FALSE;
	const VkDynamicState             dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynamic {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dynamic.dynamicStateCount = 2;
	dynamic.pDynamicStates    = dynamic_states;
	VkPipelineMultisampleStateCreateInfo multisample {
	    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depth {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineRenderingCreateInfo         rendering {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	VkGraphicsPipelineLibraryCreateInfoEXT library {
	    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &rendering};
	library.flags = stage == Stage::Vertex ? VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT
	                                       : VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
	VkGraphicsPipelineCreateInfo info {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	info.pNext             = monolithic ? static_cast<void*>(&rendering) : static_cast<void*>(&library);
	info.flags             = monolithic ? 0 : VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	info.stageCount        = 1;
	info.pStages           = &shader;
	info.layout            = layout;
	info.basePipelineIndex = -1;
	if (stage == Stage::Vertex || monolithic) {
		info.pViewportState      = &viewport;
		info.pRasterizationState = &raster;
		info.pDynamicState       = &dynamic;
	}
	if (stage == Stage::Pixel || monolithic) {
		info.pMultisampleState  = &multisample;
		info.pDepthStencilState = &depth;
	}
	if (monolithic) {
		info.pVertexInputState   = &vertex_input;
		info.pInputAssemblyState = &assembly;
	}
	device.Graphics(info);
}

int Main(int argc, char** argv) {
	if (argc < 3 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
		std::printf("usage: kyty_spirv_host_stats <vs|ps|cs> <file.spv> [monolithic]\n"
		            "Compiles the module as kyty_gpu does (VS: pre-rasterization library, PS:\n"
		            "fragment-shader library, CS: compute pipeline; monolithic: a whole graphics\n"
		            "pipeline) on the first GPU. Prints nothing itself on success; the driver's\n"
		            "statistics come from RADV_DEBUG=shaderstats MESA_SHADER_CACHE_DISABLE=true.\n");
		return argc < 3 ? 2 : 0;
	}
	const std::string_view stage_name = argv[1];
	Stage                  stage      = Stage::Vertex;
	if (stage_name == "ps") {
		stage = Stage::Pixel;
	} else if (stage_name == "cs") {
		stage = Stage::Compute;
	} else if (stage_name != "vs") {
		std::fprintf(stderr, "unknown stage %s\n", argv[1]);
		return 2;
	}
	const bool monolithic = argc > 3 && std::string_view(argv[3]) == "monolithic";
	std::FILE* file       = std::fopen(argv[2], "rb");
	if (file == nullptr) {
		std::fprintf(stderr, "cannot open %s\n", argv[2]);
		return 2;
	}
	std::vector<uint32_t> code;
	uint32_t              word = 0;
	while (std::fread(&word, sizeof(word), 1, file) == 1) {
		code.push_back(word);
	}
	std::fclose(file);
	Device device;
	Compile(device, stage, code, monolithic);
	return 0;
}

} // namespace Kyty::Tools::SpirvHostStats

int main(int argc, char** argv) {
	return Kyty::Tools::SpirvHostStats::Main(argc, argv);
}
