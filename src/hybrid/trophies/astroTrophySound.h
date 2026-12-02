// The trophy chime through SDL3 on the default playback device, mixed by SDL beside the game's
// own audio. Owned by the present thread; Play only queues samples and never waits.
// Adapted from Dragon's Crown Pro PC (src/trophies/trophy_sound.h, GPL-2.0).
#ifndef KYTY_HYBRID_TROPHIES_ASTROTROPHYSOUND_H_
#define KYTY_HYBRID_TROPHIES_ASTROTROPHYSOUND_H_

#include "hybrid/trophies/astroTrophyNotice.h"

#include <SDL3/SDL.h>

#include <cstring>
#include <vector>

namespace astro::trophies::notice {

class SoundPlayer {
public:
	SoundPlayer() = default;
	~SoundPlayer() { Close(); }
	SoundPlayer(const SoundPlayer&)            = delete;
	SoundPlayer& operator=(const SoundPlayer&) = delete;

	// False when nothing plays: muted, no audio device or an SDL failure.
	bool Play(float gain) {
		if (gain <= 0.0f || !Open()) {
			return false;
		}
		SDL_ClearAudioStream(stream_);
		SDL_SetAudioStreamGain(stream_, gain);
		return SDL_PutAudioStreamData(stream_, samples_.data(), static_cast<int>(samples_.size() * sizeof(float)));
	}

	void Close() {
		if (stream_ != nullptr) {
			SDL_DestroyAudioStream(stream_);
			stream_ = nullptr;
		}
		if (owns_audio_) {
			SDL_QuitSubSystem(SDL_INIT_AUDIO);
			owns_audio_ = false;
		}
	}

	[[nodiscard]] const char* Problem() const { return problem_; }

private:
	bool Open() {
		if (stream_ != nullptr) {
			return true;
		}
		if (failed_) {
			return false;
		}
		if (!SDL_WasInit(SDL_INIT_AUDIO)) {
			if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
				return Fail();
			}
			owns_audio_ = true;
		}
		samples_                = SynthesizeChime();
		const SDL_AudioSpec spec {SDL_AUDIO_F32, 1, kChimeRate};
		stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
		if (stream_ == nullptr) {
			return Fail();
		}
		SDL_ResumeAudioStreamDevice(stream_);
		return true;
	}

	bool Fail() {
		failed_ = true;
		std::strncpy(problem_, SDL_GetError(), sizeof(problem_) - 1);
		return false;
	}

	bool               owns_audio_ = false;
	bool               failed_     = false;
	char               problem_[160] {};
	std::vector<float> samples_;
	SDL_AudioStream*   stream_ = nullptr;
};

} // namespace astro::trophies::notice

#endif // KYTY_HYBRID_TROPHIES_ASTROTROPHYSOUND_H_
