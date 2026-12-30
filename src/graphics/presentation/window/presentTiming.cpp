#include "graphics/presentation/window/presentTiming.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/fsr.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>

namespace Libs::Graphics {

namespace {

inline constexpr int64_t  SUMMARY_NS   = 10'000'000'000;
inline constexpr uint64_t WAIT_SLICE_NS = 50'000'000;
// A present not shown within this time is given up (minimized window, swapchain replaced).
inline constexpr int      WAIT_SLICES  = 20;

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

double Percentile(std::vector<double> values, double fraction) {
	if (values.empty()) {
		return 0.0;
	}
	const auto nth = values.begin() + static_cast<std::ptrdiff_t>(fraction * static_cast<double>(values.size() - 1));
	std::nth_element(values.begin(), nth, values.end());
	return *nth;
}

} // namespace

bool PresentTiming::WantExtensions(bool has_present_id, bool has_present_wait) {
	return Fsr::FrameGenRequested() && has_present_id && has_present_wait;
}

PresentTiming::PresentTiming(vk::PhysicalDevice physical_device, vk::Device device, bool present_wait_enabled)
    : device(device) {
	period_ns = physical_device.getProperties().limits.timestampPeriod;
	vk::QueryPoolCreateInfo info {};
	info.queryType  = vk::QueryType::eTimestamp;
	info.queryCount = SLOTS * 2;
	if (device.createQueryPool(&info, nullptr, &pool) != vk::Result::eSuccess) {
		pool = nullptr;
	}
	if (present_wait_enabled) {
		wait_for_present = reinterpret_cast<PFN_vkWaitForPresentKHR>(
		    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(device), "vkWaitForPresentKHR"));
	}
	if (wait_for_present != nullptr) {
		waiter = std::thread([this] { WaitLoop(); });
	}
	Log::WriteToConsoleAndLog(std::string("Present timing: GPU spans ") + (pool ? "on" : "off") +
	                          ", display times " + (wait_for_present != nullptr ? "on (VK_KHR_present_wait)" : "off") +
	                          "\n");
}

PresentTiming::~PresentTiming() {
	{
		std::scoped_lock lock(mutex);
		stop = true;
	}
	changed.notify_all();
	if (waiter.joinable()) {
		waiter.join();
	}
	if (pool) {
		device.destroyQueryPool(pool, nullptr);
	}
}

void PresentTiming::Begin(vk::CommandBuffer command, Span span) {
	if (!Fsr::FrameGenActive() || !pool || open_span != Span::Count) {
		return;
	}
	// A slot is reused only after its span was collected; skip timing while all are in flight.
	if (recorded.size() + submitted.size() >= SLOTS) {
		return;
	}
	open_slot = next_slot;
	next_slot = (next_slot + 1) % SLOTS;
	open_span = span;
	command.resetQueryPool(pool, open_slot * 2, 2);
	command.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, pool, open_slot * 2);
}

void PresentTiming::End(vk::CommandBuffer command) {
	if (open_span == Span::Count) {
		return;
	}
	command.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, open_slot * 2 + 1);
	recorded.push_back({open_slot, open_span, 0});
	open_span = Span::Count;
}

void PresentTiming::Submitted(uint64_t tick) {
	for (auto& span: recorded) {
		span.tick = tick;
		submitted.push_back(span);
	}
	recorded.clear();
}

uint64_t PresentTiming::NextId() {
	return Fsr::FrameGenActive() && wait_for_present != nullptr ? ++next_id : 0;
}

void PresentTiming::Presented(vk::SwapchainKHR swapchain, uint64_t id, bool generated) {
	if (id == 0 || wait_for_present == nullptr) {
		return;
	}
	{
		std::scoped_lock lock(mutex);
		queue.push_back({swapchain, id, generated});
	}
	changed.notify_all();
}

void PresentTiming::WaitShown() {
	std::unique_lock lock(mutex);
	changed.wait(lock, [&] { return queue.empty() && waiting_on == nullptr; });
}

void PresentTiming::Forget(vk::SwapchainKHR swapchain) {
	std::unique_lock lock(mutex);
	forgetting = swapchain;
	std::erase_if(queue, [&](const Waiting& entry) { return entry.swapchain == swapchain; });
	changed.wait(lock, [&] { return waiting_on != swapchain; });
	forgetting = nullptr;
}

