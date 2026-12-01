#include "hybrid/cheats/astroCheatMenu.h"

#include "hybrid/cheats/astro_cheat_menu_logic.h"
#include "hybrid/cheats/astroCheatRuntime.h"
#include "imgui.h"
#include "libs/controller.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <vector>

namespace astro::cheats::menu {
namespace {

struct RawEvent {
    enum class Kind : uint8_t { Key, PadButton, PadAxis, MouseMove, MouseButton, MouseWheel };
    Kind kind = Kind::Key;
    bool down = false;
    int code = 0;
    uint32_t pad = 0;
    float x = 0.0f;
    float y = 0.0f;
    int window_width = 0;
    int window_height = 0;
};

constexpr size_t kMaxQueuedEvents = 256;
constexpr float kAxisMax = 32767.0f;

std::mutex g_mutex;
Lifecycle g_life;
HeldInputs g_held;
std::vector<RawEvent> g_events;
uint64_t g_generation = 0;
std::atomic<uint8_t> g_state{static_cast<uint8_t>(MenuState::Closed)};

NavInput g_nav;
MenuList g_list;
uint64_t g_seen_generation = 0;
float g_stick_x = 0.0f;
float g_stick_y = 0.0f;
bool g_cursor_drawn = false;
constexpr int kNoPadSeen = -9999;
int g_prompt_pad_id = kNoPadSeen;
bool g_prompt_ps_symbols = false;
std::array<char, kPromptLineSize> g_prompt_line{};

PromptStyle PadStyleForId(int id) {
    if (id == -1 || id == Libs::Controller::HOST_INPUT_CONTROLLER_ID) return PromptStyle::Keyboard;
    switch (SDL_GetGamepadTypeForID(static_cast<SDL_JoystickID>(id))) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return PromptStyle::PlayStation;
    case SDL_GAMEPAD_TYPE_XBOX360:
    case SDL_GAMEPAD_TYPE_XBOXONE: return PromptStyle::Xbox;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return PromptStyle::Switch;
    default: return PromptStyle::Generic;
    }
}

FaceLabel FaceOf(SDL_GamepadButtonLabel label) {
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return FaceLabel::A;
    case SDL_GAMEPAD_BUTTON_LABEL_B: return FaceLabel::B;
    case SDL_GAMEPAD_BUTTON_LABEL_X: return FaceLabel::X;
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return FaceLabel::Y;
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return FaceLabel::Cross;
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return FaceLabel::Circle;
    default: return FaceLabel::Unknown;
    }
}

// The labels follow the pad's own mapping (its face style), not only its family.
PromptButtons DeviceButtons(int id) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(id));
    if (pad == nullptr) return {};
    return {FaceOf(SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_SOUTH)),
            FaceOf(SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_EAST))};
}

// SDL takes the joystick lock, which a Switch pad can hold for a long time; it is only asked again
// when the active pad changes.
const char* PromptLine(bool ps_symbols) {
    const int active_id = Libs::Controller::GetActiveControllerId();
    if (active_id == g_prompt_pad_id && ps_symbols == g_prompt_ps_symbols) return g_prompt_line.data();
    g_prompt_pad_id = active_id;
    g_prompt_ps_symbols = ps_symbols;
    const char* prefer = std::getenv("ASTROHYBRID_PAD_PREFER");
    const PromptStyle pad = PadStyleForId(active_id);
    const PromptButtons device = IsPadStyle(pad) ? DeviceButtons(active_id) : PromptButtons{};
    const PromptButtons buttons =
        ResolvePromptButtons(pad, device, prefer != nullptr ? ParsePreferredStyle(prefer) : PromptStyle::Auto);
    g_prompt_line = PromptActionLine(buttons, ps_symbols);
    return g_prompt_line.data();
}

double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void PublishState() {
    g_state.store(static_cast<uint8_t>(g_life.state()), std::memory_order_release);
}

Uint32 WakeEventType() {
    static const Uint32 type = SDL_RegisterEvents(1);
    return type;
}

// The window loop sleeps until the next event; this makes it notice a capture change now.
void WakeWindowLoop() {
    const Uint32 type = WakeEventType();
    if (type == static_cast<Uint32>(-1)) return;
    SDL_Event wake{};
    wake.type = type;
    SDL_PushEvent(&wake);
}

bool KeyInput(SDL_Keycode key, Input* out) {
    switch (key) {
    case SDLK_UP: *out = Input::Up; return true;
    case SDLK_DOWN: *out = Input::Down; return true;
    case SDLK_LEFT: *out = Input::Left; return true;
    case SDLK_RIGHT: *out = Input::Right; return true;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE: *out = Input::Confirm; return true;
    case SDLK_ESCAPE: *out = Input::Close; return true;
    default: return false;
    }
}

