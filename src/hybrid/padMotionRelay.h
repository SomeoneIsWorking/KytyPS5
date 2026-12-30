#ifndef KYTY_HYBRID_PADMOTIONRELAY_H_
#define KYTY_HYBRID_PADMOTIONRELAY_H_

#include "hybrid/kytyGpuApi.h"

#include <array>
#include <atomic>
#include <chrono>
#include <optional>

namespace Libs::Controller {
struct PadData;
}

namespace Hybrid {

// What the host's pad library is told of the controller's motion sensors (ABI 1.5). The host turns
// angular velocity into the pad's orientation, so switching the sensors off turns that back to rest.
class PadMotionRelay {
public:
	using Clock      = std::chrono::steady_clock;
	using Quaternion = std::array<float, 4>; // x, y, z, w

	// Any thread; ASTROHYBRID_PAD_MOTION=1 at start.
	static void               Enable(bool enabled) { s_enabled.store(enabled, std::memory_order_relaxed); }
	[[nodiscard]] static bool Enabled() { return s_enabled.load(std::memory_order_relaxed); }

	// The relay thread, for each state it reads: what to publish, if anything.
	[[nodiscard]] std::optional<KytyGpuPadMotion> Next(const Libs::Controller::PadData& data, Clock::time_point now);

private:
	[[nodiscard]] KytyGpuPadMotion Read(const Libs::Controller::PadData& data, float seconds);
	[[nodiscard]] KytyGpuPadMotion Return(float seconds);

	inline static std::atomic<bool> s_enabled {false};

	static constexpr Quaternion REST {0.0f, 0.0f, 0.0f, 1.0f};

	bool              m_relaying = false; // the host holds something else than rest
	Clock::time_point m_time;
	std::optional<Quaternion> m_pad; // the controller's orientation at the last read
	Quaternion        m_host = REST; // the orientation the host has from what was published
};

} // namespace Hybrid

#endif // KYTY_HYBRID_PADMOTIONRELAY_H_
