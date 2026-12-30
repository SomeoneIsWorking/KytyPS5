#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWGEOMETRY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWGEOMETRY_H_

#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shader.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace Libs::Graphics {

struct PreparedIndexBuffer {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::IndexType  type   = vk::IndexType::eUint16;

	bool operator==(const PreparedIndexBuffer&) const = default;
};

struct PreparedVertexBuffers {
	static constexpr uint32_t MaxBuffers = ShaderVertexInputInfo::RES_MAX;

	std::array<vk::Buffer, MaxBuffers>     buffers {};
	std::array<vk::DeviceSize, MaxBuffers> offsets {};
	std::array<vk::DeviceSize, MaxBuffers> sizes {};
	uint32_t                               count = 0;

	bool operator==(const PreparedVertexBuffers& other) const {
		return count == other.count &&
		       std::equal(buffers.begin(), buffers.begin() + count, other.buffers.begin()) &&
		       std::equal(offsets.begin(), offsets.begin() + count, other.offsets.begin()) &&
		       std::equal(sizes.begin(), sizes.begin() + count, other.sizes.begin());
	}
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_DRAWGEOMETRY_H_