bool PadInput(int button, Input* out) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: *out = Input::Up; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: *out = Input::Down; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: *out = Input::Left; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: *out = Input::Right; return true;
    case SDL_GAMEPAD_BUTTON_SOUTH: *out = Input::Confirm; return true;
    case SDL_GAMEPAD_BUTTON_EAST: *out = Input::Close; return true;
    default: return false;
    }
}

void Queue(const RawEvent& event) {
    std::lock_guard lock(g_mutex);
    if (g_events.size() < kMaxQueuedEvents) g_events.push_back(event);
}

RawEvent WithWindow(RawEvent event, const SDL_Event& source) {
    if (SDL_Window* window = SDL_GetWindowFromEvent(&source); window != nullptr) {
        SDL_GetWindowSize(window, &event.window_width, &event.window_height);
    }
    return event;
}

void RequestCloseLocked(const char* reason) {
    if (!g_life.RequestClose()) return;
    PublishState();
}

void ToggleFromKey() {
    std::lock_guard lock(g_mutex);
    if (g_life.state() == MenuState::Closed) {
        g_life.Open();
        g_held.Clear();
        g_events.clear();
        ++g_generation;
        PublishState();
    } else {
        RequestCloseLocked("F10");
    }
}

ImVec2 ToDisplay(const RawEvent& event, const ImGuiIO& io) {
    if (event.window_width <= 0 || event.window_height <= 0 || io.DisplaySize.x <= 0.0f ||
        io.DisplaySize.y <= 0.0f) {
        return {event.x, event.y};
    }
    return {event.x * io.DisplaySize.x / static_cast<float>(event.window_width),
            event.y * io.DisplaySize.y / static_cast<float>(event.window_height)};
}

void Apply(const RawEvent& event, ImGuiIO& io, double now) {
    switch (event.kind) {
    case RawEvent::Kind::Key: {
        Input input;
        if (KeyInput(static_cast<SDL_Keycode>(event.code), &input)) {
            if (event.down) g_nav.Press(input, false, now);
            else g_nav.Release(input, false);
        }
        break;
    }
    case RawEvent::Kind::PadButton: {
        Input input;
        if (PadInput(event.code, &input)) {
            if (event.down) g_nav.Press(input, false, now);
            else g_nav.Release(input, false);
        }
        break;
    }
    case RawEvent::Kind::PadAxis:
        if (event.code == SDL_GAMEPAD_AXIS_LEFTX) g_stick_x = event.x;
        if (event.code == SDL_GAMEPAD_AXIS_LEFTY) g_stick_y = event.x;
        g_nav.Stick(g_stick_x, g_stick_y, now);
        break;
    case RawEvent::Kind::MouseMove: {
        const ImVec2 position = ToDisplay(event, io);
        io.AddMousePosEvent(position.x, position.y);
        break;
    }
    case RawEvent::Kind::MouseButton: {
        const ImVec2 position = ToDisplay(event, io);
        io.AddMousePosEvent(position.x, position.y);
        int button = -1;
        if (event.code == SDL_BUTTON_LEFT) button = 0;
        if (event.code == SDL_BUTTON_RIGHT) button = 1;
        if (event.code == SDL_BUTTON_MIDDLE) button = 2;
        if (button >= 0) io.AddMouseButtonEvent(button, event.down);
        break;
    }
    case RawEvent::Kind::MouseWheel:
        io.AddMouseWheelEvent(event.x, event.y);
        break;
    }
}

void Run(Command command, uint32_t supported) {
    const bool valid_row = g_list.selected >= 0 && g_list.selected < static_cast<int>(kRowCount);
    switch (command) {
    case Command::Up: g_list.Step(-1, supported); break;
    case Command::Down: g_list.Step(1, supported); break;
    case Command::Left:
        if (valid_row) {
            const Cheat cheat = CheatAtRow(static_cast<size_t>(g_list.selected));
            if (runtime::Usable(cheat)) runtime::Change(cheat, -1);
        }
        break;
    case Command::Right:
        if (valid_row) {
            const Cheat cheat = CheatAtRow(static_cast<size_t>(g_list.selected));
            if (runtime::Usable(cheat)) runtime::Change(cheat, 1);
        }
        break;
    case Command::Confirm:
        if (valid_row) {
            const Cheat cheat = CheatAtRow(static_cast<size_t>(g_list.selected));
            if (runtime::Usable(cheat)) runtime::Change(cheat, 0);
        }
        break;
    case Command::Close: {
        std::lock_guard lock(g_mutex);
        RequestCloseLocked("controller-or-escape");
        break;
    }
    case Command::None: break;
    }
}

