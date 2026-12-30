#include "graphics/host_gpu/renderer/fsrStats.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/ffxDevice.h"
#include "graphics/host_gpu/renderer/ffxDeviceFunctions.h"
#include "graphics/host_gpu/renderer/fsrInputs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace Libs::Graphics::Fsr {

namespace {

inline constexpr std::array<const char*, static_cast<size_t>(Skip::Count)> SKIP_NAMES {
    "no-inputs", "no-camera", "format", "no-context", "prepare", "dispatch"};
inline constexpr int64_t SUMMARY_NS      = 10'000'000'000;
inline constexpr double  DEGREES_PER_RAD = 57.29577951308232;

class StatsRecord {
public:
	inline static std::mutex                                             mutex;
	inline static uint64_t                                               real = 0, generated = 0, presents = 0;
	inline static uint64_t                                               generated_frame = 0;
	inline static std::array<uint64_t, static_cast<size_t>(Skip::Count)> skips {};
	inline static int64_t                                                present_ns = 0;
	inline static std::vector<double>                                    intervals;
	inline static int64_t                                                print_ns = 0;
};

int64_t NowNs() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

double Percentile(std::vector<double>& values, double fraction) {
	if (values.empty()) {
		return 0.0;
	}
	const auto nth = values.begin() + static_cast<std::ptrdiff_t>(fraction * static_cast<double>(values.size() - 1));
	std::nth_element(values.begin(), nth, values.end());
	return *nth;
}

// Under StatsRecord::mutex.
void Summary(int64_t now) {
	using S = StatsRecord;
	const double seconds = static_cast<double>(now - S::print_ns) / 1e9;
	S::print_ns          = now;
	std::string skipped;
	for (size_t i = 0; i < S::skips.size(); i++) {
		if (S::skips[i] != 0) {
			skipped += " " + std::string(SKIP_NAMES[i]) + "=" + std::to_string(S::skips[i]);
		}
	}
	double sum = 0.0, squares = 0.0;
	for (const double interval: S::intervals) {
		sum += interval;
		squares += interval * interval;
	}
	const double count    = static_cast<double>(S::intervals.size());
	const double mean     = count == 0 ? 0.0 : sum / count;
	const double variance = count == 0 ? 0.0 : std::max(0.0, squares / count - mean * mean);
	const auto [low, high] = std::minmax_element(S::intervals.begin(), S::intervals.end());
	const double minimum   = count == 0 ? 0.0 : *low;
	const double maximum   = count == 0 ? 0.0 : *high;
	const double p50       = Percentile(S::intervals, 0.5);
	const double p99       = Percentile(S::intervals, 0.99);
	const auto   last      = FrameInputs::Find(S::generated_frame).value_or(FrameInput {});
	uint64_t     used = 0, budget = 0;
	Ffx::Device::VideoMemory(used, budget);
	Log::WriteToConsoleAndLog(fmt::sprintf(
	    "FSR FG %.0fs: %llu presents (%.1f/s), %llu rendered (%.1f/s), %llu generated | not generated:%s | present "
	    "interval mean %.2f ms, sd %.2f, p50 %.2f, p99 %.2f, min %.2f, max %.2f | inputs %llu, %ux%u, jitter %.3f %.3f "
	    "px, frame %.1f ms, camera near %.3f far %.1f vfov %.1f deg | FSR descriptor sets %u | video memory %llu of "
	    "%llu MiB\n",
	    seconds, static_cast<unsigned long long>(S::presents), static_cast<double>(S::presents) / seconds,
	    static_cast<unsigned long long>(S::real), static_cast<double>(S::real) / seconds,
	    static_cast<unsigned long long>(S::generated), skipped.empty() ? std::string(" none") : skipped, mean / 1e6,
	    std::sqrt(variance) / 1e6, p50 / 1e6, p99 / 1e6, minimum / 1e6, maximum / 1e6,
	    static_cast<unsigned long long>(FrameInputs::TakeTagCount()), last.width, last.height, last.jitter[0],
	    last.jitter[1], last.frame_ms, last.camera.near_plane, last.camera.far_plane,
	    last.camera.fov_vertical * DEGREES_PER_RAD, Ffx::DeviceFunctions::SetsLive(),
	    static_cast<unsigned long long>(used >> 20), static_cast<unsigned long long>(budget >> 20)));
	S::real = S::generated = S::presents = 0;
	S::skips                             = {};
	S::intervals.clear();
}

} // namespace

void PresentStats::PresentEnd() {
	std::scoped_lock lock(StatsRecord::mutex);
	const auto       now = NowNs();
	if (StatsRecord::present_ns != 0) {
		StatsRecord::intervals.push_back(static_cast<double>(now - StatsRecord::present_ns));
	}
	StatsRecord::present_ns = now;
	StatsRecord::presents++;
	if (StatsRecord::print_ns == 0) {
		StatsRecord::print_ns = now;
	} else if (now - StatsRecord::print_ns >= SUMMARY_NS) {
		Summary(now);
	}
}

void PresentStats::Finish() {
	std::scoped_lock lock(StatsRecord::mutex);
	if (StatsRecord::print_ns != 0) {
		Summary(NowNs());
	}
	StatsRecord::print_ns = StatsRecord::present_ns = 0;
}

void PresentStats::Rendered() {
	std::scoped_lock lock(StatsRecord::mutex);
	StatsRecord::real++;
}

void PresentStats::Generated(uint64_t frame) {
	std::scoped_lock lock(StatsRecord::mutex);
	StatsRecord::generated++;
	StatsRecord::generated_frame = frame;
}

void PresentStats::Skipped(Skip reason) {
	std::scoped_lock lock(StatsRecord::mutex);
	StatsRecord::skips[static_cast<size_t>(reason)]++;
}

} // namespace Libs::Graphics::Fsr
