// The cheat state shared by the F10 menu and the runtime readers. The saved values come from
// the launcher environment; F10 changes are session-only.
#pragma once

#include "astro_cheats.h"

#include <cstdint>

namespace astro::cheats::runtime {

void Initialize();
// Headless tests point the runtime at a synthetic image instead of the process executable.
void UseImageForTesting(uintptr_t base);
// Called by the guest's GPU submit NIDs; one submitting thread serializes every game access.
void GameThreadTick();
// Restores on the next game tick and stops the runtime.
void Shutdown();

bool Usable(Cheat cheat);
int MenuValue(Cheat cheat);
int Change(Cheat cheat, int direction);
void ResetAll();
uint32_t SupportedMask();
const char* ValueText(Cheat cheat);

bool CoinCounterFound();
uint32_t GameThread();
bool Stopped();

} // namespace astro::cheats::runtime