// Returns true when the row was clicked.
bool DrawRow(size_t row, bool selected, bool usable, float scale, const ImVec4& accent, const ImVec4& dim,
             bool* hovered) {
    const Cheat cheat = CheatAtRow(row);
    const float height = ImGui::GetFrameHeight() + 4.0f * scale;
    ImGui::PushID(static_cast<int>(row));
    const bool pressed = ImGui::Selectable("##row", false, usable ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled,
                                           ImVec2(0.0f, height));
    *hovered = usable && ImGui::IsItemHovered();
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (selected) {
        draw->AddRectFilled(min, max, ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, 0.38f)), 3.0f * scale);
        draw->AddRectFilled(min, ImVec2(min.x + 3.0f * scale, max.y), ImGui::GetColorU32(accent), 1.5f * scale);
    }
    const float pad = ImGui::GetFontSize() * 0.55f;
    const float y = min.y + (height - ImGui::GetFontSize()) * 0.5f;
    draw->AddText(ImVec2(min.x + pad, y), ImGui::GetColorU32(usable ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                  Info(cheat).label);
    char value[64] = {};
    bool lit = false;
    const char* text = runtime::ValueText(cheat);
    if (!usable) {
        std::snprintf(value, sizeof(value), "%s", text);
    } else {
        lit = !IsOff(cheat, runtime::MenuValue(cheat));
        if (selected) std::snprintf(value, sizeof(value), "<  %s  >", text);
        else std::snprintf(value, sizeof(value), "%s", text);
    }
    draw->AddText(ImVec2(max.x - pad - ImGui::CalcTextSize(value).x, y),
                  ImGui::GetColorU32(lit ? accent : dim), value);
    if (usable && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", Info(cheat).help);
    ImGui::PopID();
    return pressed;
}

} // namespace

bool Visible() {
    return g_state.load(std::memory_order_acquire) == static_cast<uint8_t>(MenuState::Open);
}

bool Captures() {
    return g_state.load(std::memory_order_acquire) != static_cast<uint8_t>(MenuState::Closed);
}

void Toggle() {
    ToggleFromKey();
}

void ForceClose(const char* reason) {
    std::lock_guard lock(g_mutex);
    if (!g_life.ForceClose()) return;
    g_held.Clear();
    g_events.clear();
    PublishState();
}

bool ProcessEvent(const SDL_Event& event) {
    if (event.type == WakeEventType()) return true;
    if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && event.key.key == SDLK_F10) {
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.repeat == 0) {
            ToggleFromKey();
        }
        return true;
    }
    if (!Captures()) return false;
    RawEvent raw;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (event.key.repeat != 0) return true;
        raw.kind = RawEvent::Kind::Key;
        raw.down = event.type == SDL_EVENT_KEY_DOWN;
        raw.code = static_cast<int>(event.key.key);
        {
            std::lock_guard lock(g_mutex);
            g_held.KeyboardKey(static_cast<int>(event.key.scancode), raw.down);
        }
        Queue(raw);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        raw.kind = RawEvent::Kind::PadButton;
        raw.down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        raw.code = event.gbutton.button;
        raw.pad = static_cast<uint32_t>(event.gbutton.which);
        if (raw.down) Libs::Controller::PadPressed(static_cast<int>(raw.pad));
        {
            std::lock_guard lock(g_mutex);
            g_held.PadButton(raw.pad, raw.code, raw.down);
        }
        Queue(raw);
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        const float value = static_cast<float>(event.gaxis.value) / kAxisMax;
        raw.kind = RawEvent::Kind::PadAxis;
        raw.code = event.gaxis.axis;
        raw.pad = static_cast<uint32_t>(event.gaxis.which);
        raw.x = value;
        {
            std::lock_guard lock(g_mutex);
            g_held.PadAxis(raw.pad, raw.code, value);
        }
        if (raw.code == SDL_GAMEPAD_AXIS_LEFTX || raw.code == SDL_GAMEPAD_AXIS_LEFTY) Queue(raw);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        raw.kind = RawEvent::Kind::MouseMove;
        raw.x = event.motion.x;
        raw.y = event.motion.y;
        Queue(WithWindow(raw, event));
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        raw.kind = RawEvent::Kind::MouseButton;
        raw.down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        raw.code = event.button.button;
        raw.x = event.button.x;
        raw.y = event.button.y;
        {
            std::lock_guard lock(g_mutex);
            g_held.MouseButton(raw.code, raw.down);
        }
        Queue(WithWindow(raw, event));
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        raw.kind = RawEvent::Kind::MouseWheel;
        raw.x = event.wheel.x;
        raw.y = event.wheel.y;
        Queue(raw);
        return true;
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
        return true;
    default:
        return false;
    }
}

