#include "graphics/guest_gpu/capture/drawLeaveOut.h"

#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/debug.h"

#include <cinttypes>
#include <cstdio>
#include <sstream>

namespace Libs::Graphics::CpCapture {

std::optional<std::vector<DrawLeaveOut::Pass>> DrawLeaveOut::Parse(const std::string& text) {
	std::vector<Pass>  passes;
	std::istringstream list(text);
	for (std::string item; std::getline(list, item, ',');) {
		Pass               pass;
		char               at = 0;
		char               by = 0;
		std::istringstream fields(item);
		if (!(fields >> pass.colors >> at >> pass.width >> by >> pass.height) || at != '@' ||
		    by != 'x' || !fields.eof()) {
			return std::nullopt;
		}
		passes.push_back(pass);
	}
	return passes.empty() ? std::nullopt : std::optional(passes);
}

void DrawLeaveOut::Set(const std::vector<Pass>& passes) {
	std::vector<Entry> entries(passes.size());
	for (size_t i = 0; i < passes.size(); i++) {
		entries[i].pass = passes[i];
	}
	m_entries.swap(entries);
	m_on.store(!m_entries.empty(), std::memory_order_release);
}

bool DrawLeaveOut::Matches(const HW::Context& registers, bool count) {
	const auto& depth = registers.GetDepthRenderTarget();
	if (depth.z_read_base_addr == 0 && depth.z_write_base_addr == 0) {
		return false;
	}
	Pass pass {.colors = 0, .width = depth.size.x_max + 1u, .height = depth.size.y_max + 1u};
	for (uint32_t slot = 0; slot < 8; slot++) {
		if (render_target_bound(registers.GetRenderTarget(slot)) &&
		    render_target_mask_slot(registers.GetRenderTargetMask(), slot) != 0) {
			pass.colors++;
		}
	}
	for (auto& entry: m_entries) {
		if (entry.pass == pass) {
			if (count) {
				entry.draws.fetch_add(1, std::memory_order_relaxed);
			}
			return true;
		}
	}
	return false;
}

void DrawLeaveOut::Print() const {
	for (const auto& entry: m_entries) {
		std::printf("Replay: left out %" PRIu64 " draws of %u@%ux%u\n", entry.draws.load(),
		            entry.pass.colors, entry.pass.width, entry.pass.height);
	}
}

} // namespace Libs::Graphics::CpCapture
