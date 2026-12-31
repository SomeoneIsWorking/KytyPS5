#include "graphics/host_gpu/renderer/sceneDepthCells.h"

#include "common/liveSwitch.h"
#include "gpu_mesh_shaders/gpu_scene_depth_cells_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/gpuOpProfiler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/recordTarget.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace Libs::Graphics {

namespace {

// Depths still reduced after the last read.
constexpr int32_t ReadsLast = 8;

// KYTY_SCENE_DEPTH_UNASKED=1 (default off): reduced without a reader, for replays, which have no game to ask.
Live::Switch g_unasked("KYTY_SCENE_DEPTH_UNASKED", Live::ParseDefaultOff);

struct Published {
	std::atomic<int32_t>   wanted {0};
	std::mutex             mutex; // guards the rest
	SceneDepthCells::About about;
	std::vector<float>     cells;
};
Published g_published;

// Push constants of gpu_scene_depth_cells.comp.
struct PushData {
	uint32_t width   = 0;
	uint32_t height  = 0;
	uint32_t columns = 0;
};

constexpr uint32_t GroupCells = 8; // cells a side in a workgroup

// A 4K picture's cells take 1 MiB.
constexpr uint64_t RingSize = uint64_t {8} << 20u;

constexpr uint32_t CellCount(uint32_t pixels) {
	return (pixels + SceneDepthCells::CellPixels - 1) / SceneDepthCells::CellPixels;
}

vk::ImageView DepthView(vk::Device device, const Image& image) {
	vk::ImageViewCreateInfo info {};
	info.image            = image.backing.image;
	info.viewType         = vk::ImageViewType::e2D;
	info.format           = image.backing.format;
	info.subresourceRange = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1};
	vk::ImageView view;
	RequireVulkanSuccess(device.createImageView(&info, nullptr, &view), "create scene depth view");
	return view;
}

} // namespace

bool SceneDepthCells::Wanted() noexcept {
	return g_published.wanted.load(std::memory_order_relaxed) > 0 || g_unasked.On();
}

uint32_t SceneDepthCells::Latest(uint64_t after, About& about, std::span<float> cells) {
	g_published.wanted.store(ReadsLast, std::memory_order_relaxed);
	const std::scoped_lock lock(g_published.mutex);
	if (g_published.about.number <= after) {
		return 0;
	}
	if (cells.size() >= g_published.cells.size()) {
		about = g_published.about;
		std::ranges::copy(g_published.cells, cells.begin());
	}
	return static_cast<uint32_t>(g_published.cells.size());
}

SceneDepthCells::SceneDepthCells(RenderContext& context): m_context(context) {}

SceneDepthCells::~SceneDepthCells() {
	// RenderContext shuts its scheduler down, which runs the completions, before members die.
	auto device = m_context.GetGraphics().device;
	if (m_pipeline) device.destroyPipeline(m_pipeline);
	if (m_layout) device.destroyPipelineLayout(m_layout);
	if (m_descriptors) device.destroyDescriptorSetLayout(m_descriptors);
}

