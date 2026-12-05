#ifndef EMULATOR_SRC_KERNEL_GUESTMEMORYMAP_H_
#define EMULATOR_SRC_KERNEL_GUESTMEMORYMAP_H_

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace Libs::LibKernel::Memory {

// The guest virtual range table as a file for tools: KYTY_GUEST_MEMORY_MAP=<path> rewrites <path>
// (tab-separated: start, size, offset, type, memory type, protection, name; addresses in hex) within
// a second of each change of the table, replacing it whole so a reader never sees half a table.
class GuestMemoryMap final {
public:
	explicit GuestMemoryMap(std::string path);
	~GuestMemoryMap();
	GuestMemoryMap(const GuestMemoryMap&)            = delete;
	GuestMemoryMap& operator=(const GuestMemoryMap&) = delete;

private:
	void Run();
	void Write() const;

	std::string             m_path;
	std::mutex              m_mutex;
	std::condition_variable m_wake;
	bool                    m_stop = false;
	std::thread             m_thread;
};

} // namespace Libs::LibKernel::Memory

#endif // EMULATOR_SRC_KERNEL_GUESTMEMORYMAP_H_
