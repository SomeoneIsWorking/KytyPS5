#include "graphics/presentation/frameCapture.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

// A private copy: libPngEnc's carries the guest's compression settings in stb's globals.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBIWDEF static inline
#include "stb_image_write.h"

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Libs::Graphics {

namespace {

struct Request {
	std::string id;
	std::string path;
};

} // namespace

struct FrameCapture::Readback {
	std::deque<Request> requests;
	uint64_t      tick   = 0;
	uint64_t      frame  = 0;
	uint32_t      width  = 0;
	uint32_t      height = 0;
	vk::Format    format = vk::Format::eUndefined;
	VmaAllocator  allocator  = nullptr;
	VkBuffer      buffer     = VK_NULL_HANDLE;
	VmaAllocation allocation = nullptr;
	const uint8_t* mapped    = nullptr;

	Readback() = default;
	Readback(const Readback&)            = delete;
	Readback& operator=(const Readback&) = delete;
	~Readback() {
		if (buffer != VK_NULL_HANDLE) {
			vmaDestroyBuffer(allocator, buffer, allocation);
		}
	}
};

namespace {

// Texel layouts the writer encodes (8-bit per channel and packed 10-bit, SDR).
enum class Layout { Rgba8, Bgra8, A2Rgb10, A2Bgr10, None };

Layout LayoutOf(vk::Format format) {
	switch (format) {
		case vk::Format::eR8G8B8A8Unorm:
		case vk::Format::eR8G8B8A8Srgb: return Layout::Rgba8;
		case vk::Format::eB8G8R8A8Unorm:
		case vk::Format::eB8G8R8A8Srgb: return Layout::Bgra8;
		case vk::Format::eA2R10G10B10UnormPack32: return Layout::A2Rgb10;
		case vk::Format::eA2B10G10R10UnormPack32: return Layout::A2Bgr10;
		default: return Layout::None;
	}
}

void ToRgb8(Layout layout, const uint8_t* source, uint8_t* rgb) {
	uint32_t packed = 0;
	std::memcpy(&packed, source, sizeof(packed));
	switch (layout) {
		case Layout::Rgba8:
			rgb[0] = source[0];
			rgb[1] = source[1];
			rgb[2] = source[2];
			break;
		case Layout::Bgra8:
			rgb[0] = source[2];
			rgb[1] = source[1];
			rgb[2] = source[0];
			break;
		case Layout::A2Rgb10:
			rgb[0] = static_cast<uint8_t>((packed >> 22) & 0xff);
			rgb[1] = static_cast<uint8_t>((packed >> 12) & 0xff);
			rgb[2] = static_cast<uint8_t>((packed >> 2) & 0xff);
			break;
		case Layout::A2Bgr10:
			rgb[0] = static_cast<uint8_t>((packed >> 2) & 0xff);
			rgb[1] = static_cast<uint8_t>((packed >> 12) & 0xff);
			rgb[2] = static_cast<uint8_t>((packed >> 22) & 0xff);
			break;
		case Layout::None: break;
	}
}

} // namespace

struct FrameCapture::Shared {
	std::mutex                             mutex;
	std::condition_variable                ready_signal;
	std::deque<Request>                    requests;
	std::deque<std::unique_ptr<FrameCapture::Readback>> ready;
	std::atomic<bool>                      pending {false};
	bool                                   stopping = false;
	int                                    listener = -1;
	int                                    client   = -1;

	void Answer(const std::string& line) {
#if !defined(_WIN32)
		const std::string text = line + "\n";
		std::lock_guard lock(mutex);
		if (client >= 0) {
			(void)send(client, text.data(), text.size(), MSG_NOSIGNAL);
		}
#endif
	}
};

FrameCapture::FrameCapture(GraphicContext& graphics, CommandScheduler& scheduler)
    : m_graphics(graphics), m_scheduler(scheduler), m_shared(std::make_shared<Shared>()) {
#if !defined(_WIN32)
	const char* path = std::getenv("KYTY_FRAME_CAPTURE_SOCKET");
	if (path == nullptr || path[0] == '\0') {
		return;
	}
	sockaddr_un address {};
	address.sun_family = AF_UNIX;
	if (std::strlen(path) >= sizeof(address.sun_path)) {
		LOGF("FrameCapture: socket path too long: %s\n", path);
		return;
	}
	std::strcpy(address.sun_path, path);
	const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	unlink(path);
	if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
	    listen(listener, 1) != 0) {
		LOGF("FrameCapture: cannot listen on %s: %s\n", path, std::strerror(errno));
		if (listener >= 0) {
			close(listener);
		}
		return;
	}
	m_shared->listener = listener;
	m_listen_thread    = std::thread([this] { Listen(); });
	m_write_thread     = std::thread([this] { Write(); });
	LOGF("FrameCapture: listening on %s\n", path);
#endif
}

FrameCapture::~FrameCapture() {
#if !defined(_WIN32)
	{
		std::lock_guard lock(m_shared->mutex);
		m_shared->stopping = true;
		if (m_shared->listener >= 0) {
			shutdown(m_shared->listener, SHUT_RDWR);
		}
		if (m_shared->client >= 0) {
			shutdown(m_shared->client, SHUT_RDWR);
		}
	}
	m_shared->ready_signal.notify_all();
	if (m_listen_thread.joinable()) {
		m_listen_thread.join();
	}
	if (m_write_thread.joinable()) {
		m_write_thread.join();
	}
	if (m_shared->listener >= 0) {
		close(m_shared->listener);
	}
#endif
}

bool FrameCapture::Pending() const noexcept {
	return m_shared->pending.load(std::memory_order_acquire);
}