void DrainInput() {
    if (ImGui::GetCurrentContext() == nullptr) return;
    ImGuiIO& io = ImGui::GetIO();
    std::vector<RawEvent> events;
    MenuState state;
    uint64_t generation;
    {
        std::lock_guard lock(g_mutex);
        events.swap(g_events);
        state = g_life.state();
        generation = g_generation;
    }
    const bool drawn = state == MenuState::Open;
    if (g_cursor_drawn != drawn) {
        g_cursor_drawn = drawn;
        io.MouseDrawCursor = drawn;
        io.ClearInputMouse();
    }
    if (state == MenuState::Closed) {
        if (g_seen_generation != generation) g_seen_generation = generation;
        g_nav.Clear();
        g_stick_x = g_stick_y = 0.0f;
        return;
    }
    const double now = Now();
    const uint32_t supported = runtime::SupportedMask();
    if (g_seen_generation != generation) {
        g_seen_generation = generation;
        g_nav.Clear();
        g_stick_x = g_stick_y = 0.0f;
        g_list.Open(supported);
        io.ClearInputKeys();
        io.ClearInputMouse();
    }
    for (const RawEvent& event : events) Apply(event, io, now);
    std::array<Command, 8> commands{};
    const size_t count = g_nav.Poll(now, &commands);
    if (state == MenuState::Open) {
        for (size_t i = 0; i < count; ++i) Run(commands[i], supported);
        return;
    }
    std::lock_guard lock(g_mutex);
    if (g_life.Step(g_held.Any(), now)) {
        g_held.Clear();
        g_events.clear();
        PublishState();
        WakeWindowLoop();
    }
}

void Draw(float performance_bottom) {
    if (!Visible() || ImGui::GetCurrentContext() == nullptr) return;
    ImGuiIO& io = ImGui::GetIO();
    const Layout layout = ComputeLayout(io.DisplaySize.x, io.DisplaySize.y, performance_bottom);
    const uint32_t supported = runtime::SupportedMask();
    g_list.Clamp(supported);

    const ImVec4 accent(0.35f, 0.62f, 1.0f, 1.0f);
    const ImVec4 dim(0.64f, 0.66f, 0.76f, 1.0f);
    const float scale = layout.scale;
    ImGui::SetNextWindowPos(ImVec2(layout.x, layout.top), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(layout.width, 0.0f), ImVec2(layout.width, layout.max_height));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::PushFont(nullptr, 16.0f * scale);
    ImGui::PushStyleColor(ImGuiCol_Border, accent);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 8.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 4.0f * scale));
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                       ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##astro_cheat_menu", nullptr, flags)) {
        ImGui::TextColored(accent, "%s", kMenuTitle);
        ImGui::SameLine();
        ImGui::TextDisabled("  %s", kMenuNote);
        ImGui::Separator();
        int hovered_row = -1;
        int clicked_row = -1;
        for (size_t row = 0; row < kRowCount; ++row) {
            const bool selected = static_cast<int>(row) == g_list.selected;
            bool hovered = false;
            if (DrawRow(row, selected, RowUsable(row, supported), scale, accent, dim, &hovered)) {
                clicked_row = static_cast<int>(row);
            }
            if (hovered) hovered_row = static_cast<int>(row);
            if (selected && g_list.reveal) {
                ImGui::SetScrollHereY(0.5f);
                g_list.reveal = false;
            }
        }
        if (hovered_row >= 0 && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) g_list.Hover(hovered_row, supported);
        if (clicked_row >= 0) {
            g_list.Hover(clicked_row, supported);
            Run(Command::Confirm, supported);
        }
        ImGui::Separator();
        ImFont* font = ImGui::GetFont();
        const bool ps_symbols = font != nullptr && font->IsGlyphInFont(0x00D7) && font->IsGlyphInFont(0x25CB);
        ImGui::TextColored(dim, "Up/Down select   Left/Right change");
        ImGui::TextColored(dim, "%s", PromptLine(ps_symbols));
        if (supported == 0) {
            ImGui::TextWrapped("The game parameter tree is not ready or this build is not supported. Cheats stay Off.");
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

} // namespace astro::cheats::menu
