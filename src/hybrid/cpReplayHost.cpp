// kyty_cp_replay: replays a command-processor capture (KYTY_CP_CAPTURE) through kyty_gpu.so on the
// local Vulkan device, with a hidden window, and reports the command processor's cost per frame.

#include "hybrid/kytyGpuApi.h"
#include "hybrid/kytyGpuCpReplay.h"


#include <algorithm>
#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

namespace {

constexpr const char* Usage =
    "usage: kyty_cp_replay CAPTURE [--out DIR] [--feed capture|free]\n"
    "\n"
    "Replays a command-processor capture (a KYTY_CP_CAPTURE directory) through the kyty_gpu.so this\n"
    "program links (the one beside it): the renderer starts with a hidden window (KYTY_GPU_HIDDEN=1)\n"
    "and the capture's KYTY_/ASTROHYBRID_ environment (env.txt; variables already set win; the\n"
    "program runs itself again so the module loads with it), the capture's guest state is restored\n"
    "and its submissions are fed through the AGC driver entry points.\n"
    "\n"
    "  --out DIR       where frames.csv and replay.json go (default: CAPTURE/replay)\n"
    "  --feed MODE     capture (default): each delta of guest writes waits for the command processor's\n"
    "                  progress at the time the game wrote it, or for a wait on an address it writes;\n"
    "                  free: as fast as the driver admits\n"
    "\n"
    "Outputs: DIR/frames.csv (per command-processor frame: wall, commit time and count, DrawPrep head\n"
    "waits, user-space instructions of the GPU thread), DIR/replay.json (feed totals and the digest of\n"
    "every op the command processors executed, with each draw's register state).\n"
    "Exit status 0 when the replay completed.\n";

void HostLog(void* /*user*/, int level, const char* message) {
	std::fprintf(stderr, "[kyty_gpu %d] %s\n", level, message);
}

// Captured variables the replay leaves out: the capture itself, the game session's own files, and
// ASTROHYBRID_GAME_SPEED, which writes a global in the game's executable (absent in the replay).
inline constexpr std::array<const char*, 4> SessionOnly = {"KYTY_CP_CAPTURE", "KYTY_FRAME_CAPTURE_SOCKET",
                                                           "KYTY_GUEST_MEMORY_MAP", "ASTROHYBRID_GAME_SPEED"};

// Set once the capture's environment is applied (to the capture's path).
inline constexpr const char* EnvironmentApplied = "KYTY_CP_REPLAY_ENVIRONMENT";

bool LoadEnvironment(const std::string& path) {
	std::ifstream in(path);
	if (!in) {
		return false;
	}
	std::string line;
	while (std::getline(in, line)) {
		const auto equals = line.find('=');
		if (equals == std::string::npos) {
			continue;
		}
		const auto name = line.substr(0, equals);
		if (std::any_of(SessionOnly.begin(), SessionOnly.end(),
		                [&](const char* prefix) { return name.rfind(prefix, 0) == 0; })) {
			continue;
		}
		setenv(name.c_str(), line.substr(equals + 1).c_str(), 0);
	}
	return true;
}

} // namespace

