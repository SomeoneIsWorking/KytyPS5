#include "graphics/guest_gpu/capture/writtenPages.h"

#if defined(__linux__)
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#endif

namespace Libs::Graphics::CpCapture {

#if defined(__linux__) && defined(PAGEMAP_SCAN) && defined(UFFD_FEATURE_WP_ASYNC)

WrittenPages::~WrittenPages() {
	if (m_uffd >= 0) {
		close(m_uffd);
	}
	if (m_pagemap >= 0) {
		close(m_pagemap);
	}
}

bool WrittenPages::Open(std::string* error) {
	// User-mode only first: it needs no privilege whatever vm.unprivileged_userfaultfd says.
	m_uffd = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
	if (m_uffd < 0) {
		*error = std::string("userfaultfd: ") + std::strerror(errno);
		return false;
	}
	uffdio_api api {};
	api.api      = UFFD_API;
	api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_HUGETLBFS_SHMEM | UFFD_FEATURE_WP_UNPOPULATED;
	if (ioctl(m_uffd, UFFDIO_API, &api) != 0) {
		*error = std::string("UFFDIO_API (asynchronous write-protection, Linux 6.7+): ") + std::strerror(errno);
		return false;
	}
	m_pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	if (m_pagemap < 0) {
		*error = std::string("/proc/self/pagemap: ") + std::strerror(errno);
		return false;
	}
	return true;
}

bool WrittenPages::Watch(uint64_t vaddr, uint64_t size, std::string* error) {
	uffdio_register reg {};
	reg.range = {vaddr, size};
	reg.mode  = UFFDIO_REGISTER_MODE_WP;
	if (ioctl(m_uffd, UFFDIO_REGISTER, &reg) != 0) {
		*error = std::string("UFFDIO_REGISTER: ") + std::strerror(errno);
		return false;
	}
	uffdio_writeprotect protect {};
	protect.range = {vaddr, size};
	protect.mode  = UFFDIO_WRITEPROTECT_MODE_WP;
	while (ioctl(m_uffd, UFFDIO_WRITEPROTECT, &protect) != 0) {
		if (errno != EAGAIN) {
			*error = std::string("UFFDIO_WRITEPROTECT: ") + std::strerror(errno);
			return false;
		}
	}
	return true;
}

void WrittenPages::Unwatch(uint64_t vaddr, uint64_t size) {
	uffdio_range range {vaddr, size};
	(void)ioctl(m_uffd, UFFDIO_UNREGISTER, &range);
}

bool WrittenPages::Scan(uint64_t vaddr, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>* runs) {
	std::array<page_region, 512> regions {};
	auto                          start = vaddr;
	const auto                    end   = vaddr + size;
	while (start < end) {
		pm_scan_arg arg {};
		arg.size          = sizeof(arg);
		arg.flags         = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
		arg.start         = start;
		arg.end           = end;
		arg.vec           = reinterpret_cast<uint64_t>(regions.data());
		arg.vec_len       = regions.size();
		arg.category_mask = PAGE_IS_WRITTEN;
		arg.return_mask   = PAGE_IS_WRITTEN;
		const auto count  = ioctl(m_pagemap, PAGEMAP_SCAN, &arg);
		if (count < 0) {
			return false;
		}
		for (long i = 0; i < count; i++) {
			const auto& region = regions[static_cast<size_t>(i)];
			if (!runs->empty() && runs->back().first + runs->back().second == region.start) {
				runs->back().second += region.end - region.start;
			} else {
				runs->emplace_back(region.start, region.end - region.start);
			}
		}
		if (arg.walk_end <= start) {
			return false;
		}
		start = arg.walk_end;
	}
	return true;
}

#else

WrittenPages::~WrittenPages() = default;

bool WrittenPages::Open(std::string* error) {
	*error = "needs Linux 6.7+ headers (PAGEMAP_SCAN, UFFD_FEATURE_WP_ASYNC)";
	return false;
}

bool WrittenPages::Watch(uint64_t /*vaddr*/, uint64_t /*size*/, std::string* error) {
	*error = "unsupported";
	return false;
}

void WrittenPages::Unwatch(uint64_t /*vaddr*/, uint64_t /*size*/) {}

bool WrittenPages::Scan(uint64_t /*vaddr*/, uint64_t /*size*/, std::vector<std::pair<uint64_t, uint64_t>>* /*runs*/) {
	return false;
}

#endif

} // namespace Libs::Graphics::CpCapture
