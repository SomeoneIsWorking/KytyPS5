#include "graphics/host_gpu/renderer/drawPrep/resolveDigest.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics::DrawPrep::ResolveDigest {

class Digest {
public:
	Digest() {
		const char* value = std::getenv("KYTY_DRAW_RESOLVE_DIGEST");
		Gate::s_on        = value != nullptr && std::strcmp(value, "1") == 0;
	}

	void Begin() {
		m_open = true;
		m_draw = 0;
		m_draw_parts.fill(0);
		m_buffers.clear();
		m_bindings.clear();
	}

	// Summed over draws: queues interleave by timing, so only each queue's own order is fixed.
	void End() {
		m_open = false;
		// The set of lookups: a fallback that resolves the bindings again repeats them.
		std::sort(m_buffers.begin(), m_buffers.end());
		m_buffers.erase(std::unique(m_buffers.begin(), m_buffers.end()), m_buffers.end());
		const auto bytes = m_buffers.size() * sizeof(BufferRecord);
		m_draw = XXH3_64bits_withSeed(m_buffers.data(), bytes, m_draw);
		m_draw_parts[static_cast<size_t>(Kind::Buffer)] = XXH3_64bits(m_buffers.data(), bytes);
		// Read bindings as a set too: a late fallback binds them again.
		std::sort(m_bindings.begin(), m_bindings.end());
		m_bindings.erase(std::unique(m_bindings.begin(), m_bindings.end()), m_bindings.end());
		const auto binding_bytes = m_bindings.size() * sizeof(BindingRecord);
		m_draw = XXH3_64bits_withSeed(m_bindings.data(), binding_bytes, m_draw);
		m_draw_parts[static_cast<size_t>(Kind::ReadBinding)] =
		    XXH3_64bits(m_bindings.data(), binding_bytes);
		m_total += m_draw;
		for (size_t i = 0; i < m_parts.size(); i++) {
			m_parts[i] += m_draw_parts[i];
		}
		m_draws++;
	}

	void FoldBuffer(const BufferRecord& record) {
		if (m_open) {
			m_buffers.push_back(record);
		}
	}

	void FoldBinding(const BindingRecord& record) {
		if (m_open) {
			m_bindings.push_back(record);
		}
	}

	void Fold(Kind kind, const void* data, uint64_t size) {
		if (m_open) {
			m_draw     = XXH3_64bits_withSeed(data, static_cast<size_t>(size), m_draw);
			auto& part = m_draw_parts[static_cast<size_t>(kind)];
			part       = XXH3_64bits_withSeed(data, static_cast<size_t>(size), part);
		}
	}

	void Report() const {
		std::printf("DrawResolve digest: %016" PRIx64 " over %" PRIu64
		            " draws (buffers %016" PRIx64 " images %016" PRIx64 " shaderdata %016" PRIx64
		            " srt %016" PRIx64 " reads %016" PRIx64 ")\n",
		            m_total, m_draws, m_parts[0], m_parts[1], m_parts[2], m_parts[3], m_parts[4]);
	}

private:
	bool     m_open  = false;
	uint64_t m_draw  = 0;
	uint64_t m_total = 0;
	uint64_t m_draws = 0;
	std::array<uint64_t, static_cast<size_t>(Kind::Count)> m_parts {};
	std::array<uint64_t, static_cast<size_t>(Kind::Count)> m_draw_parts {};
	std::vector<BufferRecord>                              m_buffers;
	std::vector<BindingRecord>                             m_bindings;
};

namespace {
Digest g_digest;
} // namespace

namespace Detail {

void Begin() {
	g_digest.Begin();
}
void End() {
	g_digest.End();
}
void Fold(Kind kind, const void* data, uint64_t size) {
	g_digest.Fold(kind, data, size);
}
void FoldBuffer(const BufferRecord& record) {
	g_digest.FoldBuffer(record);
}
void FoldBinding(const BindingRecord& record) {
	g_digest.FoldBinding(record);
}
void Report() {
	g_digest.Report();
}

} // namespace Detail

} // namespace Libs::Graphics::DrawPrep::ResolveDigest
