#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRSTATS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRSTATS_H_

#include <cstdint>

// FSR frame generation's console line, every 10 s and when it is turned off: "FSR FG 10s: <presents> (<per s>), <rendered>,
// <generated> | not generated: <reason>=<count>... | present interval mean, sd, p50, p99, min, max |
// inputs <tagged frames>, <size>, jitter, frame time, camera | FSR descriptor sets | video memory".
namespace Libs::Graphics::Fsr {

enum class Skip : uint32_t { NoInputs, NoCamera, Format, NoContext, Prepare, Dispatch, Count };

class PresentStats {
public:
	PresentStats() = delete;

	// Present thread.
	static void PresentEnd();
	static void Finish(); // turned off: the line of what is left, and the time off is no interval
	static void Rendered();
	static void Generated(uint64_t frame);
	static void Skipped(Skip reason);
};

} // namespace Libs::Graphics::Fsr

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_FSRSTATS_H_
