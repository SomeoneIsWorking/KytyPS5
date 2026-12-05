#include "hybrid/kytyGpuCpReplay.h"

#include "graphics/guest_gpu/capture/cpReplay.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"

#include <cstdio>
#include <cstring>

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
