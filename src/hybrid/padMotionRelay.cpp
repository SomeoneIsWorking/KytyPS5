#include "hybrid/padMotionRelay.h"

#include "libs/padData.h"

#include <algorithm>
#include <cmath>

namespace Hybrid {
namespace {

using Quaternion = PadMotionRelay::Quaternion;

constexpr float GRAVITY      = 9.80665f;
constexpr float MIN_SECONDS  = 0.0005f;
constexpr float MAX_SECONDS  = 0.1f;
constexpr float RETURN_RATE  = 20.0f; // rad/s, so half a turn takes 0.16 s
constexpr float RETURN_CLOSE = 0.001f;

Quaternion Multiply(const Quaternion& a, const Quaternion& b) {
	return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
	        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
	        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
	        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}

// The rotation from `from` to `to` as a vector in the frame of the body.
std::array<float, 3> Turn(const Quaternion& from, const Quaternion& to) {
	const auto  turn  = Multiply({-from[0], -from[1], -from[2], from[3]}, to);
	const float sign  = turn[3] < 0.0f ? -1.0f : 1.0f;
	const float sine  = std::sqrt(turn[0] * turn[0] + turn[1] * turn[1] + turn[2] * turn[2]);
	const float angle = 2.0f * std::atan2(sine, sign * turn[3]);
	const float scale = sine > 1.0e-6f ? sign * angle / sine : sign * 2.0f;
	return {turn[0] * scale, turn[1] * scale, turn[2] * scale};
}

Quaternion Turned(const Quaternion& orientation, const float (&rate)[3], float seconds) {
	const float speed = std::sqrt(rate[0] * rate[0] + rate[1] * rate[1] + rate[2] * rate[2]);
	const float half  = 0.5f * speed * seconds;
	const float scale = speed > 1.0e-6f ? std::sin(half) / speed : 0.5f * seconds;
	auto        next  = Multiply(orientation, {rate[0] * scale, rate[1] * scale, rate[2] * scale, std::cos(half)});
	const float size  = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3]);
	for (auto& part: next) {
		part /= size;
	}
	return next;
}

} // namespace

std::optional<KytyGpuPadMotion> PadMotionRelay::Next(const Libs::Controller::PadData& data, Clock::time_point now) {
	const float seconds = m_relaying ? std::chrono::duration<float>(now - m_time).count() : 0.0f;
	m_time              = now;
	if (Enabled()) {
		m_relaying = true;
		return Read(data, seconds);
	}
	m_pad.reset();
	if (!m_relaying) {
		return std::nullopt;
	}
	return Return(seconds);
}

KytyGpuPadMotion PadMotionRelay::Read(const Libs::Controller::PadData& data, float seconds) {
	KytyGpuPadMotion motion {{data.acceleration_x * GRAVITY, data.acceleration_y * GRAVITY,
	                          data.acceleration_z * GRAVITY},
	                         {data.angular_velocity_x, data.angular_velocity_y, data.angular_velocity_z}};
	const Quaternion pad {data.orientation_x, data.orientation_y, data.orientation_z, data.orientation_w};
	const bool       steady  = seconds > MIN_SECONDS && seconds < MAX_SECONDS;
	const auto       at_rest = [](float rate) { return rate == 0.0f; };
	// A pad without a gyroscope (the tilt emulated on the right stick) reports its orientation only.
	if (m_pad && steady && std::ranges::all_of(motion.angular_velocity, at_rest)) {
		const auto turn = Turn(*m_pad, pad);
		for (size_t axis = 0; axis < turn.size(); ++axis) {
			motion.angular_velocity[axis] = turn[axis] / seconds;
		}
	}
	m_pad = pad;
	if (steady) {
		m_host = Turned(m_host, motion.angular_velocity, seconds);
	}
	return motion;
}

KytyGpuPadMotion PadMotionRelay::Return(float seconds) {
	KytyGpuPadMotion motion {{0.0f, GRAVITY, 0.0f}, {}};
	const auto       turn  = Turn(m_host, REST);
	const float      angle = std::sqrt(turn[0] * turn[0] + turn[1] * turn[1] + turn[2] * turn[2]);
	if (angle < RETURN_CLOSE) {
		m_host     = REST;
		m_relaying = false; // this sample, at rest, is the last
		return motion;
	}
	if (seconds > MIN_SECONDS && seconds < MAX_SECONDS) {
		const float rate = std::min(RETURN_RATE, angle / seconds);
		for (size_t axis = 0; axis < turn.size(); ++axis) {
			motion.angular_velocity[axis] = turn[axis] / angle * rate;
		}
		m_host = Turned(m_host, motion.angular_velocity, seconds);
	}
	return motion;
}

} // namespace Hybrid
