#include "graphics/host_gpu/renderer/drawPrep/passLead.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <xxhash.h>

namespace Libs::Graphics::PassLead {

const char* BackName(Back back) noexcept {
	static constexpr std::array<const char*, BackCount> names {
	    "none",       "indirect",     "no-plan",     "rejected", "writes",
	    "by-address", "chip-written", "large-dirty", "no-buffer"};
	const auto index = static_cast<size_t>(back);
	return index < names.size() ? names[index] : "?";
}

void HashRanges(std::span<const GuestRange> ranges, ReadGuest read, std::vector<uint64_t>& hashes) {
	std::array<uint8_t, SmallRange> bytes; // NOLINT(cppcoreguidelines-pro-type-member-init)
	hashes.clear();
	for (const auto& range: ranges) {
		uint64_t hash = 0;
		if (range.address != 0 && range.size != 0 && range.size <= SmallRange &&
		    read(range.address, bytes.data(), range.size)) {
			hash = std::max<uint64_t>(1, XXH3_64bits(bytes.data(), range.size));
		}
		hashes.push_back(hash);
	}
}

ConstantCheck CompareHashes(std::span<const uint64_t> before,
                            std::span<const uint64_t> after) noexcept {
	ConstantCheck result;
	for (size_t i = 0; i < std::min(before.size(), after.size()); i++) {
		if (before[i] != 0 && after[i] != 0) {
			result.checked++;
			result.changed += before[i] != after[i] ? 1u : 0u;
		}
	}
	return result;
}

void Ledger::Add(const DrawSample& sample) {
	auto pass = std::ranges::find(m_passes, sample.key, &Pass::key);
	if (pass == m_passes.end()) {
		if (m_passes.size() == MaxPasses) {
			return;
		}
		pass      = m_passes.emplace(m_passes.end());
		pass->key = sample.key;
	}
	pass->frame.push_back({sample.times, sample.back, sample.textured});
	pass->draws++;
	pass->commit_ns += sample.times.ended - sample.times.started;
	pass->back[static_cast<size_t>(sample.back)]++;
	pass->textured += sample.back == Back::None && sample.textured ? 1u : 0u;
	pass->clean += sample.clean;
	pass->copied += sample.copied;
	pass->checked += sample.constants.checked;
	pass->changed += sample.constants.changed;
	pass->changed_draws += sample.constants.changed != 0 ? 1u : 0u;
	pass->age_ns += sample.times.started - std::min(sample.times.started, sample.times.prepared);
}

int64_t Ledger::Saved(std::span<const Pending> draws, bool with_textures) noexcept {
	uint64_t helper = 0;
	uint64_t moved  = 0;
	for (const auto& draw: draws) {
		if (draw.back != Back::None || (draw.textured && !with_textures)) {
			continue;
		}
		const auto cost = draw.times.ended - draw.times.started;
		helper          = std::max(helper, draw.times.prepared) + cost;
		moved += cost;
	}
	const auto arrival = draws.front().times.started;
	const auto wait    = helper > arrival ? helper - arrival : 0;
	return static_cast<int64_t>(moved) - static_cast<int64_t>(wait);
}

void Ledger::EndFrame() {
	m_frames++;
	for (auto& pass: m_passes) {
		if (pass.frame.empty()) {
			continue;
		}
		const auto& first   = pass.frame.front().times;
		const auto  started = static_cast<int64_t>(first.started);
		pass.frames++;
		pass.prepared.Add(started - static_cast<int64_t>(first.prepared));
		pass.parsed.Add(started - static_cast<int64_t>(first.parsed));
		pass.admitted.Add(started - static_cast<int64_t>(first.admitted));
		pass.tail_ns +=
		    std::max<int64_t>(0, static_cast<int64_t>(pass.frame.back().times.prepared) - started);
		pass.saved_ns += Saved(pass.frame, true);
		pass.saved_plain_ns += Saved(pass.frame, false);
		pass.frame.clear();
	}
}

std::vector<std::string> Ledger::TakeLines() {
	std::vector<std::string> lines;
	const auto               own_ms =
	    static_cast<double>(m_own_ns) * 1e-6 / static_cast<double>(std::max<uint64_t>(1, m_frames));
	for (const auto& pass: m_passes) {
		if (pass.frames == 0) {
			continue;
		}
		const auto frames = static_cast<double>(pass.frames);
		const auto each   = [&](uint64_t value) { return static_cast<double>(value) / frames; };
		const auto ms     = [&](int64_t ns) { return static_cast<double>(ns) * 1e-6 / frames; };
		const auto least  = [](const Lead& lead) { return static_cast<double>(lead.least) * 1e-6; };
		const auto eligible = pass.back[static_cast<size_t>(Back::None)];
		const auto percent  = 100.0 / static_cast<double>(pass.draws);
		std::array<char, 768> text {};
		(void)std::snprintf(
		    text.data(), text.size(),
		    "CpLead: %ux%u frames=%" PRIu64 " draws=%.1f commit_ms=%.3f eligible_pct=%.1f "
		    "eligible_plain_pct=%.1f clean_ranges=%.1f copied_ranges=%.1f checked_ranges=%.1f "
		    "changed_ranges=%" PRIu64 " changed_draws=%" PRIu64 " checked_age_ms=%.3f "
		    "lead_prepared_ms=%.3f lead_prepared_least=%.3f lead_parsed_ms=%.3f "
		    "lead_parsed_least=%.3f lead_admitted_ms=%.3f lead_admitted_least=%.3f "
		    "last_prepared_after_ms=%.3f saved_ms=%.3f saved_plain_ms=%.3f own_ms=%.3f back:",
		    pass.key.width, pass.key.height, pass.frames, each(pass.draws),
		    ms(static_cast<int64_t>(pass.commit_ns)), static_cast<double>(eligible) * percent,
		    static_cast<double>(eligible - pass.textured) * percent, each(pass.clean),
		    each(pass.copied), each(pass.checked), pass.changed, pass.changed_draws,
		    static_cast<double>(pass.age_ns) * 1e-6 / static_cast<double>(pass.draws),
		    ms(pass.prepared.sum), least(pass.prepared), ms(pass.parsed.sum), least(pass.parsed),
		    ms(pass.admitted.sum), least(pass.admitted), ms(pass.tail_ns), ms(pass.saved_ns),
		    ms(pass.saved_plain_ns), own_ms);
		std::string line = text.data();
		for (size_t i = 1; i < BackCount; i++) {
			(void)std::snprintf(text.data(), text.size(), " %s=%.1f",
			                    BackName(static_cast<Back>(i)), each(pass.back[i]));
			line += text.data();
		}
		lines.push_back(std::move(line));
	}
	// The open frame's draws stay.
	for (auto& pass: m_passes) {
		auto open  = std::move(pass.frame);
		pass       = {.key = pass.key};
		pass.frame = std::move(open);
	}
	m_own_ns = 0;
	m_frames = 0;
	return lines;
}

} // namespace Libs::Graphics::PassLead
