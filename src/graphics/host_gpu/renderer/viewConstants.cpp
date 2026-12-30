#include "graphics/host_gpu/renderer/viewConstants.h"

#include "graphics/host_gpu/renderer/pipeline/descriptors.h"

#include <cmath>
#include <cstdint>

namespace Libs::Graphics {

namespace {

constexpr uint64_t BufferBytes      = 576;
constexpr uint64_t ProjectionOffset = 128;
// The render aspect (m[5] / m[0]), which the AstroHybrid ultrawide patch sets to the display's: from
// square to a little beyond 32:9.
constexpr float MinAspect = 1.0f;
constexpr float MaxAspect = 4.0f;

bool IsPerspective(const float* m) {
	const auto zero   = [](float v) { return std::fabs(v) < 1e-6f; };
	const auto aspect = m[5] / m[0];
	return m[0] > 0.2f && m[5] > 0.2f && zero(m[1]) && zero(m[4]) && zero(m[15]) &&
	       std::fabs(std::fabs(m[11]) - 1.0f) <= 1e-5f && aspect >= MinAspect && aspect <= MaxAspect;
}

} // namespace

const float* FindViewConstants(const PreparedBindings& stage) {
	for (const auto& source: stage.buffer_sources) {
		if (source.address == 0 || source.size != BufferBytes) {
			continue;
		}
		const auto* constants = reinterpret_cast<const float*>(source.address + ProjectionOffset);
		if (IsPerspective(constants)) {
			return constants;
		}
	}
	return nullptr;
}

} // namespace Libs::Graphics
