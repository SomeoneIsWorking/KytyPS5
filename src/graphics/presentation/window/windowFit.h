#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWFIT_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWFIT_H_

// Windowed-mode sizing and picture placement: pure arithmetic, no SDL.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Libs::Graphics::WindowFit {

// Room the title bar takes at 100% scaling, used when the window system cannot report real borders.
inline constexpr int kEstimatedTitleBarHeight = 40;

// A picture this close to filling the target is stretched the last pixels instead of leaving a sliver bar.
inline constexpr int kStretchTolerance = 2;

struct Borders {
	int top = 0, left = 0, bottom = 0, right = 0;
};

struct Placement {
	int width = 0, height = 0; // client size
	int x = 0, y = 0;          // client origin that centres the decorated window in the area
};

struct Rect {
	int x = 0, y = 0, width = 0, height = 0;
};

inline Borders EstimatedBorders(float display_scale) {
	const float scale = display_scale > 0.0f ? display_scale : 1.0f;
	return {static_cast<int>(kEstimatedTitleBarHeight * scale + 0.5f), 0, 0, 0};
}

// Keeps the client size when the decorated window fits the area; otherwise shrinks it by one common factor. Only the
// vertical borders limit the fit: Windows reports invisible side frames that may overhang the screen edge.
inline Placement FitToArea(int width, int height, Borders borders, int area_x, int area_y, int area_w, int area_h) {
	const int extra_w = borders.left + borders.right;
	const int extra_h = borders.top + borders.bottom;
	double    scale   = 1.0;
	if (width > 0 && height > 0 && area_w > 0 && area_h > 0) {
		const double room_h = std::max(1.0, static_cast<double>(area_h - extra_h));
		scale               = std::min({1.0, static_cast<double>(area_w) / width, room_h / height});
	}
	Placement fit;
	fit.width  = std::max(1, scale < 1.0 ? static_cast<int>(std::lround(width * scale)) : width);
	fit.height = std::max(1, scale < 1.0 ? static_cast<int>(std::lround(height * scale)) : height);
	fit.x      = area_x + (area_w - (fit.width + extra_w)) / 2 + borders.left;
	fit.y      = area_y + (area_h - (fit.height + extra_h)) / 2 + borders.top;
	return fit;
}

// Whether a window with this client rectangle already lies inside the area (same border rule as FitToArea).
inline bool FitsArea(int x, int y, int width, int height, Borders borders, int area_x, int area_y, int area_w,
                     int area_h) {
	if (area_w <= 0 || area_h <= 0) {
		return true;
	}
	return x >= area_x && x + width <= area_x + area_w && y - borders.top >= area_y &&
	       y + height + borders.bottom <= area_y + area_h;
}

// SDL window coordinates for a size in pixels; density is pixels per coordinate (1 unless the window is scaled).
inline int ToWindowUnits(int pixels, double density) {
	if (pixels <= 0 || !(density > 0.0)) {
		return pixels;
	}
	return std::max(1, static_cast<int>(std::lround(pixels / density)));
}

// The largest rectangle of the picture's shape inside the target, centred; the whole target when the shape matches.
inline Rect FitPicture(int picture_w, int picture_h, int target_w, int target_h) {
	Rect full {0, 0, target_w, target_h};
	if (picture_w <= 0 || picture_h <= 0 || target_w <= 0 || target_h <= 0) {
		return full;
	}
	Rect fit = full;
	if (static_cast<int64_t>(target_w) * picture_h >= static_cast<int64_t>(target_h) * picture_w) {
		fit.width = static_cast<int>(std::llround(static_cast<double>(target_h) * picture_w / picture_h));
	} else {
		fit.height = static_cast<int>(std::llround(static_cast<double>(target_w) * picture_h / picture_w));
	}
	fit.width  = std::clamp(fit.width, 1, target_w);
	fit.height = std::clamp(fit.height, 1, target_h);
	if (target_w - fit.width <= kStretchTolerance && target_h - fit.height <= kStretchTolerance) {
		return full;
	}
	fit.x = (target_w - fit.width) / 2;
	fit.y = (target_h - fit.height) / 2;
	return fit;
}

} // namespace Libs::Graphics::WindowFit

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_WINDOWFIT_H_
