#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FULLSCREEN_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FULLSCREEN_H_

#include <mutex>
#include <optional>

namespace Libs::Graphics {

// Whether the game's window fills the screen. The player's keys, a request of another thread and the
// desktop all change it here; the listener hears of each change that Request did not ask for.
class Fullscreen {
public:
	// Asks the window to change, from any thread; the window answers with Changed.
	using Apply    = void (*)(bool fullscreen);
	using Listener = void (*)(bool fullscreen);

	// The window's thread. `fullscreen` is what the window is now.
	static void Attach(Apply apply, bool fullscreen);
	static void Detach();
	static void Toggle();
	static void Changed(bool fullscreen);

	// Any thread, also before there is a window.
	static void Request(bool fullscreen);
	static void Listen(Listener listener);

private:
	struct Change {
		bool fullscreen;
		bool requested; // by Request, so the listener knows
	};
	struct State {
		std::mutex            mutex;
		Apply                 apply      = nullptr;
		Listener              listener   = nullptr;
		bool                  fullscreen = false;
		std::optional<Change> pending; // until the window has followed

		[[nodiscard]] bool Next() const { return pending ? pending->fullscreen : fullscreen; }
	};
	static void Ask(Change change, std::unique_lock<std::mutex> lock);
	// Ready before any constructor runs: the game's side may ask first.
	static constinit State s_state;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FULLSCREEN_H_
