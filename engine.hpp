#pragma once

namespace sotr {
// Every fixed address below and in the menu, latency and engine code belongs to one build.
bool knownGame();
// Set the engine's own hidden switches for speed. Never changes the picture; undone by false.
void tuneEngine(bool on);
// Let the game render down to a tenth of the pixels instead of a fifth, as XeSS can. It checks its display settings
// before it makes a swapchain, so call this as early as possible.
void allowSmallScales();
}
