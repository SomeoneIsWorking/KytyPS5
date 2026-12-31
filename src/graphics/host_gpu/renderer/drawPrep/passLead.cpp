#include "graphics/host_gpu/renderer/drawPrep/passLead.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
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

double ReadyPart(const BlockFrame& frame) noexcept {
	// The rest is committed at lead + (1 - part) * span. The block is ready at the later of prepare
	// and (1 - part) * prepare + part * build.
	const auto lead    = static_cast<double>(frame.lead_ns);
	const auto prepare = static_cast<double>(frame.prepare_ns);
	const auto build   = static_cast<double>(frame.build_ns);
	const auto span    = static_cast<double>(frame.span_ns);
	const auto spare   = lead + span - prepare;
	if (spare < 0.0) {
		return 0.0;
	}
	const auto prepared = span > spare ? spare / span : 1.0;
	const auto slope    = span + build - prepare;
	const auto built    = slope > spare ? spare / slope : 1.0;
	return std::min(prepared, built);
}

Ledger::Block Ledger::BlockOf(std::span<const Pending> draws) const noexcept {
	const auto& first = draws.front().times;
	Block       block;
	auto        unblocked = first.unblocked;
	for (const auto& draw: draws) {
		block.prepare_ns += static_cast<int64_t>(draw.times.prepare_ns);
		block.waits += draw.times.unblocked != unblocked ? 1 : 0;
		unblocked = draw.times.unblocked;
	}
	const auto build = static_cast<int64_t>(draws.size()) * m_threads.build_ns;
	const auto from  = [&](uint64_t start) {
		return BlockFrame {
		    .lead_ns    = static_cast<int64_t>(first.started) - static_cast<int64_t>(start),
		    .prepare_ns = block.prepare_ns / std::max(1u, m_threads.preparing),
		    .build_ns   = build,
		    .span_ns    = static_cast<int64_t>(draws.back().times.ended - first.started)};
	};
	block.admitted = from(first.admitted);
	block.open     = from(std::max(first.admitted, first.unblocked));
	block.parsed   = from(first.parsed);
	return block;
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
		uint64_t last = 0;
		for (const auto& draw: pass.frame) {
			last = std::max(last, draw.times.prepared);
		}
		pass.tail_ns += std::max<int64_t>(0, static_cast<int64_t>(last) - started);
		pass.saved_ns += Saved(pass.frame, true);
		pass.saved_plain_ns += Saved(pass.frame, false);
		pass.blocks.push_back(BlockOf(pass.frame));
		pass.frame.clear();
	}
}

namespace {

struct Spread {
	double median = 0.0;
	double worst  = 0.0; // a tenth of the values are at or below it
};
Spread SpreadOf(std::vector<double> values) {
	std::ranges::sort(values);
	return {values[values.size() / 2], values[(values.size() - 1) / 10]};
}

} // namespace

std::string Ledger::BlockLine(const Pass& pass) const {
	const auto spread = [&](const auto& value) {
		std::vector<double> values;
		values.reserve(pass.blocks.size());
		for (const auto& block: pass.blocks) {
			values.push_back(value(block));
		}
		return SpreadOf(std::move(values));
	};
	const auto waits = spread([](const Block& b) { return -static_cast<double>(b.waits); });
	const auto ms    = [](int64_t ns) { return static_cast<double>(ns) * 1e-6; };
	std::array<char, 384> text {};
	(void)std::snprintf(text.data(), text.size(),
	                    "CpBlock: %ux%u c%u frames=%zu draws=%.1f span_ms=%.3f prepare_ms=%.3f "
	                    "threads=%u need_ms=%.3f waits=%.0f/%.0f",
	                    pass.key.width, pass.key.height, pass.key.colors, pass.blocks.size(),
	                    static_cast<double>(pass.draws) / static_cast<double>(pass.frames),
	                    spread([&](const Block& b) { return ms(b.open.span_ns); }).median,
	                    spread([&](const Block& b) { return ms(b.prepare_ns); }).median,
	                    m_threads.preparing,
	                    spread([&](const Block& b) { return ms(b.open.Need()); }).median,
	                    std::abs(waits.median), std::abs(waits.worst));
	std::string line   = text.data();
	const auto  append = [&](const char* name, BlockFrame Block::* from) {
		const auto lead = spread([&](const Block& b) { return ms((b.*from).lead_ns); });
		const auto spare =
		    spread([&](const Block& b) { return ms((b.*from).lead_ns - (b.*from).Need()); });
		const auto part = spread([&](const Block& b) { return 100.0 * ReadyPart(b.*from); });
		(void)std::snprintf(text.data(), text.size(),
		                    " | %s lead_ms=%.3f/%.3f spare_ms=%.3f/%.3f ready_pct=%.0f/%.0f %s",
		                    name, lead.median, lead.worst, spare.median, spare.worst, part.median,
		                    part.worst,
		                    spare.worst >= 0.0    ? "ready"
		                    : spare.median >= 0.0 ? "mostly"
		                                          : "late");
		line += text.data();
	};
	append("submitted", &Block::admitted);
	append("open", &Block::open);
	append("parsed", &Block::parsed);
	return line;
}

std::vector<std::string> Ledger::TakeLines() {
	std::vector<std::string> lines;
	const auto               own_ms =
	    static_cast<double>(m_own_ns) * 1e-6 / static_cast<double>(std::max<uint64_t>(1, m_frames));
	for (const auto& pass: m_passes) {
		if (pass.frames == 0) {
			continue;
		}
		lines.push_back(BlockLine(pass));
		const auto frames = static_cast<double>(pass.frames);
		const auto each   = [&](uint64_t value) { return static_cast<double>(value) / frames; };
		const auto ms     = [&](int64_t ns) { return static_cast<double>(ns) * 1e-6 / frames; };
		const auto least  = [](const Lead& lead) { return static_cast<double>(lead.least) * 1e-6; };
		const auto eligible = pass.back[static_cast<size_t>(Back::None)];
		const auto percent  = 100.0 / static_cast<double>(pass.draws);
		std::array<char, 768> text {};
		(void)std::snprintf(
		    text.data(), text.size(),
		    "CpLead: %ux%u c%u frames=%" PRIu64 " draws=%.1f commit_ms=%.3f eligible_pct=%.1f "
		    "eligible_plain_pct=%.1f clean_ranges=%.1f copied_ranges=%.1f checked_ranges=%.1f "
		    "changed_ranges=%" PRIu64 " changed_draws=%" PRIu64 " checked_age_ms=%.3f "
		    "lead_prepared_ms=%.3f lead_prepared_least=%.3f lead_parsed_ms=%.3f "
		    "lead_parsed_least=%.3f lead_admitted_ms=%.3f lead_admitted_least=%.3f "
		    "last_prepared_after_ms=%.3f saved_ms=%.3f saved_plain_ms=%.3f own_ms=%.3f back:",
		    pass.key.width, pass.key.height, pass.key.colors, pass.frames, each(pass.draws),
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