void SceneDepthCells::Initialize() {
	if (m_pipeline) {
		return;
	}
	auto&                                               graphics = m_context.GetGraphics();
	const std::array<vk::DescriptorSetLayoutBinding, 2> bindings {{
	    {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
	    {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
	}};
	vk::DescriptorSetLayoutCreateInfo                   descriptor {};
	descriptor.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor.bindingCount = static_cast<uint32_t>(bindings.size());
	descriptor.pBindings    = bindings.data();
	RequireVulkanSuccess(
	    graphics.device.createDescriptorSetLayout(&descriptor, nullptr, &m_descriptors),
	    "create scene depth descriptors");
	const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0, sizeof(PushData)};
	vk::PipelineLayoutCreateInfo layout {};
	layout.setLayoutCount         = 1;
	layout.pSetLayouts            = &m_descriptors;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges    = &push;
	RequireVulkanSuccess(graphics.device.createPipelineLayout(&layout, nullptr, &m_layout),
	                     "create scene depth layout");
	const auto                    module = CompileSPV(GPU_SCENE_DEPTH_CELLS_SPV, graphics.device);
	vk::ComputePipelineCreateInfo pipeline {};
	pipeline.layout       = m_layout;
	pipeline.stage.stage  = vk::ShaderStageFlagBits::eCompute;
	pipeline.stage.module = module;
	pipeline.stage.pName  = "main";
	const auto result =
	    graphics.device.createComputePipelines(nullptr, 1, &pipeline, nullptr, &m_pipeline);
	graphics.device.destroyShaderModule(module);
	RequireVulkanSuccess(result, "create scene depth pipeline");
	m_ring = std::make_unique<StreamBuffer>(graphics, m_context.GetCommandScheduler(),
	                                        MemoryUsage::Download, RingSize, false);
	SetVulkanObjectNameF(graphics.device, m_ring->Handle(), "Kyty.SceneDepthCells");
}

void SceneDepthCells::Record(CommandBuffer& buffer, Image& depth,
                             const std::array<float, 32>& camera) {
	KYTY_GPU_OP_SITE("scene_depth.cells");
	Initialize();
	auto&       graphics  = m_context.GetGraphics();
	auto&       scheduler = m_context.GetCommandScheduler();
	const auto  width     = depth.info.extent.width;
	const auto  height    = depth.info.extent.height;
	const auto  columns   = CellCount(width);
	const auto  rows      = CellCount(height);
	const auto  floats    = uint64_t {columns} * rows * 2u;
	const auto  bytes     = floats * sizeof(float);
	// A wait would submit the recording in the middle of a draw; a depth less does not matter.
	const auto [mapped, offset] = m_ring->Map(bytes, graphics.StorageMinAlignment(), false);
	if (mapped == nullptr) {
		return;
	}
	m_ring->Commit();
	g_published.wanted.fetch_sub(1, std::memory_order_relaxed);

	const auto before = depth.backing.state;
	depth.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderSampledRead, {},
	              RecordTarget {buffer});
	const auto                    view = DepthView(graphics.device, depth);
	const vk::DescriptorImageInfo image {nullptr, view, vk::ImageLayout::eShaderReadOnlyOptimal};
	const vk::DescriptorBufferInfo        slot {m_ring->Handle(), offset, bytes};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	writes[0].dstBinding      = 0;
	writes[0].descriptorCount = 1;
	writes[0].descriptorType  = vk::DescriptorType::eSampledImage;
	writes[0].pImageInfo      = &image;
	writes[1].dstBinding      = 1;
	writes[1].descriptorCount = 1;
	writes[1].descriptorType  = vk::DescriptorType::eStorageBuffer;
	writes[1].pBufferInfo     = &slot;
	buffer.BindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
	(void)buffer.PushDescriptors(vk::PipelineBindPoint::eCompute, m_layout, 0,
	                             static_cast<uint32_t>(writes.size()), writes.data());
	const PushData push {width, height, columns};
	auto           sink = buffer.Sink();
	sink.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
	sink.dispatch((columns + GroupCells - 1) / GroupCells, (rows + GroupCells - 1) / GroupCells, 1);
	buffer.RequestMemoryBarrier(
	    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite,
	    vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead, BarrierOrigin::ShaderAccess);
	if (before.layout != vk::ImageLayout::eUndefined) {
		depth.Transit(before.layout, before.access_mask, {}, RecordTarget {buffer});
	}

	scheduler.DeferPriorityOperation([this, width, height, camera, offset, floats, bytes] {
		m_ring->Invalidate(offset, bytes);
		const auto* cells = reinterpret_cast<const float*>(m_ring->Mapped().data() + offset);
		const std::scoped_lock lock(g_published.mutex);
		g_published.about = {g_published.about.number + 1, width, height, camera};
		g_published.cells.assign(cells, cells + floats);
	});
	scheduler.DeferOperation([device = graphics.device, view] { device.destroyImageView(view); });
}

} // namespace Libs::Graphics
