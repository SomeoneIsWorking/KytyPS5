#include "kernel/guestMemoryMap.h"

#include "kernel/memory.h"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <utility>

namespace Libs::LibKernel::Memory {

GuestMemoryMap::GuestMemoryMap(std::string path): m_path(std::move(path)), m_thread([this] { Run(); }) {}

GuestMemoryMap::~GuestMemoryMap() {
	{
		std::lock_guard lock(m_mutex);
		m_stop = true;
	}
	m_wake.notify_all();
	m_thread.join();
}

void GuestMemoryMap::Run() {
	uint64_t        written = 0;
	std::unique_lock lock(m_mutex);
	while (!m_wake.wait_for(lock, std::chrono::seconds(1), [this] { return m_stop; })) {
		const auto generation = VirtualRangesGeneration();
		if (generation == 0 || generation == written) {
			continue;
		}
		lock.unlock();
		Write();
		lock.lock();
		written = generation;
	}
}

void GuestMemoryMap::Write() const {
	const auto  table     = VirtualRangeTable();
	const auto  temporary = m_path + ".tmp";
	std::FILE*  file      = std::fopen(temporary.c_str(), "w");
	if (file == nullptr) {
		std::printf("KYTY_GUEST_MEMORY_MAP: cannot write %s\n", temporary.c_str());
		return;
	}
	std::fputs("start\tsize\toffset\ttype\tmemory_type\tprotection\tname\n", file);
	for (const auto& entry: table) {
		std::fprintf(file, "%" PRIx64 "\t%" PRIx64 "\t%" PRIx64 "\t%s\t%d\t%d\t%s\n", entry.start, entry.size,
		             entry.offset, entry.type, entry.memory_type, entry.protection, entry.name);
	}
	const bool written = std::fclose(file) == 0;
	if (!written || std::rename(temporary.c_str(), m_path.c_str()) != 0) {
		std::printf("KYTY_GUEST_MEMORY_MAP: cannot replace %s\n", m_path.c_str());
	}
}

} // namespace Libs::LibKernel::Memory
