// The F10 cheat menu. It reuses the ImGui context and Vulkan backend that already draw the
// performance and system overlays; it never creates a second renderer.
#pragma once

union SDL_Event;

namespace astro::cheats::menu {

// The panel is on screen.
bool Visible();
// The panel is on screen or just closing: input still belongs to the menu and the game gets none.
bool Captures();
void Toggle();
// Closes at once, e.g. when the window loses focus.
void ForceClose(const char* reason);
// Draws below the performance overlay, whose real bottom edge is `performance_bottom` (0: not drawn).
void Draw(float performance_bottom);
// Returns true when the event belongs to the menu and must not reach the game.
bool ProcessEvent(const SDL_Event& event);
// Applies the queued input on the render thread, before ImGui::NewFrame.
void DrainInput();

} // namespace astro::cheats::menu
