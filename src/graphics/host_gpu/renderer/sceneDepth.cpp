#include "graphics/host_gpu/renderer/sceneDepth.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

namespace Libs::Graphics {

namespace {

const std::string& Path() {
	static const std::string path = [] {
		const char* value = std::getenv("KYTY_SCENE_DEPTH");
		return std::string(value != nullptr ? value : "");
	}();
	return path;
}

constexpr uint32_t SolidTargets = 3;
bool    g_solids = false; // render thread: whether the draw before was a solid object's
ImageId g_depth;          // and the depth it drew with

struct Readback {
	VmaAllocator      allocator  = nullptr;
	VkBuffer          buffer     = VK_NULL_HANDLE;
	VmaAllocation     allocation = nullptr;
	VmaAllocationInfo allocated {};
	uint32_t          size[2] {};

	Readback()                           = default;
	Readback(const Readback&)            = delete;
	Readback& operator=(const Readback&) = delete;
	~Readback() {
		if (buffer != VK_NULL_HANDLE) {
			vmaDestroyBuffer(allocator, buffer, allocation);
		}
	}

	[[nodiscard]] VkDeviceSize Bytes() const {
		return VkDeviceSize {size[0]} * size[1] * sizeof(float);
	}

	void Write() const {
		vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
		const std::string partial = Path() + ".part";
		std::FILE*        file    = std::fopen(partial.c_str(), "wb");
		bool              written = file != nullptr && std::fwrite(size, sizeof(size), 1, file) == 1 &&
		               std::fwrite(allocated.pMappedData, 1, Bytes(), file) == Bytes();
		written = file != nullptr && std::fclose(file) == 0 && written;
		if (!written || std::rename(partial.c_str(), Path().c_str()) != 0) {
			LOGF("SceneDepth: cannot write %s\n", Path().c_str());
		}
	}
};

bool IsFloatDepth(vk::Format format) {
	return format == vk::Format::eD32Sfloat || format == vk::Format::eD32SfloatS8Uint;
}

} // namespace

bool SceneDepth::Requested() {
	return !Path().empty();
}

bool SceneDepth::Due(uint32_t color_targets) {
	const bool solids = color_targets >= SolidTargets;
	const bool ended  = std::exchange(g_solids, solids) && !solids;
	std::error_code error;
	return ended && std::filesystem::remove(Path() + ".request", error);
}

void SceneDepth::Record(CommandBuffer& buffer, CommandScheduler& scheduler, GraphicContext& graphics,
                        Image& depth) {
	if (!IsFloatDepth(depth.backing.format)) {
		LOGF("SceneDepth: no reader for %s\n", vk::to_string(depth.backing.format).c_str());
		return;
	}
	auto readback       = std::make_shared<Readback>();
	readback->allocator = graphics.allocator;
	readback->size[0]   = depth.info.extent.width;
	readback->size[1]   = depth.info.extent.height;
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
	const auto before  = depth.backing.state;
	depth.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {}, command);
	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1};
	region.imageExtent      = vk::Extent3D {readback->size[0], readback->size[1], 1};
	command.copyImageToBuffer(depth.backing.image, vk::ImageLayout::eTransferSrcOptimal,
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
		depth.Transit(before.layout, before.access_mask, {}, command);
	}
	scheduler.DeferOperation([readback] { readback->Write(); });
}

void RenderExecutor::TakeSceneDepth(CommandBuffer& buffer, uint32_t color_targets, ImageId depth) {
	const auto solid_depth = std::exchange(g_depth, depth);
	if (!SceneDepth::Due(color_targets) || !solid_depth ||
	    m_context.GetTextureCache().m_slot_images.try_get(solid_depth) == nullptr) {
		return;
	}
	buffer.EndRendering();
	SceneDepth::Record(buffer, m_context.GetCommandScheduler(), m_context.GetGraphics(),
	                   m_context.GetTextureCache().GetImage(solid_depth));
}

} // namespace Libs::Graphics
