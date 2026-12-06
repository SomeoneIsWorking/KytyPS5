#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVEDIGEST_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVEDIGEST_H_

#include <compare>
#include <cstdint>
#include <span>

// KYTY_DRAW_RESOLVE_DIGEST=1 (diagnostic, default off; docs/DRAW-RESOLVE.md): a digest of what
// the resolver decided for each draw committed from a DrawPrep slot, hashed per draw and summed
// over draws (queues interleave by timing, as for the op digest):
//  - the set of buffer lookups (BufferCache::ObtainBuffer; a late fallback repeats them): each
//    guest range and the guest address the returned buffer and offset resolve to; a copy into a
//    utility ring resolves to the range itself (copy or bind, and the ring offset, depend on GPU
//    progress);
//  - every bound texture: the image's guest range and format and the view;
//  - the set of plain read bindings bound from a cached buffer (BindingRecord): the guest address
//    the descriptor's offset and the packed offset adjustment stand for, the adjustment as packed
//    into the shader data and the descriptor's range (a binding to a utility ring counts as the
//    range itself, as above);
//  - each stage's shader-data user dwords (not the packed offset adjustments) and flattened SRT.
// Equal for equal resolutions whatever the host handles, buffer extents and ring positions, so it
// compares runs and the serial path against worker resolutions. GPU thread only. Report() prints
// "DrawResolve digest: <hex> over <draws> draws" at idle in the CP replay, with one digest per kind
// of record (each over its records only) to tell which part differs.
namespace Libs::Graphics::DrawPrep::ResolveDigest {

class Gate {
public:
	[[nodiscard]] static bool On() noexcept { return s_on; }

private:
	friend class Digest;
	inline static bool s_on = false;
};

enum class Kind : uint8_t {
	Buffer,
	Image,
	ShaderData,
	FlattenedSrt,
	ReadBinding,
	Count,
};

struct BufferRecord {
	uint64_t address  = 0;
	uint64_t size     = 0;
	uint64_t resolved = 0;
	auto     operator<=>(const BufferRecord&) const = default;
};

struct BindingRecord {
	uint64_t address    = 0;
	uint64_t size       = 0;
	uint64_t resolved   = 0;
	uint64_t adjustment = 0;
	uint64_t range      = 0;
	auto     operator<=>(const BindingRecord&) const = default;
};

namespace Detail {
void Begin();
void End();
void Fold(Kind kind, const void* data, uint64_t size);
void FoldBuffer(const BufferRecord& record);
void FoldBinding(const BindingRecord& record);
void Report();
} // namespace Detail

class DrawScope {
public:
	DrawScope() {
		if (Gate::On()) [[unlikely]] {
			m_active = true;
			Detail::Begin();
		}
	}
	~DrawScope() {
		if (m_active) [[unlikely]] {
			Detail::End();
		}
	}
	DrawScope(const DrawScope&)            = delete;
	DrawScope& operator=(const DrawScope&) = delete;

private:
	bool m_active = false;
};

// `resolved`: the guest address the returned buffer and offset stand for.
inline void FoldBuffer(uint64_t address, uint64_t size, uint64_t resolved) {
	if (Gate::On()) [[unlikely]] {
		Detail::FoldBuffer({address, size, resolved});
	}
}

inline void FoldBinding(const BindingRecord& record) {
	if (Gate::On()) [[unlikely]] {
		Detail::FoldBinding(record);
	}
}

// Fields of a bound texture, packed by the caller without padding.
inline void FoldImage(std::span<const uint64_t> fields) {
	if (Gate::On()) [[unlikely]] {
		Detail::Fold(Kind::Image, fields.data(), fields.size_bytes());
	}
}

inline void FoldBytes(Kind kind, const void* data, uint64_t size) {
	if (Gate::On()) [[unlikely]] {
		const uint64_t header[2] = {static_cast<uint64_t>(kind), size};
		Detail::Fold(kind, header, sizeof(header));
		Detail::Fold(kind, data, size);
	}
}

inline void Report() {
	if (Gate::On()) [[unlikely]] {
		Detail::Report();
	}
}

} // namespace Libs::Graphics::DrawPrep::ResolveDigest

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVEDIGEST_H_
