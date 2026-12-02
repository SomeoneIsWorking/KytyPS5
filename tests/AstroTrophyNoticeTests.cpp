// Adapted from Dragon's Crown Pro PC (tests/trophy_notice_tests.cpp, GPL-2.0).
#ifndef ASTRO_STANDALONE
#include "hybrid/kytyGpuApi.h"
#endif
#include "hybrid/trophies/astroTrophyNotice.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace astro::trophies::notice;

int g_checks = 0;

void Check(bool condition, const char* what, int line) {
	++g_checks;
	if (!condition) {
		std::fprintf(stderr, "AstroTrophyNoticeTests: line %d: %s\n", line, what);
		std::abort();
	}
}

#define CHECK(condition) Check((condition), #condition, __LINE__)

Notice Real(int id, Grade grade = Grade::kGold, uint32_t label = 0) {
	Notice notice;
	notice.service_label = label;
	notice.id            = id;
	notice.grade         = grade;
	notice.name          = "Trophy name " + std::to_string(id);
	return notice;
}

Settings FromVariables(const std::map<std::string, std::string>& variables) {
	return SettingsFrom([&](const char* name) -> const char* {
		const auto found = variables.find(name);
		return found == variables.end() ? nullptr : found->second.c_str();
	});
}

void TestSettings() {
	const Settings defaults = FromVariables({});
	CHECK(defaults.enabled && defaults.position == Position::kTopRight && defaults.duration_seconds == 5);
	CHECK(defaults.size_percent == 100 && defaults.sound && defaults.volume_percent == 70);
	const Settings custom = FromVariables({{kEnabledEnv, "0"},
	                                       {kPositionEnv, "bottom_center"},
	                                       {kDurationEnv, "10"},
	                                       {kSizeEnv, "150"},
	                                       {kSoundEnv, "off"},
	                                       {kVolumeEnv, "35"}});
	CHECK(!custom.enabled && custom.position == Position::kBottomCenter && custom.duration_seconds == 10);
	CHECK(custom.size_percent == 150 && !custom.sound && custom.volume_percent == 35);
	const Settings invalid = FromVariables({{kEnabledEnv, "maybe"},
	                                        {kPositionEnv, "middle"},
	                                        {kDurationEnv, "2"},
	                                        {kSizeEnv, "110"},
	                                        {kSoundEnv, ""},
	                                        {kVolumeEnv, "33"}});
	CHECK(invalid.enabled && invalid.position == Position::kTopRight && invalid.duration_seconds == 5);
	CHECK(invalid.size_percent == 100 && invalid.sound && invalid.volume_percent == 70);
	CHECK(!ParseDuration("11") && ParseDuration("3") == 3 && !ParseVolume("105") && ParseVolume("0") == 0);
	CHECK(!ParseSize("-75") && !ParseVolume("1000000"));
	for (const auto& choice: kPositions) {
		CHECK(ParsePosition(choice.key) == choice.value);
	}
	Settings muted;
	muted.sound = false;
	CHECK(VolumeGain(muted) == 0.0f && VolumeGain(Settings {}) == 0.7f);
}

void TestTimeline() {
	const int64_t total = TotalMs(5);
	CHECK(total == 5000 && TotalMs(1) == 3000 && TotalMs(99) == 10000);
	Frame f = FrameAt(0, total);
	CHECK(f.phase == Phase::kEnter && f.visibility == 0.0f);
	f = FrameAt(kEnterMs / 2, total);
	CHECK(f.phase == Phase::kEnter && f.visibility > 0.5f && f.visibility < 1.0f && f.glow > 0.0f);
	f = FrameAt(kEnterMs, total);
	CHECK(f.phase == Phase::kHold && f.visibility == 1.0f);
	f = FrameAt(2500, total);
	CHECK(f.phase == Phase::kHold && f.glow == 0.0f && f.sheen < 0.0f);
	f = FrameAt(total - kExitMs / 2, total);
	CHECK(f.phase == Phase::kExit && f.visibility > 0.0f && f.visibility < 0.9f);
	CHECK(FrameAt(total, total).phase == Phase::kDone);
	const float mid_enter = FrameAt(100, total).visibility;
	const Frame leaving   = FrameAt(101, total, 100, mid_enter);
	CHECK(leaving.phase == Phase::kExit && leaving.visibility <= mid_enter);
	CHECK(FrameAt(100 + kExitMs, total, 100, mid_enter).phase == Phase::kDone);
}

