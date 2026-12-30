#pragma once

namespace sotr {
// Every fixed address below and in the menu, latency and engine code belongs to one build.
// Change only data and method tables, never the game's instructions: with two changed bytes in there it drew its frames
// small on black after 11 minutes and crashed after 15.
bool knownGame();
// Set the engine's own hidden switches for speed. Never changes the picture; undone by false.
void tuneEngine(bool on);
}
