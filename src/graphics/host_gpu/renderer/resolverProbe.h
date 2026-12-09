#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RESOLVERPROBE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RESOLVERPROBE_H_

#include <cstdint>
#include <source_location>

// The parallel resolver's verify mode (docs/PARALLEL-RESOLVER.md 8) watches the committer's serial
// resolution of a speculated unit: the committer-only paths a draw takes (section 5.1, S) and the
// image states the committer changed after the runner read them (section 7.1, conforms). Off
// unless the command processor enables it; the committer thread only.
namespace Libs::Graphics {

class ResolverProbe {
public:
	static void               Enable() noexcept { g_on = true; }
	[[nodiscard]] static bool On() noexcept { return g_on; }

	// ---- Committer-only paths: CommandScheduler::Current and CommitterTarget while a requested
	// draw resolves. The command processor requests the probe for a draw op; the draw's root
	// (DrawPrep::Engine::Commit), which takes the recording a runner would get from its unit, arms
	// it around the resolution.
	static void RequestDraw(bool requested) noexcept {
		t_requested = requested;
		t_hits      = 0;
	}
	class DrawScope {
	public:
		DrawScope() noexcept { t_armed = t_requested; }
		~DrawScope() { t_armed = false; }
		DrawScope(const DrawScope&)            = delete;
		DrawScope& operator=(const DrawScope&) = delete;
	};
	[[nodiscard]] static bool Armed() noexcept { return t_armed; }
	static void               NoteCommitterPath(const std::source_location& site) noexcept {
		if (t_hits++ == 0) {
			t_site = site;
		}
	}
	[[nodiscard]] static uint32_t                    Hits() noexcept { return t_hits; }
	[[nodiscard]] static const std::source_location& FirstSite() noexcept { return t_site; }

	// ---- Image states against the runner's start states.
	// Per image: the unit of its last first touch, and the op that last wrote its state.
	struct ImageMark {
		uint64_t unit     = 0;
		uint64_t write_op = 0;
	};
	// The committer enters speculated unit `unit` (nonzero; 0: none) whose runner read live state
	// once the committer had executed every op before `read_op`.
	static void BeginUnit(uint64_t unit, uint64_t read_op) noexcept {
		g_unit    = unit;
		g_read_op = read_op;
	}
	static void SetOp(uint64_t op) noexcept { g_op = op; }
	// Before the committer reads an image's state for a transition, and when it writes it.
	static void NoteImageTouch(ImageMark& mark) noexcept {
		if (g_unit != 0 && mark.unit != g_unit) {
			mark.unit = g_unit;
			if (mark.write_op >= g_read_op) {
				g_conforms++;
			}
		}
	}
	static void NoteImageWrite(ImageMark& mark) noexcept {
		NoteImageTouch(mark);
		mark.write_op = g_op;
	}
	[[nodiscard]] static uint64_t TakeConforms() noexcept {
		const auto conforms = g_conforms;
		g_conforms          = 0;
		return conforms;
	}

private:
	inline static bool                              g_on        = false;
	inline static thread_local bool                 t_requested = false;
	inline static thread_local bool                 t_armed     = false;
	inline static thread_local uint32_t             t_hits      = 0;
	inline static thread_local std::source_location t_site      = {};
	inline static uint64_t                          g_unit      = 0;
	inline static uint64_t                          g_read_op   = 0;
	inline static uint64_t                          g_op        = 0;
	inline static uint64_t                          g_conforms  = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RESOLVERPROBE_H_
