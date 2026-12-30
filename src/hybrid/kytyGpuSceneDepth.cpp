#include "hybrid/kytyGpuSceneDepth.h"

#include "graphics/host_gpu/renderer/sceneDepthCells.h"

#include <algorithm>
#include <span>

extern "C" uint32_t KytyGpuSceneDepth(uint64_t after, KytyGpuSceneDepthAbout* about, float* cells,
                                      uint32_t capacity) {
	using Libs::Graphics::SceneDepthCells;
	SceneDepthCells::About newest;
	const auto             floats = SceneDepthCells::Latest(after, newest, {cells, capacity});
	if (floats != 0 && floats <= capacity) {
		about->number     = newest.number;
		about->width      = newest.width;
		about->height     = newest.height;
		const auto camera = std::span(newest.camera);
		std::ranges::copy(camera.first<16>(), about->projection);
		std::ranges::copy(camera.last<16>(), about->camera);
	}
	return floats;
}
