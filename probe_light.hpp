#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace sotr {
// The game adds all indirect light in one compute pass, in two variants. The second one has a
// texture more, at binding 13, that tells inside and outside apart.
constexpr uint64_t applyPass = 0x742ff8bb186eb2c7, flaggedApplyPass = 0x5246472903b08b15;
// Bindings that the changed pass uses in set 1.
constexpr uint32_t bounceBinding = 24, leavingBinding = 25, mirrorBinding = 27;

// The pass with traced light and reflections in place of the light probes. It also writes the matt
// part of the result to an image. Empty if this is not exactly the module it was made for.
// Bounce: added light, and in alpha the share of the probe light that stays. A negative share also
// keeps the game's own occlusion. Mirror: the same for reflections.
std::vector<uint32_t> traceIndirectLight(std::span<const uint32_t> code, uint64_t hash);
} // namespace sotr