void FrameCapture::Listen() {
#if !defined(_WIN32)
	for (;;) {
		const int client = accept4(m_shared->listener, nullptr, nullptr, SOCK_CLOEXEC);
		if (client < 0) {
			return;
		}
		{
			std::lock_guard lock(m_shared->mutex);
			if (m_shared->stopping) {
				close(client);
				return;
			}
			m_shared->client = client;
		}
		std::string buffer;
		char        chunk[512];
		for (;;) {
			const auto count = recv(client, chunk, sizeof(chunk), 0);
			if (count <= 0) {
				break;
			}
			buffer.append(chunk, static_cast<size_t>(count));
			for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n')) {
				const std::string line = buffer.substr(0, end);
				buffer.erase(0, end + 1);
				const auto space = line.find(' ');
				if (space == std::string::npos || space == 0 || space + 1 == line.size()) {
					m_shared->Answer("? error expected `<id> <png path>`");
					continue;
				}
				std::lock_guard lock(m_shared->mutex);
				m_shared->requests.push_back({line.substr(0, space), line.substr(space + 1)});
				m_shared->pending.store(true, std::memory_order_release);
			}
		}
		std::lock_guard lock(m_shared->mutex);
		m_shared->client = -1;
		close(client);
		if (m_shared->stopping) {
			return;
		}
	}
#endif
}

void FrameCapture::Record(vk::CommandBuffer command, const VulkanImage& frame, uint64_t frame_number) {
	// One request per presented frame: requests sent together picture consecutive presents.
	std::deque<Request> requests;
	{
		std::lock_guard lock(m_shared->mutex);
		if (!m_shared->requests.empty()) {
			requests.push_back(std::move(m_shared->requests.front()));
			m_shared->requests.pop_front();
		}
		m_shared->pending.store(!m_shared->requests.empty(), std::memory_order_release);
	}
	if (requests.empty()) {
		return;
	}
	const auto width  = frame.extent.width;
	const auto height = frame.extent.height;
	if (LayoutOf(frame.format) == Layout::None) {
		for (const auto& request: requests) {
			m_shared->Answer(request.id + " error unsupported frame format " +
			                 vk::to_string(frame.format));
		}
		return;
	}

	auto readback       = std::make_unique<Readback>();
	readback->frame     = frame_number;
	readback->width     = width;
	readback->height    = height;
	readback->format    = frame.format;
	readback->allocator = m_graphics.allocator;

	VkBufferCreateInfo buffer_info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	buffer_info.size  = static_cast<VkDeviceSize>(width) * height * 4;
	buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation_info {};
	allocation_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	allocation_info.flags =
	    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo allocated {};
	if (vmaCreateBuffer(m_graphics.allocator, &buffer_info, &allocation_info, &readback->buffer,
	                    &readback->allocation, &allocated) != VK_SUCCESS) {
		for (const auto& request: requests) {
			m_shared->Answer(request.id + " error no host memory for the readback");
		}
		return;
	}
	readback->mapped = static_cast<const uint8_t*>(allocated.pMappedData);

	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.imageExtent      = vk::Extent3D {width, height, 1};
	command.copyImageToBuffer(frame.image, vk::ImageLayout::eTransferSrcOptimal,
	                          vk::Buffer(readback->buffer), 1, &region);
	vk::BufferMemoryBarrier2 to_host {};
	to_host.srcStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	to_host.srcAccessMask       = vk::AccessFlagBits2::eTransferWrite;
	to_host.dstStageMask        = vk::PipelineStageFlagBits2::eHost;
	to_host.dstAccessMask       = vk::AccessFlagBits2::eHostRead;
	to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_host.buffer              = vk::Buffer(readback->buffer);
	to_host.size                = VK_WHOLE_SIZE;
	vk::DependencyInfo dependency {};
	dependency.bufferMemoryBarrierCount = 1;
	dependency.pBufferMemoryBarriers    = &to_host;
	command.pipelineBarrier2(&dependency);

	readback->requests = std::move(requests);
	m_recorded         = std::move(readback);
}

void FrameCapture::Submitted(uint64_t tick) {
	if (m_recorded == nullptr) {
		return;
	}
	m_recorded->tick = tick;
	std::lock_guard lock(m_shared->mutex);
	m_shared->ready.push_back(std::move(m_recorded));
	m_shared->ready_signal.notify_one();
}

void FrameCapture::Write() {
	for (;;) {
		std::unique_ptr<Readback> readback;
		{
			std::unique_lock lock(m_shared->mutex);
			m_shared->ready_signal.wait(lock,
			                            [&] { return m_shared->stopping || !m_shared->ready.empty(); });
			if (m_shared->ready.empty()) {
				return;
			}
			readback = std::move(m_shared->ready.front());
			m_shared->ready.pop_front();
		}
		m_scheduler.GetMasterSemaphore().Wait(readback->tick);
		vmaInvalidateAllocation(readback->allocator, readback->allocation, 0, VK_WHOLE_SIZE);
		const auto           layout = LayoutOf(readback->format);
		const size_t         count  = static_cast<size_t>(readback->width) * readback->height;
		std::vector<uint8_t> rgb(count * 3);
		for (size_t texel = 0; texel < count; texel++) {
			ToRgb8(layout, readback->mapped + texel * 4, rgb.data() + texel * 3);
		}
		const auto size = std::to_string(readback->width) + "x" + std::to_string(readback->height);
		for (const auto& request: readback->requests) {
			if (stbi_write_png(request.path.c_str(), static_cast<int>(readback->width),
			                   static_cast<int>(readback->height), 3, rgb.data(),
			                   static_cast<int>(readback->width * 3)) == 0) {
				m_shared->Answer(request.id + " error cannot write " + request.path);
				continue;
			}
			m_shared->Answer(request.id + " done frame=" + std::to_string(readback->frame) + " " + size);
		}
	}
}

} // namespace Libs::Graphics