void TestFrameRateIndependence() {
	for (const double fps: {30.0, 60.0, 120.0, 144.0, 240.0, 1000.0}) {
		Queue          queue;
		const Settings settings;
		queue.Push(Real(1));
		int64_t      done_at = -1;
		int          started = 0;
		const double step    = 1000.0 / fps;
		for (double t = 0; t < 7000; t += step) {
			const auto s = queue.Advance(int64_t(t), settings);
			started += s.started ? 1 : 0;
			if (s.notice == nullptr && done_at < 0) {
				done_at = int64_t(t);
			}
		}
		CHECK(started == 1 && done_at >= 5000 && done_at <= 5000 + int64_t(step) + 1);
	}
	// A stall between frames never stretches a card: it ends on time.
	Queue          queue;
	const Settings settings;
	queue.Push(Real(1));
	queue.Advance(0, settings);
	CHECK(queue.Advance(2000, settings).frame.phase == Phase::kHold);
	CHECK(queue.Advance(5000, settings).notice == nullptr && !queue.Busy());
}

void TestQueue() {
	const Settings settings;
	{
		Queue queue;
		for (const int id: {7, 3, 9}) {
			CHECK(queue.Push(Real(id)));
		}
		std::vector<int>     order;
		std::map<int, int64_t> shown;
		for (int64_t now = 0; now < 20000; now += 16) {
			const auto s = queue.Advance(now, settings);
			if (s.started) {
				order.push_back(s.notice->id);
			}
			if (s.notice != nullptr) {
				shown[s.notice->id] += 16;
			}
		}
		CHECK((order == std::vector<int> {7, 3, 9}));
		for (const int id: {7, 3, 9}) {
			CHECK(shown[id] >= 4980 && shown[id] <= 5020);
		}
	}
	{
		// The last trophy, then the Platinum it completes.
		Queue queue;
		queue.Push(Real(43, Grade::kBronze));
		queue.Push(Real(0, Grade::kPlatinum));
		CHECK(queue.Advance(0, settings).notice->grade == Grade::kBronze);
		const auto platinum = queue.Advance(5000, settings);
		CHECK(platinum.started && platinum.notice->grade == Grade::kPlatinum);
	}
	{
		// A trophy is announced once per session; the same id of another service label is another trophy.
		Queue queue;
		CHECK(queue.Push(Real(5)) && !queue.Push(Real(5)));
		CHECK(queue.Push(Real(5, Grade::kBronze, 1)));
		queue.Advance(0, settings);
		queue.Advance(5000, settings);
		queue.Advance(10000, settings);
		CHECK(!queue.Push(Real(5)));
	}
	{
		// Every real unlock is kept, in order, however many arrive together.
		Queue queue;
		for (int id = 0; id < 200; ++id) {
			CHECK(queue.Push(Real(id)));
		}
		CHECK(queue.Pending() == 200);
		int64_t now  = 0;
		int     next = 0;
		for (; next < 200; now += 5000) {
			const auto step = queue.Advance(now, settings);
			CHECK(step.started && step.notice->id == next);
			++next;
		}
	}
	{
		// Legacy notices without an id are not deduplicated against each other.
		Queue  queue;
		Notice legacy = Real(-1);
		CHECK(queue.Push(legacy) && queue.Push(legacy));
	}
}

void TestDisabling() {
	Settings settings;
	Queue    queue;
	queue.Push(Real(1));
	queue.Push(Real(2));
	queue.Advance(0, settings);
	queue.Advance(1500, settings);
	settings.enabled   = false;
	const auto leaving = queue.Advance(1600, settings);
	CHECK(leaving.notice != nullptr && leaving.frame.phase == Phase::kExit && queue.Pending() == 0);
	CHECK(queue.Advance(1600 + kExitMs, settings).notice == nullptr && !queue.Busy());
}

