#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTHCELLS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTHCELLS_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace Libs::Graphics {

class CommandBuffer;
class Image;
class RenderContext;
class StreamBuffer;

// The depth of the solid objects for the game's native code, which leaves out models it hides
// (hybrid/kytyGpuSceneDepth.h). The GPU reduces it to the least and the greatest value of each
// CellPixels x CellPixels pixels in host memory; the cells are published when that has completed, and
// nothing waits for them. Reduced only while somebody reads them.
class SceneDepthCells {
public:
	static constexpr uint32_t CellPixels = 8;

	struct About {
		uint64_t number = 0; // counts up from 1
		uint32_t width  = 0; // pixels
		uint32_t height = 0;
		// The projection and the camera's place the depth was drawn with (viewConstants.h).
		std::array<float, 32> camera {};
	};

	explicit SceneDepthCells(RenderContext& context);
	~SceneDepthCells();
	SceneDepthCells(const SceneDepthCells&)            = delete;
	SceneDepthCells& operator=(const SceneDepthCells&) = delete;

	[[nodiscard]] static bool Wanted() noexcept;
	// Any thread. The floats (two a cell) of the newest cells; 0 when their number is not above `after`.
	// They and `about` are copied when `cells` has room for all.
	[[nodiscard]] static uint32_t Latest(uint64_t after, About& about, std::span<float> cells);

	// Render thread, outside a rendering; `depth` keeps its layout.
	void Record(CommandBuffer& buffer, Image& depth, const std::array<float, 32>& camera);

private:
	void Initialize();

	RenderContext&                m_context;
	vk::DescriptorSetLayout       m_descriptors = nullptr;
	vk::PipelineLayout            m_layout      = nullptr;
	// Reading the depth pixel by pixel, and four pixels at a time.
	std::array<vk::Pipeline, 2>   m_pipelines {};
	vk::Sampler                   m_sampler = nullptr;
	std::unique_ptr<StreamBuffer> m_ring;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SCENEDEPTHCELLS_H_
