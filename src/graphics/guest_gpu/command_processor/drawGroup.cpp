#include "graphics/guest_gpu/command_processor/drawGroup.h"

#include "common/logging/log.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"

namespace Libs::Graphics {

void DrawGroup::Draw(CommandProcessor& cp) const {
	// Each draw through the handler of the packet it stands for.
	const auto  opcode = Indirect() ? Pm4::IT_DRAW_INDEX_INDIRECT : Pm4::IT_DRAW_INDEX_OFFSET_2;
	const auto* words  = m_rows;
	for (uint32_t draw = 0; draw < m_group.draws; draw++) {
		KytyGpuDrawRow row;
		std::memcpy(&row, words, sizeof(row));
		words += RowWords;
		for (const auto& stage: std::span(m_group.stage).first(m_group.stages)) {
			for (uint32_t i = 0; i < stage.words; i++) {
				const auto offset = uint32_t {stage.first_register} + i;
				g_hw_sh_indirect_func[offset](cp, offset, words[i]);
			}
			words += stage.words;
		}
		if ((row.sets & KYTY_GPU_DRAW_FIRST_VERTEX) != 0) {
			cp.GetUcfg().SetIndexOffset(row.first_vertex);
		}
		if ((row.sets & KYTY_GPU_DRAW_INSTANCES) != 0) {
			cp.SetNumInstances(row.instances);
		}
		if ((row.sets & KYTY_GPU_DRAW_INDEX_BASE) != 0) {
			cp.SetIndexBaseAddress(row.index_base[0] |
			                       (static_cast<uint64_t>(row.index_base[1]) << 32u));
		}
		if ((row.sets & KYTY_GPU_DRAW_INDEX_COUNT) != 0) {
			cp.SetIndexBufferSize(row.index_count);
		}
		if ((row.sets & KYTY_GPU_DRAW_INDEX_TYPE) != 0) {
			cp.SetIndexType(row.index_type & 0x3u);
		}
		if ((row.sets & KYTY_GPU_DRAW_ARGUMENTS) != 0) {
			cp.SetDrawIndirectArgsBaseAddress(row.arguments[0] |
			                                  (static_cast<uint64_t>(row.arguments[1]) << 32u));
		}
		if ((row.sets & KYTY_GPU_DRAW_RANGES) != 0) {
			const uint32_t first = row.draw[1];
			const uint32_t count = row.draw[2];
			if (Indirect() || first > m_range_count || count > m_range_count - first) {
				LOGF_COLOR(Log::Color::Red, "DrawGroup: ranges %u+%u of %u, the draw is left out\n",
				           first, count, m_range_count);
				continue;
			}
			cp.GetShCtx().SetStartInstanceUserSgpr(HW::VertexShaderInfo::StartInstanceInId);
			cp.DrawIndexRanges(m_ranges + size_t {first} * RangeWords, count);
			continue;
		}
		constexpr uint32_t length = 5;
		(void)g_cp_op_func[opcode](cp, KYTY_PM4(length, opcode, 0u), row.draw, length, length);
	}
}

} // namespace Libs::Graphics
