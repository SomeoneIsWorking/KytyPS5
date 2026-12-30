#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_PRESENTTIMING_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_PRESENTTIMING_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// Present timing while frame generation is on (renderer/fsr.h), one "Present 10s:" console line every 10 s:
//  - GPU time of the presenter's work per rendered frame: the frame generation command buffer (the
//    copy at the picture size, FSR's prepare and interpolation) and the commands of each present
//    (timestamps written into the presenter's own command buffers, read once their tick is complete);
//  - when each present reached the screen: every present carries a present ID (VK_KHR_present_id)
//    and a thread waits for it (VK_KHR_present_wait); the intervals between them, in vblanks of the
//    display's refresh period, are what the player sees.
// Both extensions are enabled only when frame generation is requested at start and the device has them.
namespace Libs::Graphics {

class CommandScheduler;

class PresentTiming {
public:
	enum class Span : uint8_t { Generate, Present, Count };

	// Device creation: whether to enable VK_KHR_present_id and VK_KHR_present_wait with their features.
	[[nodiscard]] static bool WantExtensions(bool has_present_id, bool has_present_wait);

	PresentTiming(vk::PhysicalDevice physical_device, vk::Device device, bool present_wait_enabled);
	~PresentTiming();
	KYTY_CLASS_NO_COPY(PresentTiming);

	// Present thread. A span of commands in `command`; Submitted gives it the scheduler tick.
	void     Begin(vk::CommandBuffer command, Span span);
	void     End(vk::CommandBuffer command);
	void     Submitted(uint64_t tick);
	// Present thread. The present ID for the next present on `swapchain` (0: none), and its outcome.
	[[nodiscard]] uint64_t NextId();
	void     Presented(vk::SwapchainKHR swapchain, uint64_t id, bool generated);
	// Present thread. Every present so far is on the screen (or given up); at once without VK_KHR_present_wait.
	void     WaitShown();
	// Before `swapchain` is destroyed: no wait on it is in progress or queued afterwards.
	void     Forget(vk::SwapchainKHR swapchain);
	// Present thread, once per rendered frame: collects finished spans and prints the line.
	void     Collect(CommandScheduler& scheduler, double refresh_hz);

private:
	struct PendingSpan {
		uint32_t slot = 0;
		Span     span = Span::Count;
		uint64_t tick = 0;
	};
	struct Waiting {
		vk::SwapchainKHR swapchain = nullptr;
		uint64_t         id        = 0;
		bool             generated = false;
	};
	struct Shown {
		int64_t ns        = 0;
		bool    generated = false;
	};
	void WaitLoop();

	static constexpr uint32_t SLOTS = 64;

	vk::Device                                device;
	vk::QueryPool                             pool;
	double                                    period_ns = 1.0;
	uint32_t                                  next_slot = 0;
	std::vector<PendingSpan>                  recorded;  // ended, not yet submitted
	std::deque<PendingSpan>                   submitted; // in tick order
	std::array<std::vector<double>, 2>        gpu_ms;    // per Span, since the last line
	uint32_t                                  open_slot = 0;
	Span                                      open_span = Span::Count;
	uint64_t                                  rendered  = 0;
	int64_t                                   print_ns  = 0;

	PFN_vkWaitForPresentKHR                   wait_for_present = nullptr;
	uint64_t                                  next_id          = 0;
	std::mutex                                mutex;
	std::condition_variable                   changed;
	std::deque<Waiting>                       queue;
	vk::SwapchainKHR                          waiting_on = nullptr;
	vk::SwapchainKHR                          forgetting = nullptr;
	std::vector<Shown>                        shown;
	bool                                      stop = false;
	std::thread                               waiter;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_PRESENTTIMING_H_
