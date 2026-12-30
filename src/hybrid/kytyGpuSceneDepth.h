#ifndef KYTY_HYBRID_KYTYGPUSCENEDEPTH_H_
#define KYTY_HYBRID_KYTYGPUSCENEDEPTH_H_

/* kyty_gpu.so's scene depth for native code in the game's process: the depth of the solid objects of
 * the newest frame the GPU has drawn, as the least and the greatest value of each 8x8 pixels. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KytyGpuSceneDepthAbout {
	uint64_t number; /* counts up from 1 */
	uint32_t width;  /* pixels */
	uint32_t height;
	float    projection[16]; /* the camera it was drawn with, row vectors */
	float    camera[16];     /* its place in the world, the inverse of the view matrix */
} KytyGpuSceneDepthAbout;

/* The floats of the newest depth, two a cell, row by row from the top; 0 when its number is not above
 * `after`. It is copied to `cells` and described in `about` when `capacity` floats hold it. Any thread;
 * the depth is only prepared while this is called. */
__attribute__((visibility("default"))) uint32_t KytyGpuSceneDepth(uint64_t                after,
                                                                  KytyGpuSceneDepthAbout* about,
                                                                  float* cells, uint32_t capacity);

#ifdef __cplusplus
}
#endif

#endif /* KYTY_HYBRID_KYTYGPUSCENEDEPTH_H_ */
