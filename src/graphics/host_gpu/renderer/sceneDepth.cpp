#include "graphics/host_gpu/renderer/sceneDepth.h"

#include "common/assert.h"
#include "common/liveSwitch.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sceneDepthCells.h"
#include "graphics/host_gpu/renderer/viewConstants.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <vulkan/vulkan_format_traits.hpp>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace Libs::Graphics {

namespace {

const std::string& Path() {
	static const std::string path = [] {
		const char* value = std::getenv("KYTY_SCENE_DEPTH");
		return std::string(value != nullptr ? value : "");
	}();
	return path;
}

// Colour targets of the solid objects' draws. Single see-through layers before the frame's output draw to
// three, with a camera of their own.
constexpr uint32_t SolidTargets = 5;

// KYTY_SCENE_DEPTH_ONCE=0 (default on): their depth is reduced after such a layer as well, three times a
// frame, to measure what that costs. The turns of KYTY_SCENE_TARGETS count three a frame then.
constexpr uint32_t   LayerTargets = 3;
Live::Switch       g_once("KYTY_SCENE_DEPTH_ONCE", Live::ParseDefaultOn);

struct TargetsRequest {
	std::string path;
	uint32_t    turn = 0;
	std::vector<uint64_t> images;
};

const TargetsRequest& Targets() {
	static const TargetsRequest request = [] {
		TargetsRequest    result;
		const char*       value = std::getenv("KYTY_SCENE_TARGETS");
		const std::string text(value != nullptr ? value : "");
		if (const auto comma = text.rfind(','); comma != std::string::npos) {
			result.turn = static_cast<uint32_t>(std::strtoul(text.c_str() + comma + 1, nullptr, 10));
			result.path = text.substr(0, comma);
		}
		const char* images = std::getenv("KYTY_SCENE_IMAGES");
		for (char* end = nullptr; images != nullptr && *images != 0; images = *end == ',' ? end + 1 : end) {
			result.images.push_back(std::strtoull(images, &end, 16));
			if (end == images || (*end != ',' && *end != 0)) {
				EXIT("KYTY_SCENE_IMAGES: not an address: %s\n", images);
			}
		}
		return result;
	}();
	return request;
}

struct Readback {
	std::string       path;
	VmaAllocator      allocator  = nullptr;
	VkBuffer          buffer     = VK_NULL_HANDLE;
	VmaAllocation     allocation = nullptr;
	VmaAllocationInfo allocated {};
	uint32_t          size[2] {};
	uint32_t          texel_bytes = sizeof(float);
	// Written after the size; empty for the depth on its own.
	std::vector<uint32_t> format;

	Readback()                           = default;
	Readback(const Readback&)            = delete;
	Readback& operator=(const Readback&) = delete;
	~Readback() {
		if (buffer != VK_NULL_HANDLE) {
			vmaDestroyBuffer(allocator, buffer, allocation);
		}
	}

	[[nodiscard]] VkDeviceSize Bytes() const {
		return VkDeviceSize {size[0]} * size[1] * texel_bytes;
	}

	void Write() const {
		vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
		const std::string partial = path + ".part";
		std::FILE*        file    = std::fopen(partial.c_str(), "wb");
		bool              written = file != nullptr && std::fwrite(size, sizeof(size), 1, file) == 1 &&
		               std::fwrite(format.data(), sizeof(uint32_t), format.size(), file) == format.size() &&
		               std::fwrite(allocated.pMappedData, 1, Bytes(), file) == Bytes();
		written = file != nullptr && std::fclose(file) == 0 && written;
		if (!written || std::rename(partial.c_str(), path.c_str()) != 0) {
			LOGF("SceneDepth: cannot write %s\n", path.c_str());
		}
	}
};

bool IsFloatDepth(vk::Format format) {
	return format == vk::Format::eD32Sfloat || format == vk::Format::eD32SfloatS8Uint;
}

// Records the copy of the image's first level into `readback`, which is written once it has completed.
void RecordReadback(CommandBuffer& buffer, CommandScheduler& scheduler, GraphicContext& graphics, Image& image,
                    vk::ImageAspectFlagBits aspect, std::shared_ptr<Readback> readback) {
	readback->allocator = graphics.allocator;
	readback->size[0]   = image.info.extent.width;
	readback->size[1]   = image.info.extent.height;
	VkBufferCreateInfo buffer_info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	buffer_info.size  = readback->Bytes();
	buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation_info {};
	allocation_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	allocation_info.flags =
	    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	if (vmaCreateBuffer(graphics.allocator, &buffer_info, &allocation_info, &readback->buffer,
	                    &readback->allocation, &readback->allocated) != VK_SUCCESS) {
		LOGF("SceneDepth: no host memory for the readback\n");
		return;
	}
	const auto command = buffer.Handle();
	const auto before  = image.backing.state;
	image.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {}, command);
	vk::BufferImageCopy region {};
	region.imageSubresource = {aspect, 0, 0, 1};
	region.imageExtent      = vk::Extent3D {readback->size[0], readback->size[1], 1};
	command.copyImageToBuffer(image.backing.image, vk::ImageLayout::eTransferSrcOptimal,
	                          vk::Buffer(readback->buffer), 1, &region);
	vk::MemoryBarrier2 to_host {};
	to_host.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
	to_host.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
	to_host.dstStageMask  = vk::PipelineStageFlagBits2::eHost;
	to_host.dstAccessMask = vk::AccessFlagBits2::eHostRead;
	vk::DependencyInfo dependency {};
	dependency.memoryBarrierCount = 1;
	dependency.pMemoryBarriers    = &to_host;
	command.pipelineBarrier2(&dependency);
	if (before.layout != vk::ImageLayout::eUndefined) {
		image.Transit(before.layout, before.access_mask, {}, command);
	}
	scheduler.DeferOperation([readback] { readback->Write(); });
}

} // namespace

