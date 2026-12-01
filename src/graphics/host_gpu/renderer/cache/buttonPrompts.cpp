#include "graphics/host_gpu/renderer/cache/buttonPrompts.h"

#include "kernel/memory.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::ButtonPrompts {

namespace {

// File: "AHBP", version 1, count, texture size (little-endian uint32), then per texture the original
// bytes and the keyboard bytes (size each).
constexpr uint32_t MAGIC   = 0x50424841; // "AHBP"
constexpr uint32_t VERSION = 1;

struct Table {
	uint32_t                                       size = 0;
	std::vector<std::vector<uint8_t>>              versions[2]; // [0] the game's, [1] keyboard
	std::unordered_map<uint64_t, std::pair<uint32_t, int>> by_hash; // FNV-1a -> (texture, version)
	bool                                           forced_keyboard = false;
};

uint64_t Fnv1a(const uint8_t* data, size_t size) {
	uint64_t hash = 0xcbf29ce484222325ull;
	for (size_t i = 0; i < size; ++i) {
		hash = (hash ^ data[i]) * 0x100000001b3ull;
	}
	return hash;
}

const Table* LoadTable() {
	static const Table* table = []() -> const Table* {
		const char* path = std::getenv("ASTROHYBRID_PROMPTS");
		if (path == nullptr || path[0] == '\0') {
			return nullptr;
		}
		std::ifstream file(path, std::ios::binary);
		uint32_t      header[4] {};
		if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != MAGIC ||
		    header[1] != VERSION || header[2] == 0 || header[2] > 256 || header[3] == 0 || header[3] > (1u << 22)) {
			std::printf("Button prompts: %s is not a prompt table, keeping the game's buttons\n", path);
			return nullptr;
		}
		auto* loaded = new Table;
		loaded->size = header[3];
		for (uint32_t i = 0; i < header[2]; ++i) {
			for (auto& versions: loaded->versions) {
				auto& bytes = versions.emplace_back(loaded->size);
				if (!file.read(reinterpret_cast<char*>(bytes.data()), loaded->size)) {
					std::printf("Button prompts: %s is cut short, keeping the game's buttons\n", path);
					delete loaded;
					return nullptr;
				}
			}
			for (int v = 0; v < 2; ++v) {
				loaded->by_hash[Fnv1a(loaded->versions[v][i].data(), loaded->size)] = {i, v};
			}
		}
		const char* mode        = std::getenv("ASTROHYBRID_PROMPTS_MODE");
		loaded->forced_keyboard = mode != nullptr && std::strcmp(mode, "keyboard") == 0;
		std::printf("Button prompts: %u textures from %s (%s)\n", header[2], path,
		            loaded->forced_keyboard ? "keyboard keys" : "follow the device used last");
		return loaded;
	}();
	return table;
}

std::mutex                    g_mutex;
std::map<uint64_t, uint32_t>  g_known; // guest address -> texture
std::atomic<int>              g_shown {-1}; // the version guest memory should hold, -1 before any input

int Wanted(const Table& table) {
	if (table.forced_keyboard) {
		return 1;
	}
	const int shown = g_shown.load(std::memory_order_acquire);
	return shown < 0 ? 0 : shown;
}

// Which version of which texture the guest bytes at address are, if any.
bool Identify(const Table& table, uint64_t address, std::vector<uint8_t>& bytes, uint32_t& texture, int& version) {
	bytes.resize(table.size);
	if (!LibKernel::Memory::TryReadBacking(address, bytes.data(), table.size)) {
		return false;
	}
	const auto found = table.by_hash.find(Fnv1a(bytes.data(), table.size));
	if (found == table.by_hash.end() ||
	    std::memcmp(table.versions[found->second.second][found->second.first].data(), bytes.data(), table.size) != 0) {
		return false;
	}
	texture = found->second.first;
	version = found->second.second;
	return true;
}

} // namespace

void OnTextureUpload(uint64_t address, uint64_t size) {
	const auto* table = LoadTable();
	if (table == nullptr || size != table->size) {
		return;
	}
	thread_local std::vector<uint8_t> bytes;
	uint32_t                          texture = 0;
	int                               version = 0;
	if (!Identify(*table, address, bytes, texture, version)) {
		return;
	}
	bool first = false;
	{
		std::scoped_lock lock(g_mutex);
		first            = g_known.find(address) == g_known.end();
		g_known[address] = texture;
	}
	const int wanted = Wanted(*table);
	if (first) {
		std::printf("Button prompts: texture %u at 0x%llx, shown as %s\n", texture,
		            static_cast<unsigned long long>(address), wanted != 0 ? "keys" : "the game's buttons");
		std::fflush(stdout);
	}
	if (version != wanted) {
		// Before the upload reads the bytes, so no invalidation is needed.
		(void)LibKernel::Memory::TryWriteBacking(address, table->versions[wanted][texture].data(), table->size);
	}
}

void NoteDevice(bool keyboard) {
	const auto* table = LoadTable();
	const int   now   = keyboard ? 1 : 0;
	if (table == nullptr || table->forced_keyboard || g_shown.exchange(now, std::memory_order_acq_rel) == now) {
		return;
	}
	std::map<uint64_t, uint32_t> known;
	{
		std::scoped_lock lock(g_mutex);
		known = g_known;
	}
	std::vector<uint8_t> bytes;
	uint32_t             swapped = 0;
	for (const auto& [address, texture]: known) {
		uint32_t found   = 0;
		int      version = 0;
		// The game may have reused the memory: only bytes still holding the other version are replaced.
		if (!Identify(*table, address, bytes, found, version) || found != texture || version == now) {
			continue;
		}
		if (LibKernel::Memory::TryWriteBacking(address, table->versions[now][texture].data(), table->size)) {
			LibKernel::Memory::InvalidateMemory(address, table->size);
			++swapped;
		}
	}
	std::printf("Button prompts: %s (%u textures swapped)\n", keyboard ? "keyboard keys" : "controller buttons",
	            swapped);
	std::fflush(stdout);
}

} // namespace Libs::Graphics::ButtonPrompts
