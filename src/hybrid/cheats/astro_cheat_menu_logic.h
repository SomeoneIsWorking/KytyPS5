// What the F10 menu does with input, and where it sits. Logic only: the menu code feeds it SDL
// events and draws what it decides, and the headless tests drive it directly.
#pragma once

#include "astro_cheats.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

namespace astro::cheats::menu {

inline constexpr size_t kRowCount = kCheatCount;

constexpr bool RowUsable(size_t row, uint32_t supported) {
    return row < kRowCount && (supported & Bit(CheatAtRow(row))) != 0;
}

constexpr int FirstUsableRow(uint32_t supported) {
    for (size_t row = 0; row < kRowCount; ++row) {
        if (RowUsable(row, supported)) return static_cast<int>(row);
    }
    return -1;
}

// The selected row of the list. Only a controller or keyboard step scrolls it into view.
struct MenuList {
    int selected = -1;
    bool reveal = true;

    void Open(uint32_t supported) {
        selected = FirstUsableRow(supported);
        reveal = true;
    }

    void Clamp(uint32_t supported) {
        if (selected < 0 || selected >= static_cast<int>(kRowCount) ||
            !RowUsable(static_cast<size_t>(selected), supported)) {
            selected = FirstUsableRow(supported);
        }
    }

    void Step(int step, uint32_t supported) {
        Clamp(supported);
        if (selected < 0) return;
        const int count = static_cast<int>(kRowCount);
        const int direction = step < 0 ? -1 : 1;
        for (int offset = 1; offset <= count; ++offset) {
            const int row = (selected + direction * offset + count) % count;
            if (RowUsable(static_cast<size_t>(row), supported)) {
                selected = row;
                break;
            }
        }
        reveal = true;
    }

    void Hover(int row, uint32_t supported) {
        if (row >= 0 && row < static_cast<int>(kRowCount) && RowUsable(static_cast<size_t>(row), supported)) {
            selected = row;
        }
    }
};

enum class PromptStyle : uint8_t { Auto, PlayStation, Xbox, Switch, Generic, Keyboard };

constexpr PromptStyle ParsePreferredStyle(std::string_view prefer) {
    if (prefer == "ps" || prefer == "ps5") return PromptStyle::PlayStation;
    if (prefer == "xbox") return PromptStyle::Xbox;
    if (prefer == "switch") return PromptStyle::Switch;
    if (prefer == "generic") return PromptStyle::Generic;
    return PromptStyle::Auto;
}

constexpr bool IsPadStyle(PromptStyle style) {
    return style != PromptStyle::Auto && style != PromptStyle::Keyboard;
}

constexpr PromptStyle ResolvePromptStyle(PromptStyle active_pad, PromptStyle preferred) {
    if (IsPadStyle(active_pad)) return active_pad;
    if (preferred != PromptStyle::Auto) return preferred;
    return PromptStyle::Keyboard;
}

constexpr const char* PromptStyleName(PromptStyle style) {
    switch (style) {
    case PromptStyle::PlayStation: return "PlayStation";
    case PromptStyle::Xbox: return "Xbox";
    case PromptStyle::Switch: return "Switch";
    case PromptStyle::Generic: return "Generic";
    case PromptStyle::Keyboard: return "Keyboard";
    default: return "Auto";
    }
}

// The printed label of a face button, as SDL_GetGamepadButtonLabel reports it.
enum class FaceLabel : uint8_t { Unknown, A, B, X, Y, Cross, Circle };

// The labels on the physical SDL_GAMEPAD_BUTTON_SOUTH (confirm) and EAST (close) buttons.
struct PromptButtons {
    FaceLabel confirm = FaceLabel::Unknown;
    FaceLabel close = FaceLabel::Unknown;

