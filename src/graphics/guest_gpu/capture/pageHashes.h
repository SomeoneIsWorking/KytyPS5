#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_PAGEHASHES_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_PAGEHASHES_H_

// The capture's record of guest page contents (cpCapture.h): which written bytes changed since
// the capture last recorded their page, and which the game rewrote with what they held.

#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics::CpCapture {

inline constexpr uint64_t HashPage = 0x1000;

class PageHashes {
public:
	PageHashes();

	// The page at `page` (HashPage aligned) holds `bytes` (HashPage of them).
	void Record(uint64_t page, const uint8_t* bytes);

	// Reads the HashPage bytes of the page at `page` into `out`.
	using ReadPage = std::function<void(uint64_t page, uint8_t* out)>;

	// Written byte ranges (address, size) in, in address order: the bytes of pages whose content
	// changed since recorded (absent pages were zero) as merged runs in `data`, and for each piece
	// of a page that still holds what was recorded, its first address in `touches`. Every page
	// read is recorded as it is now.
	void Split(std::span<const std::pair<uint64_t, uint64_t>> pieces, const ReadPage& read,
	           std::vector<std::pair<uint64_t, uint64_t>>* data, std::vector<uint64_t>* touches);

private:
	std::unordered_map<uint64_t, uint64_t> m_hashes;
	uint64_t                               m_zero_hash = 0;
	std::vector<uint8_t>                   m_page;
};

} // namespace Libs::Graphics::CpCapture

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_CAPTURE_PAGEHASHES_H_