void TestLayout() {
	struct Screen {
		float w, h;
	};
	const Screen screens[] = {{1280, 720},  {1920, 1080}, {2560, 1440}, {3840, 2160},
	                          {2560, 1080}, {3440, 1440}, {5120, 1440}, {640, 360}};
	for (const Screen& screen: screens) {
		const Rect area {0, 0, screen.w, screen.h};
		for (const auto& choice: kPositions) {
			for (const int size: kSizes) {
				for (const float text: {0.0f, 180.0f, 5000.0f}) {
					const Layout l = ComputeLayout(area, size, choice.value, text);
					CHECK(l.card.x0 >= area.x0 && l.card.y0 >= area.y0 && l.card.x1 <= area.x1 + 0.01f &&
					      l.card.y1 <= area.y1 + 0.01f);
					CHECK(std::abs(l.icon.Width() - l.icon.Height()) < 0.01f);
					CHECK(l.icon.x1 < l.text_x && l.text_x < l.text_right && l.text_right < l.card.x1);
					const bool top = IsTop(choice.value);
					CHECK(top ? l.card.y0 < screen.h * 0.5f : l.card.y1 > screen.h * 0.5f);
				}
			}
		}
	}
	const Layout normal = ComputeLayout({0, 0, 1920, 1080}, 100, Position::kTopRight, 200);
	const Layout wide   = ComputeLayout({0, 0, 5120, 1080}, 100, Position::kTopRight, 200);
	CHECK(std::abs(normal.card.Width() - wide.card.Width()) < 0.01f);
	const Layout big = ComputeLayout({0, 0, 1920, 1080}, 150, Position::kTopRight, 200);
	CHECK(std::abs(big.card.Height() / normal.card.Height() - 1.5f) < 0.01f);
	const Layout uhd = ComputeLayout({0, 0, 3840, 2160}, 100, Position::kTopRight, 200);
	CHECK(std::abs(uhd.card.Height() / normal.card.Height() - 2.0f) < 0.01f);
	// The frame counter in the same corner pushes the card below it.
	const Rect   fps {1700, 12, 1908, 120};
	const Layout below = ComputeLayout({0, 0, 1920, 1080}, 100, Position::kTopRight, 200, {fps});
	CHECK(!below.card.Overlaps(fps) && below.card.y0 >= fps.y1);
	const Layout elsewhere = ComputeLayout({0, 0, 1920, 1080}, 100, Position::kBottomLeft, 200, {fps});
	CHECK(!elsewhere.card.Overlaps(fps));
}

void TestText() {
	const auto bytes = [](const std::string& text) { return float(text.size()); };
	CHECK(FitText("Short", 10.0f, bytes) == "Short");
	const std::string fitted = FitText("A very long trophy name", 10.0f, bytes);
	CHECK(fitted.size() <= 10 && fitted.substr(fitted.size() - 3) == "\xE2\x80\xA6");
	CHECK((DecodeUtf8("A\xC3\xA9\xE2\x82\xAC") == std::vector<char32_t> {U'A', 0xE9, 0x20AC}));
	CHECK((DecodeUtf8("\xFFok") == std::vector<char32_t> {0xFFFD, U'o', U'k'}));
	Notice notice = Real(12);
	notice.name   = "\xE3\x83\x88\xE3\x83\xAD"; // Japanese
	CHECK(DrawableName(notice, [](char32_t cp) { return cp < 0x250; }) == "Trophy 12");
	notice.name.clear();
	CHECK(DisplayName(notice) == "Trophy 12");
	CHECK(GradeOf(1) == Grade::kPlatinum && GradeOf(4) == Grade::kBronze && GradeOf(0) == Grade::kUnknown &&
	      GradeOf(9) == Grade::kUnknown);
	CHECK(std::string(GradeLabel(Grade::kUnknown)).empty() && std::string(GradeLabel(Grade::kSilver)) == "Silver");
}

void TestChime() {
	const auto samples = SynthesizeChime();
	CHECK(samples.size() > std::size_t(kChimeRate) && samples.size() < std::size_t(kChimeRate) * 3);
	float peak = 0.0f;
	for (const float s: samples) {
		peak = std::max(peak, std::abs(s));
	}
	CHECK(peak > 0.1f && peak <= 1.0f && std::abs(samples.back()) < 1e-3f);
}

#ifndef ASTRO_STANDALONE
void TestAbi() {
	CHECK(sizeof(KytyGpuTrophyUnlock) == 24 && offsetof(KytyGpuTrophyUnlock, tick) == 16);
	CHECK(offsetof(KytyGpuHostCallbacks, trophy_package_path) ==
	      offsetof(KytyGpuHostCallbacks, fetch_trophy_unlock) + sizeof(void*));
	CHECK(sizeof(KytyGpuHostCallbacks) == 120 && KYTY_GPU_ABI_VERSION == ((1u << 16u) | 6u));
	CHECK(KYTY_GPU_HOST_CALLBACKS_SIZE_1_3 < offsetof(KytyGpuHostCallbacks, fetch_trophy_unlock));
}
#endif

} // namespace

int main() {
	TestSettings();
	TestTimeline();
	TestFrameRateIndependence();
	TestQueue();
	TestDisabling();
	TestLayout();
	TestText();
	TestChime();
#ifndef ASTRO_STANDALONE
	TestAbi();
#endif
	std::printf("AstroTrophyNoticeTests: %d checks passed\n", g_checks);
	return 0;
}
