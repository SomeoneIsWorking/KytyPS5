#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVECENSUS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVECENSUS_H_

#include <cstdint>

// KYTY_DRAW_RESOLVE_CENSUS=1 (diagnostic, default off; docs/DRAW-RESOLVE.md, stage 0): for every
// draw the resolver commits from a DrawPrep slot, whether a worker could have resolved it at its
// preparation and had that resolution certified at commit:
//  - serial: the commit took a path a worker resolution leaves to the resolver (a buffer or image
//    created, a view created, a written binding, BDA, a rejoin pass, an indirect or mesh draw, no
//    accepted preparation);
//  - invalidated: a coherence-log entry logged between the preparation's generation and the start
//    of the commit meets a guest range the commit read (buffer lookups, bound textures), by
//    source; a buffer created or retired over such a range since then; a CPU write fault since
//    then (conservative: by generation, not range);
//  - adoptable: neither.
// GPU thread only. One line every 10 s ("DrawResolve 10s: ...") and Report() at idle (the replay).
namespace Libs::Graphics {
class MemoryTracker;
}

namespace Libs::Graphics::DrawPrep::ResolveCensus {

enum class Serial : uint8_t {
	NoPlan,
	CreateBuffer,
	NewImage,
	NewView,
	Written,
	Bda,
	Rejoin,
	Indirect,
	Mesh,
	Count,
};

enum class Action : uint8_t {
	FullMiss,     // BufferCache::ObtainBufferNow
	ImageRefresh, // TextureCache::InitializeImage
	Count,
};

// Whether the census is on (read once from the environment).
class Gate {
public:
	[[nodiscard]] static bool On() noexcept { return s_on; }

private:
	friend class Census;
	inline static bool s_on = false;
};

namespace Detail {
void Begin(uint64_t prep_generation, const MemoryTracker& tracker);
void End();
void BufferRead(uint64_t address, uint64_t size);
void ImageRead(uint64_t address, uint64_t size);
void SerialReason(Serial reason);
void Act(Action action);
void Structure(uint64_t address, uint64_t size);
void PrintSummary();
void Report();
} // namespace Detail

[[nodiscard]] inline bool Enabled() noexcept {
	return Gate::On();
}

// One committed draw. `prep_generation`: the preparation's coherence generation (0: none).
class DrawScope {
public:
	DrawScope(uint64_t prep_generation, const MemoryTracker& tracker) {
		if (Gate::On()) [[unlikely]] {
			m_active = true;
			Detail::Begin(prep_generation, tracker);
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

inline void NoteBufferRead(uint64_t address, uint64_t size) {
	if (Gate::On()) [[unlikely]] {
		Detail::BufferRead(address, size);
	}
}
inline void NoteImageRead(uint64_t address, uint64_t size) {
	if (Gate::On()) [[unlikely]] {
		Detail::ImageRead(address, size);
	}
}
inline void NoteSerial(Serial reason) {
	if (Gate::On()) [[unlikely]] {
		Detail::SerialReason(reason);
	}
}
inline void NoteAction(Action action) {
	if (Gate::On()) [[unlikely]] {
		Detail::Act(action);
	}
}
// A buffer created or retired (outside draws too).
inline void NoteStructure(uint64_t address, uint64_t size) {
	if (Gate::On()) [[unlikely]] {
		Detail::Structure(address, size);
	}
}
// Every 10 s, from the commit path.
inline void PrintSummary() {
	if (Gate::On()) [[unlikely]] {
		Detail::PrintSummary();
	}
}
// Totals since the start, at idle.
inline void Report() {
	if (Gate::On()) [[unlikely]] {
		Detail::Report();
	}
}

} // namespace Libs::Graphics::DrawPrep::ResolveCensus

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_RESOLVECENSUS_H_
