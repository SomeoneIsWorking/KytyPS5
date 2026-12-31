#include "hybrid/kytyGpuDrawPacket.h"

extern "C" uint32_t KytyGpuDrawPacketVersion(void) {
	return KYTY_GPU_DRAW_GROUP_VERSION;
}

extern "C" uint32_t KytyGpuDrawPacketNewestVersion(void) {
	return KYTY_GPU_DRAW_GROUP_VERSION_RANGES;
}
