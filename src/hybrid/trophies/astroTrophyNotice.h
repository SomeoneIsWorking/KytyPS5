// Trophy notifications: settings, queue, timeline, layout and chime, without ImGui, SDL or files.
// Adapted from Dragon's Crown Pro PC (src/trophies/trophy_notice.h, GPL-2.0).
#ifndef KYTY_HYBRID_TROPHIES_ASTROTROPHYNOTICE_H_
#define KYTY_HYBRID_TROPHIES_ASTROTROPHYNOTICE_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace astro::trophies::notice {

inline constexpr char kRuntimeId[] = "AstroHybridTrophyNotice/1";

inline constexpr char kEnabledEnv[]  = "ASTROHYBRID_TROPHY_NOTIFICATIONS";
inline constexpr char kPositionEnv[] = "ASTROHYBRID_TROPHY_POSITION";
inline constexpr char kDurationEnv[] = "ASTROHYBRID_TROPHY_DURATION";
inline constexpr char kSizeEnv[]     = "ASTROHYBRID_TROPHY_SIZE";
inline constexpr char kSoundEnv[]    = "ASTROHYBRID_TROPHY_SOUND";
inline constexpr char kVolumeEnv[]   = "ASTROHYBRID_TROPHY_VOLUME";

enum class Grade : int { kUnknown = 0, kPlatinum = 1, kGold = 2, kSilver = 3, kBronze = 4 };

inline Grade GradeOf(int value) {
	return value >= 1 && value <= 4 ? static_cast<Grade>(value) : Grade::kUnknown;
}

enum class Position { kTopRight, kTopLeft, kTopCenter, kBottomRight, kBottomLeft, kBottomCenter };

struct PositionChoice {
	Position         value;
	std::string_view key;
};

inline constexpr PositionChoice kPositions[] = {
    {Position::kTopRight, "top_right"},       {Position::kTopLeft, "top_left"},
    {Position::kTopCenter, "top_center"},     {Position::kBottomRight, "bottom_right"},
    {Position::kBottomLeft, "bottom_left"},   {Position::kBottomCenter, "bottom_center"},
};

inline constexpr int kMinDurationSeconds = 3;
inline constexpr int kMaxDurationSeconds = 10;
inline constexpr int kSizes[]            = {75, 100, 125, 150};
inline constexpr int kVolumeStep         = 5;

struct Settings {
	bool     enabled          = true;
	Position position         = Position::kTopRight;
	int      duration_seconds = 5;
	int      size_percent     = 100;
	bool     sound            = true;
	int      volume_percent   = 70;
};

inline std::optional<Position> ParsePosition(std::string_view value) {
	for (const auto& choice: kPositions) {
		if (choice.key == value) {
			return choice.value;
		}
	}
	return std::nullopt;
}

inline std::optional<bool> ParseFlag(std::string_view value) {
	for (std::string_view on: {"1", "on", "yes", "true"}) {
		if (value == on) {
			return true;
		}
	}
	for (std::string_view off: {"0", "off", "no", "false"}) {
		if (value == off) {
			return false;
		}
	}
	return std::nullopt;
}

inline std::optional<int> ParseWhole(std::string_view value) {
	if (value.empty() || value.size() > 4) {
		return std::nullopt;
	}
	int result = 0;
	for (const char c: value) {
		if (c < '0' || c > '9') {
			return std::nullopt;
		}
		result = result * 10 + (c - '0');
	}
	return result;
}

inline std::optional<int> ParseDuration(std::string_view value) {
	const auto seconds = ParseWhole(value);
	return seconds && *seconds >= kMinDurationSeconds && *seconds <= kMaxDurationSeconds ? seconds
	                                                                                    : std::nullopt;
}

inline std::optional<int> ParseSize(std::string_view value) {
	const auto percent = ParseWhole(value);
	return percent && std::find(std::begin(kSizes), std::end(kSizes), *percent) != std::end(kSizes)
	           ? percent
	           : std::nullopt;
}

inline std::optional<int> ParseVolume(std::string_view value) {
	const auto percent = ParseWhole(value);
	return percent && *percent <= 100 && *percent % kVolumeStep == 0 ? percent : std::nullopt;
}

