#ifndef KYTY_HYBRID_KYTYGPUCPREPLAY_H_
#define KYTY_HYBRID_KYTYGPUCPREPLAY_H_

/* kyty_gpu.so's command-processor replay entry points (graphics/guest_gpu/capture/cpReplay.h) for
 * kyty_cp_replay, which links the module (a dlopen cannot place its static TLS). Call
 * KytyGpuCpReplay after init and start_graphics. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KytyGpuCpReplayResult {
	int32_t  ok;
	uint32_t frames;
	uint64_t submissions;
	uint64_t deltas;
	uint64_t touches; /* pages rewritten unchanged, written again */
	uint64_t kept_cp_bytes;
	uint64_t wait_releases; /* capture feed: deltas written early for a suspended wait */
	uint64_t delta_bytes;
	uint64_t restored_bytes;
	uint32_t skipped_ranges;
	int32_t  instructions; /* frames.csv counts instructions */
	double   restore_ms;
	double   feed_ms;
	uint64_t digest; /* the command processors' op digest (GuestGpu::OpDigest) */
	uint64_t digest_ops;
	char     error[256];
} KytyGpuCpReplayResult;

/* feed: "free" or "capture"; output: the directory for frames.csv. Returns 0 on success. */
__attribute__((visibility("default"))) int KytyGpuCpReplay(const char* capture, const char* feed,
                                                           const char* output, KytyGpuCpReplayResult* result);

#ifdef __cplusplus
}
#endif

#endif /* KYTY_HYBRID_KYTYGPUCPREPLAY_H_ */