void PresentTiming::WaitLoop() {
	std::unique_lock lock(mutex);
	for (;;) {
		changed.wait(lock, [&] { return stop || !queue.empty(); });
		if (stop) {
			return;
		}
		const auto entry = queue.front();
		queue.pop_front();
		waiting_on = entry.swapchain;
		for (int slice = 0; slice < WAIT_SLICES && !stop && forgetting != entry.swapchain; slice++) {
			lock.unlock();
			const auto result = wait_for_present(static_cast<VkDevice>(device),
			                                     static_cast<VkSwapchainKHR>(entry.swapchain), entry.id, WAIT_SLICE_NS);
			const auto now    = NowNs();
			lock.lock();
			if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
				shown.push_back({now, entry.generated});
				break;
			}
			if (result != VK_TIMEOUT) {
				break;
			}
		}
		waiting_on = nullptr;
		changed.notify_all();
	}
}

void PresentTiming::Collect(CommandScheduler& scheduler, double refresh_hz) {
	rendered++;
	while (!submitted.empty() && scheduler.IsFree(submitted.front().tick)) {
		const auto span = submitted.front();
		submitted.pop_front();
		std::array<uint64_t, 2> stamps {};
		if (device.getQueryPoolResults(pool, span.slot * 2, 2, sizeof(stamps), stamps.data(), sizeof(uint64_t),
		                               vk::QueryResultFlagBits::e64) == vk::Result::eSuccess &&
		    stamps[1] >= stamps[0]) {
			gpu_ms[static_cast<size_t>(span.span)].push_back(static_cast<double>(stamps[1] - stamps[0]) * period_ns / 1e6);
		}
	}
	const auto now = NowNs();
	if (print_ns == 0) {
		print_ns = now;
		return;
	}
	if (now - print_ns < SUMMARY_NS) {
		return;
	}
	const double seconds = static_cast<double>(now - print_ns) / 1e9;
	print_ns             = now;
	std::vector<Shown> times;
	{
		std::scoped_lock lock(mutex);
		times.swap(shown);
	}
	// Each interval is how long the earlier present stayed on screen, in the display's vblanks.
	const double        vblank_ms = refresh_hz > 0.0 ? 1000.0 / refresh_hz : 16.667;
	std::vector<double> intervals;
	std::array<uint64_t, 4> generated_vblanks {}, real_vblanks {};
	for (size_t i = 1; i < times.size(); i++) {
		const double ms = static_cast<double>(times[i].ns - times[i - 1].ns) / 1e6;
		intervals.push_back(ms);
		const auto vblanks = static_cast<size_t>(std::clamp(std::lround(ms / vblank_ms), 0L, 3L));
		(times[i - 1].generated ? generated_vblanks : real_vblanks)[vblanks]++;
	}
	double sum = 0.0, squares = 0.0;
	for (const double ms: intervals) {
		sum += ms;
		squares += ms * ms;
	}
	const double count = static_cast<double>(intervals.size());
	const double mean  = count == 0 ? 0.0 : sum / count;
	const double sd    = count == 0 ? 0.0 : std::sqrt(std::max(0.0, squares / count - mean * mean));
	const auto   vblank_text = [](const std::array<uint64_t, 4>& counts) {
        return std::to_string(counts[1]) + "/" + std::to_string(counts[2]) + "/" + std::to_string(counts[3]) +
               (counts[0] != 0 ? " (+" + std::to_string(counts[0]) + " under half a vblank)" : "");
	};
	const auto& generate = gpu_ms[static_cast<size_t>(Span::Generate)];
	const auto& present  = gpu_ms[static_cast<size_t>(Span::Present)];
	// The device got VK_KHR_present_wait only if frame generation was on at start.
	const auto shown_text =
	    wait_for_present == nullptr
	        ? std::string("display times missing (frame generation was off at start, or no VK_KHR_present_wait)")
	        : fmt::sprintf("shown %zu (%.1f/s), shown interval mean %.2f ms, sd %.2f, p50 %.2f, p99 %.2f | on screen for "
	                       "1/2/3+ vblanks: generated %s, real %s",
	                       times.size(), static_cast<double>(times.size()) / seconds, mean, sd, Percentile(intervals, 0.5),
	                       Percentile(intervals, 0.99), vblank_text(generated_vblanks).c_str(),
	                       vblank_text(real_vblanks).c_str());
	Log::WriteToConsoleAndLog(fmt::sprintf(
	    "Present 10s: %.1f rendered/s, %s | presenter GPU ms: generate p50 %.2f p99 %.2f (%zu), present p50 %.2f p99 %.2f "
	    "(%zu)\n",
	    static_cast<double>(rendered) / seconds, shown_text.c_str(), Percentile(generate, 0.5),
	    Percentile(generate, 0.99), generate.size(), Percentile(present, 0.5), Percentile(present, 0.99),
	    present.size()));
	rendered = 0;
	for (auto& values: gpu_ms) {
		values.clear();
	}
}

} // namespace Libs::Graphics