// `read` returns a variable's value or null when unset. A missing or invalid value keeps the default.
inline Settings SettingsFrom(const std::function<const char*(const char*)>& read) {
	Settings   settings;
	const auto text = [&](const char* name) -> std::optional<std::string_view> {
		const char* value = read(name);
		return value != nullptr ? std::optional<std::string_view>(value) : std::nullopt;
	};
	if (const auto value = text(kEnabledEnv)) {
		settings.enabled = ParseFlag(*value).value_or(settings.enabled);
	}
	if (const auto value = text(kPositionEnv)) {
		settings.position = ParsePosition(*value).value_or(settings.position);
	}
	if (const auto value = text(kDurationEnv)) {
		settings.duration_seconds = ParseDuration(*value).value_or(settings.duration_seconds);
	}
	if (const auto value = text(kSizeEnv)) {
		settings.size_percent = ParseSize(*value).value_or(settings.size_percent);
	}
	if (const auto value = text(kSoundEnv)) {
		settings.sound = ParseFlag(*value).value_or(settings.sound);
	}
	if (const auto value = text(kVolumeEnv)) {
		settings.volume_percent = ParseVolume(*value).value_or(settings.volume_percent);
	}
	return settings;
}

inline constexpr int64_t kEnterMs = 420;
inline constexpr int64_t kExitMs  = 420;
inline constexpr int64_t kGlowMs  = 1100;

enum class Phase { kEnter, kHold, kExit, kDone };

struct Frame {
	Phase phase      = Phase::kDone;
	float visibility = 0.0f;
	float glow       = 0.0f;
	float sheen      = -1.0f; // light sweep position 0..1, negative when none
};

inline float Clamp01(float value) {
	return std::clamp(value, 0.0f, 1.0f);
}

inline float EaseOutCubic(float t) {
	const float u = 1.0f - Clamp01(t);
	return 1.0f - u * u * u;
}

inline float EaseInCubic(float t) {
	const float u = Clamp01(t);
	return u * u * u;
}

inline int64_t TotalMs(int duration_seconds) {
	return int64_t(std::clamp(duration_seconds, kMinDurationSeconds, kMaxDurationSeconds)) * 1000;
}

// `total_ms` includes the entrance and the exit; a notice told to leave early (`leave_ms` >= 0)
// runs a shortened exit from `leave_visibility`.
inline Frame FrameAt(int64_t elapsed_ms, int64_t total_ms, int64_t leave_ms = -1,
                     float leave_visibility = 1.0f) {
	Frame frame;
	elapsed_ms = std::max<int64_t>(elapsed_ms, 0);
	if (leave_ms >= 0 && elapsed_ms >= leave_ms) {
		const float   from = Clamp01(leave_visibility);
		const int64_t span = std::max<int64_t>(1, int64_t(float(kExitMs) * from));
		const int64_t into = elapsed_ms - leave_ms;
		if (into >= span || from <= 0.0f) {
			return frame;
		}
		frame.phase      = Phase::kExit;
		frame.visibility = from * (1.0f - EaseInCubic(float(into) / float(span)));
		return frame;
	}
	const int64_t exit_start = std::max(kEnterMs, total_ms - kExitMs);
	if (elapsed_ms < kEnterMs) {
		frame.phase      = Phase::kEnter;
		frame.visibility = EaseOutCubic(float(elapsed_ms) / float(kEnterMs));
	} else if (elapsed_ms < exit_start) {
		frame.phase      = Phase::kHold;
		frame.visibility = 1.0f;
	} else if (elapsed_ms < exit_start + kExitMs) {
		frame.phase      = Phase::kExit;
		frame.visibility = 1.0f - EaseInCubic(float(elapsed_ms - exit_start) / float(kExitMs));
	} else {
		return frame;
	}
	if (elapsed_ms < kGlowMs && frame.phase != Phase::kExit) {
		frame.glow = elapsed_ms < kEnterMs
		                 ? EaseOutCubic(float(elapsed_ms) / float(kEnterMs))
		                 : 1.0f - EaseOutCubic(float(elapsed_ms - kEnterMs) / float(kGlowMs - kEnterMs));
		frame.glow = Clamp01(frame.glow);
	}
	constexpr int64_t kSheenStart = kEnterMs / 2;
	constexpr int64_t kSheenMs    = 900;
	if (elapsed_ms >= kSheenStart && elapsed_ms < kSheenStart + kSheenMs) {
		frame.sheen = float(elapsed_ms - kSheenStart) / float(kSheenMs);
	}
	return frame;
}

