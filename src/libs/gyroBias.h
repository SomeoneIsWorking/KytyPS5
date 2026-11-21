#ifndef EMULATOR_INCLUDE_EMULATOR_GYRO_BIAS_H_
#define EMULATOR_INCLUDE_EMULATOR_GYRO_BIAS_H_

#include <array>
#include <cmath>
#include <cstdint>

namespace Libs::Controller {

// Zero-rate gyro offset, learned while the pad lies still, and removed from every reading.
//
// SDL's Switch driver reads the pad's factory zero-rate offset but never subtracts it, and nothing
// after it does either. A genuine Pro Controller lying on a table read +5.0, -0.9, -1.9 deg/s (noise
// 0.05 deg/s), so the game saw a constant up/down rotation.
//
// A sample counts as still when every gyro axis stays within GYRO_SPREAD of the window's first sample
// and gravity stays within ACCEL_SPREAD of its first value. After WINDOW_US of still samples the window
// mean becomes the offset, and it keeps being refreshed while the pad stays still (offsets drift with
// temperature).
//
// Gravity is compared smoothed over about 50 samples (~0.25 s at 200 Hz): that cuts accelerometer noise
// (about 0.001 G on these pads) tenfold, so ACCEL_SPREAD can be 0.01 G, about 0.6 degrees of tilt.
// A steady tilt faster than about 0.75 deg/s then moves gravity past it within the second.
//
// Ceiling: a steady turn about the vertical axis slower than GYRO_SPREAD, or a steady tilt slower than
// about 0.75 deg/s, held for a whole second, looks like rest and would be learned as offset (an error
// below those rates, against the 5 deg/s removed). Hands are not that steady. If it ever matters, the
// upgrade is an explicit "calibrate now" action.
class GyroBias {
public:
	static constexpr float    GYRO_SPREAD  = 0.0175f; // rad/s (1 deg/s); rest noise is ~0.001 rad/s
	static constexpr float    ACCEL_SPREAD = 0.01f;   // G; 1 degree of tilt moves gravity by 0.017 G
	static constexpr float    ACCEL_SMOOTH = 0.02f;   // per-sample weight of the newest accelerometer reading
	static constexpr uint32_t ACCEL_SETTLE = 50;      // samples until the smoothed gravity is trustworthy
	static constexpr uint64_t WINDOW_US    = 1000000;
	static constexpr uint64_t GAP_US       = 100000; // a longer pause between samples restarts the window

	// gyro in rad/s, accel the latest accelerometer reading in G, time_us the sensor timestamp.
	// Returns true when this sample completed a still window and updated the offset.
	bool Add(const float* gyro, const std::array<float, 3>& accel, uint64_t time_us) {
		for (int i = 0; i < 3; i++) {
			m_accel[i] = m_accel_samples != 0 ? m_accel[i] + ACCEL_SMOOTH * (accel[i] - m_accel[i]) : accel[i];
		}
		// A window starts only once the smoothing has settled, so its gravity reference is not one noisy sample.
		const bool settled = m_accel_samples >= ACCEL_SETTLE;
		m_accel_samples += settled ? 0 : 1;
		const bool continues = settled && m_count != 0 && time_us >= m_last_us && time_us - m_last_us <= GAP_US &&
		                       Near(gyro, m_first_gyro.data(), GYRO_SPREAD) &&
		                       Near(m_accel.data(), m_first_accel.data(), ACCEL_SPREAD);
		if (!continues) {
			m_start_us    = time_us;
			m_first_gyro  = {gyro[0], gyro[1], gyro[2]};
			m_first_accel = m_accel;
			m_sum         = {0.0, 0.0, 0.0};
			m_count       = 0;
		}
		for (int i = 0; i < 3; i++) {
			m_sum[i] += gyro[i];
		}
		m_count++;
		m_last_us = time_us;
		if (time_us - m_start_us < WINDOW_US) {
			return false;
		}
		for (int i = 0; i < 3; i++) {
			m_value[i] = static_cast<float>(m_sum[i] / m_count);
		}
		m_valid = true;
		m_count = 0;
		return true;
	}

	void Apply(float* gyro) const {
		if (m_valid) {
			for (int i = 0; i < 3; i++) {
				gyro[i] -= m_value[i];
			}
		}
	}

	[[nodiscard]] bool                        Valid() const { return m_valid; }
	[[nodiscard]] const std::array<float, 3>& Value() const { return m_value; }

private:
	static bool Near(const float* a, const float* b, float spread) {
		return std::fabs(a[0] - b[0]) <= spread && std::fabs(a[1] - b[1]) <= spread &&
		       std::fabs(a[2] - b[2]) <= spread;
	}

	std::array<float, 3>  m_value {};
	bool                  m_valid = false;
	std::array<float, 3>  m_first_gyro {};
	std::array<float, 3>  m_first_accel {};
	std::array<float, 3>  m_accel {};
	uint32_t              m_accel_samples = 0;
	std::array<double, 3> m_sum {};
	uint32_t              m_count    = 0;
	uint64_t              m_start_us = 0;
	uint64_t              m_last_us  = 0;
};

} // namespace Libs::Controller

#endif /* EMULATOR_INCLUDE_EMULATOR_GYRO_BIAS_H_ */
