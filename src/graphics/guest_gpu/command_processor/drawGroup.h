#ifndef GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DRAW_GROUP_H
#define GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DRAW_GROUP_H

#include "graphics/guest_gpu/pm4.h"
#include "hybrid/kytyGpuDrawPacket.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace Libs::Graphics {

class CommandProcessor;

// A NOP with draws in it (hybrid/kytyGpuDrawPacket.h).
class DrawGroup {
public:
	// `body` follows the packet's header, `remaining_dw` counts from the header. Empty for a NOP
	// that is not such a packet, one of another version included: it is skipped as any other.
	[[nodiscard]] static std::optional<DrawGroup> Find(uint32_t header, const uint32_t* body,
	                                                   uint32_t remaining_dw) {
		if (((header >> 8u) & 0xffu) != Pm4::IT_NOP || KYTY_PM4_R(header) != Pm4::R_ZERO ||
		    remaining_dw < 2 || body[0] != KYTY_GPU_DRAW_GROUP_MAGIC) {
			return {};
		}
		const uint32_t length = KYTY_PM4_LEN(header);
		if (length > remaining_dw || length < 1u + GroupWords) {
			return {};
		}
		DrawGroup found;
		std::memcpy(&found.m_group, body, sizeof(found.m_group));
		const auto& group = found.m_group;
		const bool  ranges = group.version == KYTY_GPU_DRAW_GROUP_VERSION_RANGES;
		if ((group.version != KYTY_GPU_DRAW_GROUP_VERSION && !ranges) || group.draws == 0 ||
		    group.stages > KYTY_GPU_DRAW_GROUP_STAGES) {
			return {};
		}
		uint32_t row_words = RowWords;
		for (const auto& stage: std::span(group.stage).first(group.stages)) {
			if (!IsUserData(stage.first_register, stage.words)) {
				return {};
			}
			row_words += stage.words;
		}
		const uint32_t rows_end = 1u + GroupWords + uint32_t {group.draws} * row_words;
		if (group.row_words != row_words || length < rows_end ||
		    (ranges ? (length - rows_end) % RangeWords != 0 : length != rows_end)) {
			return {};
		}
		found.m_rows        = body + GroupWords;
		found.m_ranges      = body + rows_end - 1u;
		found.m_range_count = (length - rows_end) / RangeWords;
		return found;
	}

	[[nodiscard]] bool Indirect() const {
		return (m_group.flags & KYTY_GPU_DRAW_GROUP_INDIRECT) != 0;
	}

	void Draw(CommandProcessor& cp) const;

private:
	static constexpr uint32_t GroupWords = sizeof(KytyGpuDrawGroup) / sizeof(uint32_t);
	static constexpr uint32_t RowWords   = sizeof(KytyGpuDrawRow) / sizeof(uint32_t);
	static constexpr uint32_t RangeWords = sizeof(KytyGpuDrawRange) / sizeof(uint32_t);

	[[nodiscard]] static constexpr bool IsUserData(uint32_t first, uint32_t words) {
		const auto within = [&](uint32_t begin, uint32_t end) {
			return first >= begin && first <= end && words <= end - first + 1u;
		};
		return words != 0 &&
		       (within(Pm4::SPI_SHADER_USER_DATA_PS_0, Pm4::SPI_SHADER_USER_DATA_PS_31) ||
		        within(Pm4::SPI_SHADER_USER_DATA_GS_0, Pm4::SPI_SHADER_USER_DATA_GS_31) ||
		        within(Pm4::SPI_SHADER_USER_DATA_HS_0, Pm4::SPI_SHADER_USER_DATA_HS_31) ||
		        within(Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS, Pm4::SPI_SHADER_USER_DATA_ADDR_HI_GS) ||
		        within(Pm4::SPI_SHADER_USER_DATA_ADDR_LO_HS, Pm4::SPI_SHADER_USER_DATA_ADDR_HI_HS));
	}

	KytyGpuDrawGroup m_group {};
	const uint32_t*  m_rows        = nullptr;
	const uint32_t*  m_ranges      = nullptr;
	uint32_t         m_range_count = 0;
};

} // namespace Libs::Graphics

#endif // GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DRAW_GROUP_H