bool SceneDepth::Requested() {
	return !Path().empty();
}

bool SceneDepth::TakeRequest() {
	std::error_code error;
	return Requested() && std::filesystem::remove(Path() + ".request", error);
}

void SceneDepth::Record(CommandBuffer& buffer, CommandScheduler& scheduler, GraphicContext& graphics,
                        Image& depth) {
	if (!IsFloatDepth(depth.backing.format)) {
		LOGF("SceneDepth: no reader for %s\n", vk::to_string(depth.backing.format).c_str());
		return;
	}
	auto readback  = std::make_shared<Readback>();
	readback->path = Path();
	RecordReadback(buffer, scheduler, graphics, depth, vk::ImageAspectFlagBits::eDepth,
	               std::move(readback));
}

bool SceneDepth::TargetsWanted() {
	return Targets().turn != 0;
}

bool SceneDepth::TakeTargetsTurn() {
	static std::atomic<uint32_t> turns {0};
	return TargetsWanted() && turns.fetch_add(1, std::memory_order_relaxed) + 1 == Targets().turn;
}

std::span<const uint64_t> SceneDepth::TargetImages() {
	return Targets().images;
}

void SceneDepth::RecordTarget(CommandBuffer& buffer, CommandScheduler& scheduler,
                              GraphicContext& graphics, Image& image, const char* name) {
	const bool depth = IsFloatDepth(image.backing.format);
	auto       readback   = std::make_shared<Readback>();
	readback->path        = Targets().path + "." + name;
	readback->texel_bytes = depth ? sizeof(float) : vk::blockSize(image.backing.format);
	readback->format      = {static_cast<uint32_t>(image.backing.format), readback->texel_bytes};
	RecordReadback(buffer, scheduler, graphics, image,
	               depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
	               std::move(readback));
}

bool RenderExecutor::SceneDepthWanted() {
	return SceneDepth::Requested() || SceneDepth::TargetsWanted() || SceneDepthCells::Wanted();
}

void RenderExecutor::TakeSceneDepth(CommandBuffer& buffer, std::span<const RenderColorInfo> colors, ImageId depth,
                                    std::span<PreparedBindings* const> stages) {
	if (colors.size() >= (g_once.On() ? SolidTargets : LayerTargets)) {
		m_solids.drawing = true;
		m_solids.depth   = depth;
		if (SceneDepth::TargetsWanted()) {
			m_solids.colors.clear();
			for (const auto& color: colors) {
				m_solids.colors.push_back(color.image_id);
			}
		}
		for (const auto* stage: stages) {
			if (const auto* constants = FindViewConstants(*stage); constants != nullptr) {
				std::copy_n(constants, m_solids.camera.emplace().size(), m_solids.camera->begin());
				break;
			}
		}
		return;
	}
	const auto solids = std::exchange(m_solids, {});
	auto&      cache  = m_context.GetTextureCache();
	if (!solids.drawing || !solids.depth || cache.m_slot_images.try_get(solids.depth) == nullptr) {
		return;
	}
	auto& image = cache.GetImage(solids.depth);
	if (SceneDepthCells::Wanted() && solids.camera.has_value() && image.info.samples == 1) {
		buffer.EndRendering();
		if (m_scene_depth_cells == nullptr) {
			m_scene_depth_cells = std::make_unique<SceneDepthCells>(m_context);
		}
		m_scene_depth_cells->Record(buffer, image, *solids.camera);
	}
	if (SceneDepth::TakeTargetsTurn()) {
		buffer.EndRendering();
		SceneDepth::RecordTarget(buffer, m_context.GetCommandScheduler(), m_context.GetGraphics(), image,
		                         "depth");
		for (size_t slot = 0; slot < solids.colors.size(); slot++) {
			if (solids.colors[slot] && cache.m_slot_images.try_get(solids.colors[slot]) != nullptr) {
				SceneDepth::RecordTarget(buffer, m_context.GetCommandScheduler(), m_context.GetGraphics(),
				                         cache.GetImage(solids.colors[slot]),
				                         std::to_string(slot).c_str());
			}
		}
		cache.m_slot_images.ForEach([&](ImageId, Image& kept) {
			if (std::ranges::find(SceneDepth::TargetImages(), kept.info.data.address) ==
			        SceneDepth::TargetImages().end() ||
			    kept.info.samples != 1 || kept.backing.state.layout == vk::ImageLayout::eUndefined) {
				return;
			}
			char name[64];
			std::snprintf(name, sizeof(name), "%" PRIx64 "-%u-%u", kept.info.data.address,
			              static_cast<uint32_t>(kept.backing.format), kept.info.extent.width);
			SceneDepth::RecordTarget(buffer, m_context.GetCommandScheduler(), m_context.GetGraphics(), kept, name);
		});
	}
	if (SceneDepth::TakeRequest()) {
		buffer.EndRendering();
		SceneDepth::Record(buffer, m_context.GetCommandScheduler(), m_context.GetGraphics(), image);
	}
}

} // namespace Libs::Graphics
