#include "graphics/presentation/window/fullscreen.h"

#include <utility>

namespace Libs::Graphics {

constinit Fullscreen::State Fullscreen::s_state {};

void Fullscreen::Ask(Change change, std::unique_lock<std::mutex> lock) {
	s_state.pending  = change;
	const auto apply = s_state.apply;
	lock.unlock();
	if (apply != nullptr) {
		apply(change.fullscreen);
	}
}

void Fullscreen::Attach(Apply apply, bool fullscreen) {
	std::unique_lock lock(s_state.mutex);
	s_state.apply      = apply;
	s_state.fullscreen = fullscreen;
	const auto pending = std::exchange(s_state.pending, std::nullopt);
	if (pending && pending->fullscreen != fullscreen) {
		Ask(*pending, std::move(lock));
	}
}

void Fullscreen::Detach() {
	std::lock_guard lock(s_state.mutex);
	s_state.apply = nullptr;
}

void Fullscreen::Toggle() {
	std::unique_lock lock(s_state.mutex);
	const bool       next = !s_state.Next();
	Ask({.fullscreen = next, .requested = false}, std::move(lock));
}

void Fullscreen::Request(bool fullscreen) {
	std::unique_lock lock(s_state.mutex);
	if (s_state.apply == nullptr || s_state.Next() != fullscreen) {
		Ask({.fullscreen = fullscreen, .requested = true}, std::move(lock));
	}
}

void Fullscreen::Changed(bool fullscreen) {
	std::unique_lock lock(s_state.mutex);
	s_state.fullscreen = fullscreen;
	if (s_state.pending && s_state.pending->fullscreen != fullscreen) {
		return; // an older change that arrives before the pending one
	}
	const auto change   = std::exchange(s_state.pending, std::nullopt);
	const auto listener = s_state.listener;
	lock.unlock();
	if (listener != nullptr && !(change && change->requested)) {
		listener(fullscreen);
	}
}

void Fullscreen::Listen(Listener listener) {
	std::lock_guard lock(s_state.mutex);
	s_state.listener = listener;
}

} // namespace Libs::Graphics
