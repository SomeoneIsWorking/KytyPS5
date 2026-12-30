#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_TEXTURESETCENSUS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_TEXTURESETCENSUS_H_

#include "common/liveSwitch.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

// KYTY_TEXTURE_SET_CENSUS (live, default 0; diagnostic only, nothing is reused): how often a draw that
// does not continue the run binds texture sets an earlier draw resolved, and what became of their images
// since. A set is one stage's T# and S# words with its program's use of them. Before the draw resolves
// anything, each image is compared with its state after the last draw that recorded the set: the state
// DrawRun's image check reads (what NoteImageStateChange guards) and the image lookup's page version.
// Also why rendering instances end, and whether the next one has the same attachments; the causes are
// KYTY_GPU_OP_SITE names, so they need KYTY_GPU_OP_COUNTERS=1 or KYTY_GPU_OP_PROFILE.
// One block of console lines every 10 guest frames, and one at the end of a replay.
namespace Libs::Graphics {

namespace Detail {
extern Live::Switch g_texture_set_census;
} // namespace Detail

// GPU thread only.
class TextureSetCensus {
public:
	// The draw against the recorded one before it, in this order (CommitStats' reasons).
	enum class Kind : uint8_t { Instance, Pipeline, Structure, Same, Count };
	// Where the draw's sets were last recorded; the stage with the oldest one decides.
	enum class Seen : uint8_t { Never, EarlierInstance, ThisInstance, NoTextures, Count };
	// Both have the attachments' views; Other: the layout, size, clear values or occlusion control differ.
	enum class Next : uint8_t { Same, Other, DifferentTargets, Count };

	static constexpr uint32_t ImageChanges = 16;
	static constexpr std::array<const char*, ImageChanges> ImageChangeNames {
	    "none", "slot freed", "native image", "registration", "rebind", "residency", "layout", "access",
	    "stage", "subresource state", "content serial", "unregistered", "CPU dirty", "buffer modified",
	    "texture refresh", "image lookup"};

	struct Lookup {
		Seen     seen     = Seen::ThisInstance;
		bool     reusable = true; // no storage image, attachment or alias of one
		uint32_t images   = 0;
		uint32_t changed  = 0;
		std::array<uint32_t, ImageChanges> changes {};
	};

	struct Cell {
		uint64_t draws        = 0;
		uint64_t not_reusable = 0;
		uint64_t images       = 0;
		// By the number of images that changed: none, 1, 2, 3 to 4, more.
		std::array<uint64_t, 5> changed {};
		// Of the changed ones: only image lookups, so another image came or went in the same 1 MB page.
		uint64_t lookup_only = 0;
	};

	[[nodiscard]] static bool Enabled() { return Detail::g_texture_set_census.On(); }
	[[nodiscard]] static TextureSetCensus& Get();

	void NoteDraw(Kind kind, const Lookup& lookup);
	// A draw that continued the run, or was looked up as a continuation and fell back late.
	void NoteContinued(bool fell_back) { (fell_back ? m_fell_back : m_continued)++; }
	void NoteInstanceEnd(std::string_view cause) { m_end_cause = cause; }
	void NoteInstanceBegin(Next next);
	void OnFrameBoundary();
	void Print() const;
	void Report(); // prints, then starts over

	[[nodiscard]] const Cell& At(Kind kind, Seen seen) const {
		return m_cells[static_cast<size_t>(kind)][static_cast<size_t>(seen)];
	}
	[[nodiscard]] uint64_t Instances(Next next) const;

private:
	static constexpr uint32_t FramesPerReport = 10;

	std::array<std::array<Cell, static_cast<size_t>(Seen::Count)>, static_cast<size_t>(Kind::Count)>
	                                                                          m_cells {};
	std::array<std::array<uint64_t, ImageChanges>, static_cast<size_t>(Kind::Count)> m_changes {};
	std::map<std::string, std::array<uint64_t, static_cast<size_t>(Next::Count)>, std::less<>> m_ends;
	std::string m_end_cause;
	uint64_t    m_continued = 0;
	uint64_t    m_fell_back = 0;
	uint32_t    m_frames    = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWPREP_TEXTURESETCENSUS_H_
