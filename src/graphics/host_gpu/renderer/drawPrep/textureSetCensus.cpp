#include "graphics/host_gpu/renderer/drawPrep/textureSetCensus.h"

#include <cstdio>

#include <fmt/format.h>

namespace Libs::Graphics {

namespace Detail {
Live::Switch g_texture_set_census("KYTY_TEXTURE_SET_CENSUS", Live::ParseDefaultOff);
} // namespace Detail

namespace {
TextureSetCensus g_census;

constexpr std::array<const char*, 4> KindNames {"instance", "pipeline", "structure", "same"};
constexpr std::array<const char*, 4> SeenNames {"never seen", "earlier instance", "this instance", "no textures"};
} // namespace

TextureSetCensus& TextureSetCensus::Get() {
	return g_census;
}

void TextureSetCensus::NoteDraw(Kind kind, const Lookup& lookup) {
	auto& cell = m_cells[static_cast<size_t>(kind)][static_cast<size_t>(lookup.seen)];
	cell.draws++;
	cell.images += lookup.images;
	if (lookup.seen == Seen::Never || lookup.seen == Seen::NoTextures) {
		return;
	}
	if (!lookup.reusable) {
		cell.not_reusable++;
		return;
	}
	const auto changed = lookup.changed;
	cell.changed[changed <= 2 ? changed : (changed <= 4 ? 3 : 4)]++;
	if (changed != 0 && lookup.changes[ImageChanges - 1] == changed) {
		cell.lookup_only++;
	}
	for (uint32_t i = 0; i < ImageChanges; i++) {
		m_changes[static_cast<size_t>(kind)][i] += lookup.changes[i];
	}
}

void TextureSetCensus::NoteInstanceBegin(Next next) {
	if (m_end_cause.empty()) {
		return;
	}
	m_ends[m_end_cause][static_cast<size_t>(next)]++;
	m_end_cause.clear();
}

uint64_t TextureSetCensus::Instances(Next next) const {
	uint64_t count = 0;
	for (const auto& [cause, counts]: m_ends) {
		count += counts[static_cast<size_t>(next)];
	}
	return count;
}

void TextureSetCensus::OnFrameBoundary() {
	if (++m_frames >= FramesPerReport) {
		Report();
	}
}

void TextureSetCensus::Print() const {
	std::string text = fmt::format("TextureSetCensus: {} frame(s), {} continued, {} fell back late\n", m_frames,
	                               m_continued, m_fell_back);
	for (size_t kind = 0; kind < m_cells.size(); kind++) {
		for (size_t seen = 0; seen < m_cells[kind].size(); seen++) {
			const auto& cell = m_cells[kind][seen];
			if (cell.draws == 0) {
				continue;
			}
			text += fmt::format("TextureSetCensus {}, {}: {} draws, {} images", KindNames[kind], SeenNames[seen],
			                    cell.draws, cell.images);
			if (static_cast<Seen>(seen) != Seen::Never && static_cast<Seen>(seen) != Seen::NoTextures) {
				const auto& changed = cell.changed;
				text += fmt::format("; not reusable {}; images changed: none {}, 1 {}, 2 {}, 3-4 {}, more {}; image lookup alone {}",
				                    cell.not_reusable, changed[0], changed[1], changed[2], changed[3], changed[4],
				                    cell.lookup_only);
			}
			text += '\n';
		}
		std::string changes;
		for (size_t i = 1; i < ImageChanges; i++) {
			if (m_changes[kind][i] != 0) {
				changes += fmt::format(" {}={}", ImageChangeNames[i], m_changes[kind][i]);
			}
		}
		if (!changes.empty()) {
			text += fmt::format("TextureSetCensus {}, images by change:{}\n", KindNames[kind], changes);
		}
	}
	for (const auto& [cause, next]: m_ends) {
		text += fmt::format("TextureSetCensus instance ended by {}: next with the same attachments {}, same views "
		                    "only {}, other targets {}\n",
		                    cause, next[0], next[1], next[2]);
	}
	std::fputs(text.c_str(), stdout);
	std::fflush(stdout);
}

void TextureSetCensus::Report() {
	Print();
	const auto cause = m_end_cause;
	*this            = {};
	m_end_cause      = cause;
}

} // namespace Libs::Graphics
