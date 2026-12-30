#include "hybrid/kytyGpuOptions.h"

#include "hybrid/padMotionRelay.h"

extern "C" int KytyGpuSetOption(uint32_t option, uint32_t value) {
	switch (option) {
		case KYTY_GPU_OPTION_MOTION_CONTROLS: Hybrid::PadMotionRelay::Enable(value != 0); return 1;
		default: return 0;
	}
}