struct Icon {
	int                  width  = 0;
	int                  height = 0;
	std::vector<uint8_t> rgba;
};

struct Notice {
	uint32_t                    service_label = 0;
	int                         id            = 0;
	Grade                       grade         = Grade::kUnknown;
	std::string                 name;
	std::shared_ptr<const Icon> icon;
};

inline std::string DisplayName(const Notice& notice) {
	return notice.name.empty() ? "Trophy " + std::to_string(notice.id) : notice.name;
}

inline const char* GradeLabel(Grade grade) {
	switch (grade) {
		case Grade::kPlatinum: return "Platinum";
		case Grade::kGold: return "Gold";
		case Grade::kSilver: return "Silver";
		case Grade::kBronze: return "Bronze";
		case Grade::kUnknown: break;
	}
	return "";
}

// One notice on screen at a time, in arrival order. Owned by the present thread.
class Queue {
public:
	struct Step {
		bool          started = false; // the active notice began: upload its icon, play the sound
		const Notice* notice  = nullptr;
		Frame         frame;
	};

	// False when dropped: the trophy was already announced this session. Notices without an id
	// (negative) come from Kyty's own trophy library, which keeps its own record.
	bool Push(Notice notice) {
		if (notice.id >= 0 && !shown_.insert({notice.service_label, notice.id}).second) {
			return false;
		}
		pending_.push_back(std::move(notice));
		return true;
	}

	// Disabling drops what waits and lets the notice on screen leave early.
	Step Advance(int64_t now_ms, const Settings& settings) {
		Step step;
		if (!settings.enabled) {
			pending_.clear();
			Leave(now_ms);
		}
		for (;;) {
			if (!active_ && !pending_.empty()) {
				active_ = std::move(pending_.front());
				pending_.pop_front();
				start_ms_     = now_ms;
				total_ms_     = TotalMs(settings.duration_seconds);
				leave_ms_     = -1;
				step.started  = true;
			}
			if (!active_) {
				return step;
			}
			step.frame = FrameAt(now_ms - start_ms_, total_ms_, leave_ms_, leave_visibility_);
			if (step.frame.phase != Phase::kDone) {
				step.notice = &*active_;
				return step;
			}
			active_.reset();
			step.started = false;
		}
	}

	[[nodiscard]] bool        Busy() const { return active_.has_value() || !pending_.empty(); }
	[[nodiscard]] std::size_t Pending() const { return pending_.size(); }

private:
	void Leave(int64_t now_ms) {
		if (!active_ || leave_ms_ >= 0) {
			return;
		}
		leave_visibility_ = FrameAt(now_ms - start_ms_, total_ms_).visibility;
		leave_ms_         = now_ms - start_ms_;
	}

	std::deque<Notice>                     pending_;
	std::set<std::pair<uint32_t, int>>     shown_;
	std::optional<Notice>                  active_;
	int64_t                                start_ms_         = 0;
	int64_t                                total_ms_         = 0;
	int64_t                                leave_ms_         = -1;
	float                                  leave_visibility_ = 1.0f;
};

struct Rect {
	float x0 = 0, y0 = 0, x1 = 0, y1 = 0;

	[[nodiscard]] float Width() const { return x1 - x0; }
	[[nodiscard]] float Height() const { return y1 - y0; }
	[[nodiscard]] bool  Overlaps(const Rect& o) const {
		 return x0 < o.x1 && o.x0 < x1 && y0 < o.y1 && o.y0 < y1;
	}
};

struct Layout {
	Rect  card;
	Rect  icon;
	float unit     = 1.0f; // pixels per design pixel (1080 lines at 100%)
	float rounding = 0.0f;
	float text_x = 0.0f, text_right = 0.0f;
	float label_px = 0.0f, name_px = 0.0f, grade_px = 0.0f;
	float label_y = 0.0f, name_y = 0.0f, grade_y = 0.0f;
	float slide_x = 0.0f, slide_y = 0.0f; // offset when fully hidden
};