    constexpr bool Known() const { return confirm != FaceLabel::Unknown && close != FaceLabel::Unknown; }
};

// SDL's default face style for each family: Nintendo pads print B on SOUTH and A on EAST.
constexpr PromptButtons FamilyButtons(PromptStyle style) {
    switch (style) {
    case PromptStyle::PlayStation: return {FaceLabel::Cross, FaceLabel::Circle};
    case PromptStyle::Switch: return {FaceLabel::B, FaceLabel::A};
    case PromptStyle::Xbox:
    case PromptStyle::Generic: return {FaceLabel::A, FaceLabel::B};
    default: return {};
    }
}

// The active pad's own labels win; an explicit Preferred Controller covers the keyboard player.
// Unknown buttons mean keyboard prompts.
constexpr PromptButtons ResolvePromptButtons(PromptStyle active_pad, PromptButtons device, PromptStyle preferred) {
    if (IsPadStyle(active_pad)) return device.Known() ? device : FamilyButtons(active_pad);
    return FamilyButtons(ResolvePromptStyle(active_pad, preferred));
}

constexpr const char* FaceLabelText(FaceLabel label, bool ps_symbols) {
    switch (label) {
    case FaceLabel::A: return "A";
    case FaceLabel::B: return "B";
    case FaceLabel::X: return "X";
    case FaceLabel::Y: return "Y";
    case FaceLabel::Cross: return ps_symbols ? "\xC3\x97" : "Cross";
    case FaceLabel::Circle: return ps_symbols ? "\xE2\x97\x8B" : "Circle";
    default: return "?";
    }
}

inline constexpr size_t kPromptLineSize = 64;

inline std::array<char, kPromptLineSize> PromptActionLine(PromptButtons buttons, bool ps_symbols) {
    std::array<char, kPromptLineSize> line{};
    if (!buttons.Known()) {
        std::snprintf(line.data(), line.size(), "Enter confirm   Esc / F10 close");
    } else {
        std::snprintf(line.data(), line.size(), "%s confirm   %s / F10 close", FaceLabelText(buttons.confirm, ps_symbols),
                      FaceLabelText(buttons.close, ps_symbols));
    }
    return line;
}

enum class Command : uint8_t { None, Up, Down, Left, Right, Confirm, Close };
enum class Input : uint8_t { Up, Down, Left, Right, Confirm, Close };
inline constexpr size_t kInputCount = 6;

constexpr Command CommandOf(Input input) {
    switch (input) {
    case Input::Up: return Command::Up;
    case Input::Down: return Command::Down;
    case Input::Left: return Command::Left;
    case Input::Right: return Command::Right;
    case Input::Confirm: return Command::Confirm;
    case Input::Close: return Command::Close;
    }
    return Command::None;
}

inline constexpr float kStickPress = 0.55f;
inline constexpr float kStickRelease = 0.35f;
inline constexpr double kSelectRepeatDelay = 0.45;
inline constexpr double kSelectRepeatInterval = 0.14;
inline constexpr double kChangeRepeatDelay = 0.60;
inline constexpr double kChangeRepeatInterval = 0.25;

// Buttons, keys and the left stick become presses; a held direction repeats slowly (a value change
// slower than a row change), and one physical press is exactly one command.
class NavInput {
public:
    void Press(Input input, bool from_stick, double now) {
        Source& source = from_stick ? stick_[Index(input)] : button_[Index(input)];
        if (source.held) return;
        const bool was_held = Held(input);
        source.held = true;
        if (!was_held) Begin(input, now);
    }

    void Release(Input input, bool from_stick) {
        (from_stick ? stick_[Index(input)] : button_[Index(input)]).held = false;
        if (!Held(input)) state_[Index(input)].down = false;
    }

    // The left stick as four digital directions with a press and a release threshold, so a stick
    // resting near the edge does not chatter. y is positive downwards, as SDL reports it.
    void Stick(float x, float y, double now) {
        StickAxis(Input::Left, Input::Right, x, now);
        StickAxis(Input::Up, Input::Down, y, now);
    }

    // Commands due at `now`: new presses first, then repeats.
    size_t Poll(double now, std::array<Command, 8>* out) {
        size_t count = 0;
        for (size_t i = 0; i < kInputCount && count < out->size(); ++i) {
            State& state = state_[i];
            if (state.pending) {
                state.pending = false;
                (*out)[count++] = CommandOf(static_cast<Input>(i));
            } else if (state.down && state.repeats && now >= state.next) {
                state.next = now + state.interval;
                (*out)[count++] = CommandOf(static_cast<Input>(i));
            }
        }
        return count;
    }

    bool AnyHeld() const {
        for (size_t i = 0; i < kInputCount; ++i) {
            if (button_[i].held || stick_[i].held) return true;
        }
        return false;
    }

    void Clear() { *this = NavInput{}; }

private:
    struct Source {
        bool held = false;
    };
    struct State {
        bool down = false;
        bool pending = false;
        bool repeats = false;
        double next = 0.0;
        double interval = 0.0;
    };

    static constexpr size_t Index(Input input) { return static_cast<size_t>(input); }

    bool Held(Input input) const { return button_[Index(input)].held || stick_[Index(input)].held; }

    void Begin(Input input, double now) {
        State& state = state_[Index(input)];
        state.down = true;
        state.pending = true;
        const bool change = input == Input::Left || input == Input::Right;
        state.repeats = change || input == Input::Up || input == Input::Down;
        state.next = now + (change ? kChangeRepeatDelay : kSelectRepeatDelay);
        state.interval = change ? kChangeRepeatInterval : kSelectRepeatInterval;
    }

    void StickAxis(Input negative, Input positive, float value, double now) {
        const bool negative_held = stick_[Index(negative)].held;
        const bool positive_held = stick_[Index(positive)].held;
        const float threshold_negative = negative_held ? kStickRelease : kStickPress;
        const float threshold_positive = positive_held ? kStickRelease : kStickPress;
        const bool want_negative = value <= -threshold_negative;
        const bool want_positive = value >= threshold_positive;
        if (want_negative && !negative_held) Press(negative, true, now);
        if (!want_negative && negative_held) Release(negative, true);
        if (want_positive && !positive_held) Press(positive, true, now);
        if (!want_positive && positive_held) Release(positive, true);
    }

