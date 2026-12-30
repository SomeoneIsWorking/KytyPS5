#include "hybrid/kytyGpuCpReplay.h"

#include "graphics/guest_gpu/capture/cpReplay.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/presentation/window.h"
#include "hybrid/kytyGpuOptions.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace {

// KYTY_CP_REPLAY_OPTION=<option>@<frames>: an option of kytyGpuOptions.h goes on and off in turn, each
// for so many frames, as the player's menu changes it while the game runs. "fsr" for the upscaling.
std::function<void(uint32_t)> OptionChanges() {
	unsigned    option = 0;
	unsigned    every  = 0;
	const auto* value  = std::getenv("KYTY_CP_REPLAY_OPTION");
	if (value != nullptr && std::sscanf(value, "fsr@%u", &every) == 1 && every != 0) {
		return [every](uint32_t frame) {
			if (frame % every == 0) {
				const auto on = frame / every % 2;
				// The recorded frames keep their numbers: from the first on.
				std::printf("Replay: frame %u, FSR upscaling is %u: %s\n", frame, on,
				            KytyGpuUpscaleFrom(0, on) != 0 ? "changed" : "refused");
			}
		};
	}
	if (value == nullptr || std::sscanf(value, "%u@%u", &option, &every) != 2 || every == 0) {
		return {};
	}
	return [option, every](uint32_t frame) {
		if (frame % every == 0) {
			const auto on = frame / every % 2;
			std::printf("Replay: frame %u, option %u is %u: %s\n", frame, option, on,
			            KytyGpuSetOption(option, on) != 0 ? "changed" : "refused");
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

} // namespace

extern "C" int KytyGpuCpReplay(const char* capture, const char* feed, const char* output,
                               KytyGpuCpReplayResult* result) {
	namespace Capture = Libs::Graphics::CpCapture;
	if (capture == nullptr || output == nullptr || result == nullptr) {
		return -1;
	}
	*result = {};
	Capture::ReplayOptions options;
	options.directory = capture;
	options.output    = output;
	options.feed      = feed != nullptr && std::strcmp(feed, "capture") == 0 ? Capture::Feed::Capture : Capture::Feed::Free;
	options.on_frame  = FrameMarks(OptionChanges());
	Libs::Graphics::CommandProcessor::EnableOpDigest();
	const auto replay      = Capture::Replay(options);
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
