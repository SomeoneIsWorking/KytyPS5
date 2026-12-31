#ifndef KYTY_HYBRID_KYTYGPUOPTIONS_H_
#define KYTY_HYBRID_KYTYGPUOPTIONS_H_

/* kyty_gpu.so's options that change while the game runs, for native code in the game's process. The
 * environment gives each its value at start. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KYTY_GPU_OPTION_MOTION_CONTROLS  1u /* 0 or 1 */
#define KYTY_GPU_OPTION_FULLSCREEN       2u /* 0 or 1 */
#define KYTY_GPU_OPTION_FRAME_GENERATION 3u /* 0 or 1; not with DLSS-G or the low latency mode, nor on a device that cannot run FSR */
#define KYTY_GPU_OPTION_FSR_UPSCALING    4u /* 0 or 1: made ready for KytyGpuUpscaleFrom; not with DLSS, nor on such a device */
#define KYTY_GPU_OPTION_CONTACT_SHADOWS  5u /* 0 or 1, 1 at start: the sun's fine shadows near the camera */

/* Any thread. 0 for an option this renderer does not have or cannot change now, else 1. */
__attribute__((visibility("default"))) int KytyGpuSetOption(uint32_t option, uint32_t value);

/* Any thread. Whether the option can be chosen: 0 while FSR cannot run, for want of a device feature or
 * after its setup failed, and while DLSS or the low latency mode has its place. It may change while the
 * game runs. */
__attribute__((visibility("default"))) int KytyGpuOptionAvailable(uint32_t option);

/* FSR in place of the game's temporal upscale from the game's frame `frame` on, the number in the constants
 * of that pass; told before the commands of that frame are submitted. 0 when this renderer cannot. */
__attribute__((visibility("default"))) int KytyGpuUpscaleFrom(uint32_t frame, uint32_t on);

/* Any thread. The window's size in the screen's pixels, whatever the desktop's scaling. 0, and nothing
 * written, before there is a window. */
__attribute__((visibility("default"))) int KytyGpuWindowSize(uint32_t* width, uint32_t* height);

/* Called on the window's thread when the player changes an option past KytyGpuSetOption (F11, Alt+Enter,
 * the desktop). One listener; NULL for none. */
typedef void (*KytyGpuOptionListener)(uint32_t option, uint32_t value);
__attribute__((visibility("default"))) void KytyGpuListenOptions(KytyGpuOptionListener listener);

#ifdef __cplusplus
}
#endif

#endif /* KYTY_HYBRID_KYTYGPUOPTIONS_H_ */
