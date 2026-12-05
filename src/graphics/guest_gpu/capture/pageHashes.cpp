#include "graphics/guest_gpu/capture/pageHashes.h"

#include <xxhash.h>

#include <algorithm>

namespace Libs::Graphics::CpCapture {

PageHashes::PageHashes(): m_page(HashPage, 0) {
	m_zero_hash = XXH3_64bits(m_page.data(), HashPage);
}

void PageHashes::Record(uint64_t page, const uint8_t* bytes) {
	m_hashes[page] = XXH3_64bits(bytes, HashPage);
}

void PageHashes::Split(std::span<const std::pair<uint64_t, uint64_t>> pieces, const ReadPage& read,
                       std::vector<std::pair<uint64_t, uint64_t>>* data, std::vector<uint64_t>* touches) {
	data->clear();
	touches->clear();
	for (const auto& [address, size]: pieces) {
		const auto end = address + size;
		for (auto at = address; at < end;) {
			const auto page      = at & ~(HashPage - 1);
			const auto piece_end = std::min(end, page + HashPage);
			read(page, m_page.data());
			const auto hash  = XXH3_64bits(m_page.data(), HashPage);
			auto [entry, added] = m_hashes.try_emplace(page, m_zero_hash);
			if (entry->second == hash) {
				touches->push_back(at);
			} else if (!data->empty() && data->back().first + data->back().second == at) {
				data->back().second += piece_end - at;
			} else {
				data->emplace_back(at, piece_end - at);
			}
			entry->second = hash;
			at            = piece_end;
		}
	}
}

} // namespace Libs::Graphics::CpCapture
