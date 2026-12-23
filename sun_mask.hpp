#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace sotr {
// The game's sun filter (SPIR-V hash 0xa70a04b00438d141) with one test added, or
// empty when the words are not the expected ones.
std::vector<uint32_t> skipUnusedCascade(std::span<const uint32_t> code);
} // namespace sotr
