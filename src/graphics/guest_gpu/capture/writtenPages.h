#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_WRITTENPAGES_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_WRITTENPAGES_H_

// Which guest pages were written since the last look, for the capture (Linux 6.7+).
//
// userfaultfd write-protection in asynchronous mode: a write to a protected page only clears its
// protection bit in the kernel, with no fault delivered and no handler thread, whoever writes (game
// threads, the kernel in read(), the emulator through the guest view). PAGEMAP_SCAN returns the
// written pages and protects them again atomically per page. Writes through the backing alias are
// not seen (another mapping), and the renderer's own mprotect tracking keeps working on top.
// The descriptor is user-mode only when vm.unprivileged_userfaultfd is 0; the asynchronous mode
// still resolves kernel-mode writes.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Libs::Graphics::CpCapture {

class WrittenPages {
public:
	WrittenPages() = default;
	~WrittenPages();
	WrittenPages(const WrittenPages&)            = delete;
	WrittenPages& operator=(const WrittenPages&) = delete;

	[[nodiscard]] bool Open(std::string* error);
	// Registers and protects [vaddr, vaddr + size), whole views.
	[[nodiscard]] bool Watch(uint64_t vaddr, uint64_t size, std::string* error);
	void               Unwatch(uint64_t vaddr, uint64_t size);
	// Appends the runs (address, size) written since the last scan or Watch and protects them
	// again. False when part of the range is no longer registered (the view was mapped again).
	[[nodiscard]] bool Scan(uint64_t vaddr, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>* runs);

private:
	int m_uffd    = -1;
	int m_pagemap = -1;
};

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_WRITTENPAGES_H_
