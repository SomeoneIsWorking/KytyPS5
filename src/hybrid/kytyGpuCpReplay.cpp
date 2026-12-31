#include "hybrid/kytyGpuCpReplay.h"

#include "graphics/guest_gpu/capture/cpReplay.h"
#include "graphics/guest_gpu/capture/drawLeaveOut.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/host_gpu/vramStats.h"
#include "graphics/presentation/window.h"
#include "hybrid/kytyGpuOptions.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace VramStats = Libs::Graphics::VramStats;

// KYTY_CP_REPLAY_OPTION=<option>@<frames>[:<first>],...: options of kytyGpuOptions.h, "fsr" for the upscaling,
// go on and off in turn, each for so many frames and from <first> (default 0) on, as the player's menu changes
// them while the game runs. With KYTY_VRAM_STATS=1 each change says how much the renderer's images hold.
struct OptionChange {
	bool     fsr    = false;
	unsigned option = 0;
	unsigned every  = 0;
	unsigned first  = 0;

	void operator()(uint32_t frame) const {
		if (frame % every != 0) {
			return;
		}
		const auto on = (frame / every + first) % 2;
		// The recorded frames keep their numbers: from the first on.
		const auto changed = fsr ? KytyGpuUpscaleFrom(0, on) : KytyGpuSetOption(option, on);
		const auto images  = VramStats::Totals(VramStats::Kind::Image);
		std::printf("Replay: frame %u, %s is %u: %s, images %.1f MiB (%lld)\n", frame,
		            fsr ? "option fsr" : ("option " + std::to_string(option)).c_str(), on,
		            changed != 0 ? "changed" : "refused", VramStats::ToMiB(images.bytes[1]),
		            static_cast<long long>(images.count[1]));
	}
};

std::optional<OptionChange> ParseOptionChange(const std::string& text) {
	OptionChange change;
	const auto   at = text.find('@');
	if (at == std::string::npos) {
		return std::nullopt;
	}
	change.fsr = text.substr(0, at) == "fsr";
	if (!change.fsr && std::sscanf(text.c_str(), "%u@", &change.option) != 1) {
		return std::nullopt;
	}
	if (std::sscanf(text.c_str() + at, "@%u:%u", &change.every, &change.first) < 1 || change.every == 0) {
		return std::nullopt;
	}
	return change;
}

std::function<void(uint32_t)> OptionChanges() {
	const auto* value = std::getenv("KYTY_CP_REPLAY_OPTION");
	if (value == nullptr) {
		return {};
	}
	std::vector<OptionChange> changes;
	std::istringstream        list(value);
	for (std::string text; std::getline(list, text, ',');) {
		const auto change = ParseOptionChange(text);
		if (!change) {
			std::printf("Replay: KYTY_CP_REPLAY_OPTION: \"%s\" is no <option>@<frames>[:<first>]\n", text.c_str());
			return {};
		}
		changes.push_back(*change);
	}
	return [changes = std::move(changes)](uint32_t frame) {
		for (const auto& change: changes) {
			change(frame);
		}
	};
}

// KYTY_CP_REPLAY_MARKS=1: a line per frame with the presents so far, to place what else is logged.
std::function<void(uint32_t)> FrameMarks(std::function<void(uint32_t)> next) {
	const auto* value = std::getenv("KYTY_CP_REPLAY_MARKS");
	if (value == nullptr || std::strcmp(value, "1") != 0) {
		return next;
	}
	return [next = std::move(next)](uint32_t frame) {
		const auto presents = Libs::Graphics::WindowPresentedFrames();
		std::printf("Replay: frame %u, %llu presented\n", frame, static_cast<unsigned long long>(presents));
		if (next) {
			next(frame);
		}
		std::fflush(stdout);
	};
}

// KYTY_CP_REPLAY_LEAVE_OUT=<colours>@<width>x<height>,...: the passes whose indexed draws are left
// out (drawLeaveOut.h). False for text that is no such list.
bool LeaveOutDraws() {
	const auto* value = std::getenv("KYTY_CP_REPLAY_LEAVE_OUT");
	if (value == nullptr) {
		return true;
	}
	const auto passes = Libs::Graphics::CpCapture::DrawLeaveOut::Parse(value);
	if (passes) {
		Libs::Graphics::CpCapture::g_draw_leave_out.Set(*passes);
	}
	return passes.has_value();
}

} // namespace

extern "C" int KytyGpuCpReplay(const char* capture, const char* feed, const char* output,
                               KytyGpuCpReplayResult* result) {
	namespace Capture = Libs::Graphics::CpCapture;
	if (capture == nullptr || output == nullptr || result == nullptr) {
		return -1;
	}
	*result = {};
	if (!LeaveOutDraws()) {
		std::snprintf(result->error, sizeof(result->error),
		              "KYTY_CP_REPLAY_LEAVE_OUT is no <colours>@<width>x<height>,...");
		return 1;
	}
	Capture::ReplayOptions options;
	options.directory = capture;
	options.output    = output;
	options.feed      = feed != nullptr && std::strcmp(feed, "capture") == 0 ? Capture::Feed::Capture : Capture::Feed::Free;
	options.on_frame  = FrameMarks(OptionChanges());
	Libs::Graphics::CommandProcessor::EnableOpDigest();
	const auto replay      = Capture::Replay(options);
	Capture::g_draw_leave_out.Print();
	result->ok             = replay.ok ? 1 : 0;
	result->frames         = replay.frames;
	result->submissions    = replay.submissions;
	result->deltas         = replay.deltas;
	result->touches        = replay.touches;
	result->kept_cp_bytes  = replay.kept_cp_bytes;
	result->wait_releases  = replay.wait_releases;
	result->delta_bytes    = replay.delta_bytes;
	result->restored_bytes = replay.restored_bytes;
	result->skipped_ranges = replay.skipped_ranges;
	result->instructions   = replay.instructions ? 1 : 0;
	result->restore_ms     = replay.restore_ms;
	result->feed_ms        = replay.feed_ms;
	result->digest         = replay.digest;
	result->digest_ops     = replay.digest_ops;
	std::snprintf(result->error, sizeof(result->error), "%s", replay.error.c_str());
	return replay.ok ? 0 : 1;
}