int main(int argc, char** argv) {
	std::string capture;
	std::string out;
	std::string feed     = "capture";
	for (int i = 1; i < argc; i++) {
		const std::string arg = argv[i];
		const bool        has = i + 1 < argc;
		if (arg == "--help" || arg == "-h") {
			std::fputs(Usage, stdout);
			return 0;
		}
		if (arg == "--out" && has) {
			out = argv[++i];
		} else if (arg == "--feed" && has) {
			feed = argv[++i];
		} else if (capture.empty() && arg.rfind("--", 0) != 0) {
			capture = arg;
		} else {
			std::fputs(Usage, stderr);
			return 2;
		}
	}
	if (capture.empty() || (feed != "free" && feed != "capture")) {
		std::fputs(Usage, stderr);
		return 2;
	}
	if (out.empty()) {
		out = capture + "/replay";
	}
	std::error_code error;
	std::filesystem::create_directories(out, error);
	if (!LoadEnvironment(capture + "/env.txt")) {
		std::fprintf(stderr, "kyty_cp_replay: %s/env.txt is missing\n", capture.c_str());
		return 1;
	}
	setenv("KYTY_GPU_HIDDEN", "1", 1);
	setenv("KYTY_CP_GAP_STATS", "1", 1);
	unsetenv("KYTY_CP_CAPTURE");
	// kyty_gpu.so is linked, and some of its switches are read when it loads (before main): the
	// program runs again with the capture's environment in place.
	if (const char* applied = std::getenv(EnvironmentApplied); applied == nullptr || capture != applied) {
		setenv(EnvironmentApplied, capture.c_str(), 1);
		execv("/proc/self/exe", argv);
		std::fprintf(stderr, "kyty_cp_replay: cannot run again with the capture's environment: %s\n",
		             std::strerror(errno));
		return 1;
	}

	const KytyGpuApi* api = KytyGpuGetApi(KYTY_GPU_ABI_VERSION);
	if (api == nullptr) {
		std::fprintf(stderr, "kyty_cp_replay: kyty_gpu.so does not support this ABI\n");
		return 1;
	}
	KytyGpuHostCallbacks host {};
	host.struct_size = sizeof(host);
	host.abi_version = KYTY_GPU_ABI_VERSION;
	host.log         = HostLog;
	// No donate_guest_range: Kyty reserves the free guest address space itself.
	if (api->init(&host) != KYTY_GPU_OK || api->start_graphics() != KYTY_GPU_OK) {
		std::fprintf(stderr, "kyty_cp_replay: the renderer did not start\n");
		return 1;
	}
	KytyGpuCpReplayResult result {};
	const int             status = KytyGpuCpReplay(capture.c_str(), feed.c_str(), out.c_str(), &result);
	if (auto* json = std::fopen((out + "/replay.json").c_str(), "w"); json != nullptr) {
		std::fprintf(json,
		             "{\n  \"ok\": %s,\n  \"error\": \"%s\",\n  \"feed\": \"%s\",\n  \"frames\": %u,\n"
		             "  \"submissions\": %" PRIu64 ",\n  \"deltas\": %" PRIu64 ",\n  \"touches\": %" PRIu64 ",\n  \"wait_releases\": %" PRIu64 ",\n  \"kept_cp_bytes\": %" PRIu64
		             ",\n  \"delta_bytes\": %" PRIu64 ",\n  \"restored_bytes\": %" PRIu64
		             ",\n  \"skipped_ranges\": %u,\n  \"instructions\": %s,\n  \"restore_ms\": %.1f,\n"
		             "  \"feed_ms\": %.1f,\n  \"digest\": \"%016" PRIx64 "\",\n  \"digest_ops\": %" PRIu64 "\n}\n",
		             result.ok != 0 ? "true" : "false", result.error, feed.c_str(), result.frames, result.submissions,
		             result.deltas, result.touches, result.wait_releases, result.kept_cp_bytes, result.delta_bytes, result.restored_bytes,
		             result.skipped_ranges, result.instructions != 0 ? "true" : "false", result.restore_ms,
		             result.feed_ms, result.digest, result.digest_ops);
		std::fclose(json);
	}
	std::printf("kyty_cp_replay: %s%s%s, %s feed, %u frames, %" PRIu64 " submissions in %.0f ms (restore %.0f ms, "
	            "%" PRIu64 " of %" PRIu64 " deltas released by a wait), digest %016" PRIx64 " over %" PRIu64 " ops\n",
	            status == 0 ? "ok" : "failed", status == 0 ? "" : ": ", result.error, feed.c_str(), result.frames,
	            result.submissions, result.feed_ms, result.restore_ms, result.wait_releases, result.deltas,
	            result.digest, result.digest_ops);
	std::fflush(stdout);
	if (status != 0) {
		// A failed feed can leave a queue suspended on a wait nothing will answer, and the renderer's
		// shutdown waits for every queue: end here, with the results written.
		std::_Exit(EXIT_FAILURE);
	}
	api->shutdown();
	return 0;
}
