#include "graphics/host_gpu/renderer/fsrInputs.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxDevice.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

namespace Libs::Graphics::Fsr {

namespace {

inline constexpr uint32_t SLOT_COUNT = 3;

struct Slot {
	bool           valid = false;
	FrameInput     input;
	VkDeviceMemory depth_memory  = VK_NULL_HANDLE;
	VkDeviceMemory motion_memory = VK_NULL_HANDLE;
};

class InputRecord {
public:
	inline static std::mutex                   mutex;
	inline static std::array<Slot, SLOT_COUNT> slots {};
	inline static std::vector<Slot>            retired;
	inline static int64_t                      tag_ns = 0;
	inline static bool                         reported = false;
	inline static std::atomic<uint64_t>        tags {0};
};

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

// The slot's images for this render size and motion format.
bool PrepareSlot(Slot& slot, uint32_t width, uint32_t height, VkFormat motion_format) {
	auto& in = slot.input;
	if (in.depth != VK_NULL_HANDLE && in.image_width >= width && in.image_height >= height &&
	    in.motion_format == motion_format) {
		in.width  = width;
		in.height = height;
		return true;
	}
	const uint32_t image_width  = std::max(width, in.image_width);
	const uint32_t image_height = std::max(height, in.image_height);
	if (in.depth != VK_NULL_HANDLE) {
		InputRecord::retired.push_back(slot);
	}
	slot                    = Slot {};
	slot.input.width        = width;
	slot.input.height       = height;
	slot.input.image_width  = image_width;
	slot.input.image_height = image_height;
	slot.input.motion_format = motion_format;
	const bool ok =
	    Ffx::Device::CreateImage(VK_FORMAT_R32_SFLOAT, image_width, image_height, slot.input.depth, slot.depth_memory) &&
	    Ffx::Device::CreateImage(motion_format, image_width, image_height, slot.input.motion, slot.motion_memory);
	if (!ok) {
		Log::WriteToConsoleAndLog(fmt::sprintf("FSR FG: cannot create the %ux%u input copies\n", image_width, image_height));
		slot.input.depth = VK_NULL_HANDLE;
	}
	return ok;
}

void CopyMotion(VkCommandBuffer cmd, const FrameGen::ImageInput& motion, const FrameInput& in) {
	auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
	Ffx::Device::Barrier(cmd, motion.image, VK_IMAGE_ASPECT_COLOR_BIT, motion.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	Ffx::Device::Barrier(cmd, in.motion, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
	VkImageCopy region {};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent         = {in.width, in.height, 1};
	d.vkCmdCopyImage(cmd, motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, in.motion,
	                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	Ffx::Device::Barrier(cmd, motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, motion.layout,
	                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
	Ffx::Device::Barrier(cmd, in.motion, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

bool Usable(const FrameGen::ImageInput& depth, const FrameGen::ImageInput& motion, uint32_t width, uint32_t height) {
	return Ffx::Device::DepthSupported(depth.format) && motion.format != VK_FORMAT_UNDEFINED && depth.width == width &&
	       depth.height == height && motion.width == width && motion.height == height;
}

} // namespace

bool FrameInputs::Tag(VkCommandBuffer cmd, uint64_t frame, const FrameGen::ImageInput& depth,
                      const FrameGen::ImageInput& motion, const float jitter_uv[2], uint32_t width, uint32_t height) {
	std::scoped_lock lock(InputRecord::mutex);
	const bool       usable = Usable(depth, motion, width, height);
	if (!InputRecord::reported) {
		InputRecord::reported = true;
		Log::WriteToConsoleAndLog(fmt::sprintf(
		    "FSR FG: frame inputs %s: depth format %d %ux%u, motion format %d %ux%u, pass %ux%u\n",
		    usable ? "usable" : "not usable", static_cast<int>(depth.format), depth.width, depth.height,
		    static_cast<int>(motion.format), motion.width, motion.height, width, height));
	}
	if (!usable) {
		return false;
	}
	auto& slot = InputRecord::slots[frame % SLOT_COUNT];
	if (slot.valid && slot.input.frame == frame) {
		return true;
	}
	slot.valid = false;
	if (!PrepareSlot(slot, width, height, motion.format) ||
	    !Ffx::Device::CopyDepth(cmd, depth, slot.input.depth, width, height)) {
		return false;
	}
	CopyMotion(cmd, motion, slot.input);
	const auto now       = NowNs();
	auto&      in        = slot.input;
	const auto sign      = Config::GetFsrOptions().jitter_sign;
	in.frame_ms          = InputRecord::tag_ns == 0
	                           ? 16.7f
	                           : std::clamp(static_cast<float>(static_cast<double>(now - InputRecord::tag_ns) / 1e6), 1.0f, 250.0f);
	InputRecord::tag_ns  = now;
	in.jitter[0]         = sign * jitter_uv[0] * static_cast<float>(width);
	in.jitter[1]         = sign * jitter_uv[1] * static_cast<float>(height);
	in.camera            = Ffx::Camera::Take();
	in.frame             = frame;
	slot.valid           = true;
	InputRecord::tags.fetch_add(1, std::memory_order_relaxed);
	return true;
}

std::optional<FrameInput> FrameInputs::Find(uint64_t frame) {
	std::scoped_lock lock(InputRecord::mutex);
	const auto&      slot = InputRecord::slots[frame % SLOT_COUNT];
	if (!slot.valid || slot.input.frame != frame || slot.input.depth == VK_NULL_HANDLE ||
	    slot.input.motion == VK_NULL_HANDLE) {
		return std::nullopt;
	}
	return slot.input;
}

void FrameInputs::Forget() {
	std::scoped_lock lock(InputRecord::mutex);
	for (auto& slot: InputRecord::slots) {
		slot.valid = false;
	}
	InputRecord::tag_ns = 0;
}

uint64_t FrameInputs::TakeTagCount() {
	return InputRecord::tags.exchange(0, std::memory_order_relaxed);
}

} // namespace Libs::Graphics::Fsr
