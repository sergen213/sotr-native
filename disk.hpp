#pragma once

namespace sotr {
// Linux lets an NVMe disk sleep deeply after two idle seconds, and the next read then takes 33 ms.
// The game streams on demand, sometimes while the other threads wait: a 47 ms frame among 14 ms ones.
// One small read per second keeps the game's disk out of that state.
void keepDiskAwake(bool on);
} // namespace sotr
