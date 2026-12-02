#ifndef KYTY_HYBRID_TROPHIES_ASTROTROPHYRELAY_H_
#define KYTY_HYBRID_TROPHIES_ASTROTROPHYRELAY_H_

#include "hybrid/kytyGpuApi.h"
#include "hybrid/trophies/astroTrophyNotice.h"

#include <cstddef>
#include <memory>
#include <span>

namespace astro::trophies {

struct HostTrophies {
	void* user = nullptr;
	int (*fetch_unlock)(void* user, uint32_t* seen, KytyGpuTrophyUnlock* out)                  = nullptr;
	int (*package_path)(void* user, uint32_t service_label, char* path, uint32_t size)         = nullptr;
};

// Notification settings from the launcher's environment, read once.
const notice::Settings& Settings();

// A thread reads the host's new unlocks, resolves their names and icons and queues the cards.
// Stop joins it; neither waits on the renderer.
void StartRelay(const HostTrophies& host);
void StopRelay();

// Decodes a PNG of at most 1024x1024 pixels; null when it is not one.
std::shared_ptr<const notice::Icon> DecodeIcon(std::span<const std::byte> png);

} // namespace astro::trophies

#endif // KYTY_HYBRID_TROPHIES_ASTROTROPHYRELAY_H_