inline bool IsTop(Position position) {
	return position == Position::kTopRight || position == Position::kTopLeft ||
	       position == Position::kTopCenter;
}

inline bool IsCentered(Position position) {
	return position == Position::kTopCenter || position == Position::kBottomCenter;
}

inline bool IsLeft(Position position) {
	return position == Position::kTopLeft || position == Position::kBottomLeft;
}

// `text_width` is the widest line at unit 1. Rects in `avoid` (the frame counter) push the card
// towards the middle of the screen; the card never leaves `area`.
inline Layout ComputeLayout(const Rect& area, int size_percent, Position position, float text_width,
                            const std::vector<Rect>& avoid = {}) {
	constexpr float kHeight = 92.0f, kIcon = 68.0f, kPad = 12.0f, kGap = 14.0f, kMargin = 24.0f;
	constexpr float kMinWidth = 340.0f, kMaxWidth = 520.0f;
	const float width_px  = std::max(area.Width(), 1.0f);
	const float height_px = std::max(area.Height(), 1.0f);
	float       unit = height_px / 1080.0f * float(std::clamp(size_percent, 50, 200)) / 100.0f;
	const float design_width =
	    std::clamp(kPad + kIcon + kGap + std::max(text_width, 0.0f) + kPad * 1.5f, kMinWidth, kMaxWidth);
	unit = std::min({unit, (width_px - 16.0f) / (design_width + 2.0f * kMargin),
	                 (height_px - 16.0f) / (kHeight + 2.0f * kMargin)});
	unit = std::max(unit, 0.05f);

	Layout layout;
	layout.unit    = unit;
	const float w  = design_width * unit;
	const float h  = kHeight * unit;
	const float margin = kMargin * unit;
	const float x0 = IsCentered(position) ? area.x0 + (width_px - w) * 0.5f
	                 : IsLeft(position)   ? area.x0 + margin
	                                      : area.x1 - margin - w;
	const float y0 = IsTop(position) ? area.y0 + margin : area.y1 - margin - h;
	Rect        card {x0, y0, x0 + w, y0 + h};
	const float gap = 8.0f * unit;
	for (int pass = 0; pass < 4; ++pass) {
		bool moved = false;
		for (const Rect& other: avoid) {
			if (!card.Overlaps(other)) {
				continue;
			}
			const float y = IsTop(position) ? other.y1 + gap : other.y0 - gap - h;
			card          = {card.x0, y, card.x1, y + h};
			moved         = true;
		}
		if (!moved) {
			break;
		}
	}
	const float dy = std::clamp(card.y0, area.y0, std::max(area.y0, area.y1 - h)) - card.y0;
	const float dx = std::clamp(card.x0, area.x0, std::max(area.x0, area.x1 - w)) - card.x0;
	card           = {card.x0 + dx, card.y0 + dy, card.x1 + dx, card.y1 + dy};
	layout.card    = card;

	const float icon_y = card.y0 + (h - kIcon * unit) * 0.5f;
	layout.icon        = {card.x0 + kPad * unit, icon_y, card.x0 + (kPad + kIcon) * unit,
	                      icon_y + kIcon * unit};
	layout.rounding    = 10.0f * unit;
	layout.text_x      = layout.icon.x1 + kGap * unit;
	layout.text_right  = card.x1 - kPad * 1.5f * unit;
	layout.label_px    = 15.0f * unit;
	layout.name_px     = 22.0f * unit;
	layout.grade_px    = 15.0f * unit;
	layout.label_y     = card.y0 + 14.0f * unit;
	layout.name_y      = card.y0 + 34.0f * unit;
	layout.grade_y     = card.y0 + 63.0f * unit;
	constexpr float kSlide = 46.0f;
	if (IsCentered(position)) {
		layout.slide_y = (IsTop(position) ? -kSlide : kSlide) * unit;
	} else {
		layout.slide_x = (IsLeft(position) ? -kSlide : kSlide) * unit;
	}
	return layout;
}