    std::array<Source, kInputCount> button_{};
    std::array<Source, kInputCount> stick_{};
    std::array<State, kInputCount> state_{};
};

// Physical inputs the menu swallowed and has not seen released. The game gets its input back only
// after they are, so the press that closed the menu never also reaches it.
class HeldInputs {
public:
    void PadButton(uint32_t pad, int button, bool down) { Flag(pad_buttons_, Key(pad, button), down); }
    void KeyboardKey(int scancode, bool down) { Flag(keys_, static_cast<uint64_t>(scancode), down); }
    void MouseButton(int button, bool down) { Flag(mouse_, static_cast<uint64_t>(button), down); }
    void PadAxis(uint32_t pad, int axis, float value) {
        Flag(axes_, Key(pad, axis), std::fabs(value) >= kStickRelease);
    }

    bool Any() const {
        return !pad_buttons_.empty() || !keys_.empty() || !mouse_.empty() || !axes_.empty();
    }

    void ForgetPad(uint32_t pad) {
        const auto drop = [pad](std::vector<uint64_t>& list) {
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [pad](uint64_t value) { return (value >> 32) == pad; }),
                       list.end());
        };
        drop(pad_buttons_);
        drop(axes_);
    }

    void Clear() {
        pad_buttons_.clear();
        keys_.clear();
        mouse_.clear();
        axes_.clear();
    }

private:
    static uint64_t Key(uint32_t pad, int code) {
        return (static_cast<uint64_t>(pad) << 32) | static_cast<uint32_t>(code);
    }

    static void Flag(std::vector<uint64_t>& list, uint64_t key, bool down) {
        const auto found = std::find(list.begin(), list.end(), key);
        if (down && found == list.end()) list.push_back(key);
        if (!down && found != list.end()) list.erase(found);
    }

    std::vector<uint64_t> pad_buttons_;
    std::vector<uint64_t> keys_;
    std::vector<uint64_t> mouse_;
    std::vector<uint64_t> axes_;
};

inline constexpr double kReleaseTimeoutSeconds = 1.0;

constexpr bool InputReleased(bool anything_held, double waited_seconds) {
    return !anything_held || waited_seconds >= kReleaseTimeoutSeconds;
}

enum class MenuState : uint8_t { Closed, Open, Closing };

// Closed -> Open (F10) -> Closing (B, Escape, F10) -> Closed once everything pressed is released.
// A lost window focus closes at once: nothing is known to be held any more.
class Lifecycle {
public:
    MenuState state() const { return state_; }
    bool Visible() const { return state_ == MenuState::Open; }
    bool Captures() const { return state_ != MenuState::Closed; }

    bool Open() {
        if (state_ != MenuState::Closed) return false;
        state_ = MenuState::Open;
        return true;
    }

    bool RequestClose() {
        if (state_ != MenuState::Open) return false;
        state_ = MenuState::Closing;
        since_ = -1.0;
        return true;
    }

    bool Toggle() { return state_ == MenuState::Closed ? Open() : RequestClose(); }

    // Once per frame while closing. True on the step that gives the game its input back.
    bool Step(bool anything_held, double now) {
        if (state_ != MenuState::Closing) return false;
        if (since_ < 0.0) since_ = now;
        if (!InputReleased(anything_held, now - since_)) return false;
        state_ = MenuState::Closed;
        return true;
    }

    bool ForceClose() {
        if (state_ == MenuState::Closed) return false;
        state_ = MenuState::Closed;
        return true;
    }

private:
    MenuState state_ = MenuState::Closed;
    double since_ = -1.0;
};

// Placement below the performance overlay, which sits at the top right of the swapchain with its
// own margin. `performance_bottom` is that overlay's real bottom edge, 0 when it is not drawn.
struct Layout {
    float scale;
    float margin;
    float gap;
    float x;
    float top;
    float width;
    float max_height;
};

inline constexpr float kMenuWidth = 340.0f;
inline constexpr float kMenuMinHeight = 120.0f;

constexpr float DisplayScale(float display_width, float display_height) {
    const float fit = std::min(display_width / 1920.0f, display_height / 1080.0f);
    return fit < 0.75f ? 0.75f : (fit > 1.5f ? 1.5f : fit);
}

constexpr Layout ComputeLayout(float display_width, float display_height, float performance_bottom) {
    const float scale = DisplayScale(display_width, display_height);
    const float margin = 12.0f * scale;
    const float gap = 6.0f * scale;
    const float min_height = kMenuMinHeight * scale;
    float top = performance_bottom > 0.0f ? performance_bottom + gap : margin;
    const float lowest_top = display_height - margin - min_height;
    if (top > lowest_top) top = lowest_top > margin ? lowest_top : margin;
    float width = kMenuWidth * scale;
    const float room = display_width - 2.0f * margin;
    if (width > room) width = room > 1.0f ? room : 1.0f;
    float max_height = display_height - top - margin;
    if (max_height < min_height) max_height = min_height;
    return {scale, margin, gap, display_width - margin - width, top, width, max_height};
}

constexpr float ScrollToShowRow(float row_top, float row_bottom, float view_top, float view_bottom) {
    if (row_top < view_top) return row_top - view_top;
    if (row_bottom > view_bottom) return row_bottom - view_bottom;
    return 0.0f;
}

} // namespace astro::cheats::menu
