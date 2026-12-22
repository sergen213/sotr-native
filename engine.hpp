#pragma once

namespace sotr {
// Every fixed address below and in the menu, latency and engine code belongs to one build.
bool knownGame();
// Set the engine's own hidden switches for speed. Never changes the picture; undone by false.
void tuneEngine(bool on);
}