// Longest prefix of `text` (whole UTF-8 sequences) whose width with an ellipsis fits `max_width`.
inline std::string FitText(const std::string& text, float max_width,
                           const std::function<float(const std::string&)>& width) {
	if (width(text) <= max_width) {
		return text;
	}
	static const std::string kEllipsis = "\xE2\x80\xA6";
	std::vector<std::size_t> cuts;
	for (std::size_t i = 1; i <= text.size(); ++i) {
		if (i == text.size() || (static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
			cuts.push_back(i);
		}
	}
	std::size_t lo = 0;
	std::size_t hi = cuts.size();
	while (lo < hi) {
		const std::size_t mid = (lo + hi + 1) / 2;
		if (width(text.substr(0, cuts[mid - 1]) + kEllipsis) <= max_width) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	return lo == 0 ? kEllipsis : text.substr(0, cuts[lo - 1]) + kEllipsis;
}

// A malformed sequence yields U+FFFD and moves on one byte.
inline std::vector<char32_t> DecodeUtf8(std::string_view text) {
	std::vector<char32_t> out;
	for (std::size_t i = 0; i < text.size();) {
		const auto c      = static_cast<unsigned char>(text[i]);
		const int  length = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
		bool       ok     = length > 0 && i + std::size_t(length) <= text.size();
		char32_t   cp     = length == 1 ? c : length == 2 ? c & 0x1F : length == 3 ? c & 0x0F : c & 0x07;
		for (int k = 1; ok && k < length; ++k) {
			const auto next = static_cast<unsigned char>(text[i + std::size_t(k)]);
			ok              = (next & 0xC0) == 0x80;
			cp              = (cp << 6) | (next & 0x3F);
		}
		if (!ok) {
			out.push_back(0xFFFD);
			++i;
			continue;
		}
		out.push_back(cp);
		i += std::size_t(length);
	}
	return out;
}

// The trophy's name when the font can draw all of it, otherwise "Trophy <id>".
inline std::string DrawableName(const Notice& notice, const std::function<bool(char32_t)>& has_glyph) {
	const std::string name = DisplayName(notice);
	for (const char32_t cp: DecodeUtf8(name)) {
		if (cp == 0xFFFD || (cp >= 0x20 && !has_glyph(cp))) {
			return "Trophy " + std::to_string(notice.id);
		}
	}
	return name;
}

inline constexpr int kChimeRate = 48000;

// An original synthesized bell arpeggio (G5, B5, D6, G6), mono float samples.
inline std::vector<float> SynthesizeChime(int rate = kChimeRate) {
	constexpr float kPi     = 3.14159265358979f;
	constexpr float kNotes[] = {783.99f, 987.77f, 1174.66f, 1567.98f};
	constexpr float kStep   = 0.085f;
	constexpr float kLength = 1.35f;
	const auto      count   = std::size_t(float(rate) * (kStep * 3.0f + kLength));
	std::vector<float> samples(count, 0.0f);
	for (std::size_t n = 0; n < std::size(kNotes); ++n) {
		const auto  start = std::size_t(float(rate) * kStep * float(n));
		const float level = n + 1 == std::size(kNotes) ? 0.30f : 0.22f;
		for (std::size_t i = 0; start + i < count; ++i) {
			const float t      = float(i) / float(rate);
			const float attack = std::min(t / 0.004f, 1.0f);
			const float decay  = std::exp(-t * 3.2f);
			const float f      = kNotes[n];
			const float tone   = std::sin(2 * kPi * f * t) +
			                   0.32f * std::sin(2 * kPi * f * 2.0f * t) * std::exp(-t * 4.0f) +
			                   0.12f * std::sin(2 * kPi * f * 3.01f * t) * std::exp(-t * 7.0f);
			samples[start + i] += level * attack * decay * tone;
		}
	}
	const auto fade = std::size_t(float(rate) * 0.05f);
	for (std::size_t i = 0; i < fade && i < count; ++i) {
		samples[count - 1 - i] *= float(i) / float(fade);
	}
	for (float& s: samples) {
		s = std::clamp(s, -1.0f, 1.0f);
	}
	return samples;
}

inline float VolumeGain(const Settings& settings) {
	return settings.sound ? float(std::clamp(settings.volume_percent, 0, 100)) / 100.0f : 0.0f;
}

} // namespace astro::trophies::notice

#endif // KYTY_HYBRID_TROPHIES_ASTROTROPHYNOTICE_H_
