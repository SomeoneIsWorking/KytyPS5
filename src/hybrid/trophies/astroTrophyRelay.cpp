#include "hybrid/trophies/astroTrophyRelay.h"

#include "common/emulatorConfig.h"
#include "common/trophies.h"
#include "graphics/presentation/systemOverlay.h"
#include "stb_image.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace astro::trophies {

namespace {

constexpr int  kMaxIconSide  = 1024;
constexpr auto kPollInterval = std::chrono::milliseconds(250);

const char* Environment(const char* name) {
	return std::getenv(name);
}

class Relay {
public:
	void Start(const HostTrophies& host) {
		std::lock_guard lock(lifecycle_);
		if (thread_.joinable() || host.fetch_unlock == nullptr) {
			return;
		}
		host_ = host;
		stop_ = false;
		thread_ = std::thread([this] { Run(); });
		std::fprintf(stderr, "[trophy] notifications %s (%s)\n", Settings().enabled ? "on" : "off", notice::kRuntimeId);
	}

	void Stop() {
		std::lock_guard lock(lifecycle_);
		{
			std::lock_guard wake(mutex_);
			stop_ = true;
		}
		signal_.notify_all();
		if (thread_.joinable()) {
			thread_.join();
		}
	}

private:
	using PackagePtr = std::shared_ptr<const Common::Trophies::Package>;

	void Run() {
		for (;;) {
			{
				std::unique_lock lock(mutex_);
				signal_.wait_for(lock, kPollInterval, [this] { return stop_; });
				if (stop_) {
					return;
				}
			}
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
			try {
				DrainUnlocks();
			} catch (const std::exception& error) {
				std::fprintf(stderr, "[trophy] notification skipped: %s\n", error.what());
			}
#else
			DrainUnlocks();
#endif
		}
	}

	void DrainUnlocks() {
		std::map<uint32_t, PackagePtr> packages;
		KytyGpuTrophyUnlock            unlock {};
		while (host_.fetch_unlock(host_.user, &seen_, &unlock) > 0) {
			if (!Settings().enabled) {
				continue;
			}
			notice::Notice item;
			item.service_label = unlock.service_label;
			item.id            = unlock.trophy_id;
			auto cached = packages.find(unlock.service_label);
			if (cached == packages.end()) {
				cached = packages.emplace(unlock.service_label, LoadPackage(unlock.service_label)).first;
			}
			if (const auto& package = cached->second) {
				if (const auto found = package->trophies.find(unlock.trophy_id); found != package->trophies.end()) {
					item.grade = notice::GradeOf(found->second.grade);
					item.name  = found->second.name;
					item.icon  = DecodeIcon(found->second.icon_png);
				}
			}
			Libs::Graphics::QueueTrophyNotice(std::move(item));
		}
	}

	// Read from the game's own package on this thread, and released once the unlocks at hand are queued.
	PackagePtr LoadPackage(uint32_t service_label) {
		PackagePtr loaded;
		char       path[1024] {};
		if (host_.package_path != nullptr && host_.package_path(host_.user, service_label, path, sizeof(path)) > 0) {
			const std::string utf8(path);
			auto package = std::make_shared<Common::Trophies::Package>(Common::Trophies::LoadPackage(
			    std::filesystem::path(std::u8string(utf8.begin(), utf8.end())),
			    static_cast<int>(Config::GetConsoleLanguage())));
			if (package->trophies.empty()) {
				std::fprintf(stderr, "[trophy] trophy%02u.ucp could not be read; cards show the trophy number\n", service_label);
			} else {
				loaded = std::move(package);
			}
		} else {
			std::fprintf(stderr, "[trophy] no trophy%02u.ucp; cards show the trophy number\n", service_label);
		}
		return loaded;
	}

	std::mutex                         lifecycle_;
	std::mutex                         mutex_;
	std::condition_variable            signal_;
	bool                               stop_     = false;
	std::thread                        thread_;
	HostTrophies                       host_;
	uint32_t                           seen_ = 0;
};

Relay& TheRelay() {
	static Relay relay;
	return relay;
}

} // namespace

const notice::Settings& Settings() {
	static const notice::Settings settings = notice::SettingsFrom(Environment);
	return settings;
}

void StartRelay(const HostTrophies& host) {
	TheRelay().Start(host);
}

void StopRelay() {
	TheRelay().Stop();
}

std::shared_ptr<const notice::Icon> DecodeIcon(std::span<const std::byte> png) {
	if (png.empty() || png.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
		return nullptr;
	}
	const auto* data   = reinterpret_cast<const stbi_uc*>(png.data());
	const int   size   = static_cast<int>(png.size());
	int         width  = 0;
	int         height = 0;
	if (!stbi_info_from_memory(data, size, &width, &height, nullptr) || width <= 0 || height <= 0 ||
	    width > kMaxIconSide || height > kMaxIconSide) {
		return nullptr;
	}
	auto* pixels = stbi_load_from_memory(data, size, &width, &height, nullptr, 4);
	if (pixels == nullptr) {
		return nullptr;
	}
	auto icon    = std::make_shared<notice::Icon>();
	icon->width  = width;
	icon->height = height;
	icon->rgba.assign(pixels, pixels + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
	stbi_image_free(pixels);
	return icon;
}

} // namespace astro::trophies
