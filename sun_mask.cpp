#include "sun_mask.hpp"
#include <spirv/unified1/spirv.h>

namespace sotr {
namespace {
constexpr uint32_t word(uint32_t count, uint32_t op) { return count << SpvWordCountShift | op; }
// Positions and ids in this exact module.
constexpr size_t weightStore = 12160, blockEnd = 16653;
constexpr uint32_t weight = 2207, weightBits = 2208, weightTarget = 2209, merge = 2092, boolType = 49, zero = 83;
} // namespace

// The shader filters the next cascade with 32 more taps and then mixes the two results.
// The mix weight is exactly zero except in the border of a cascade, which is a few percent
// of the screen. Enter the second filter only where the weight can change the result.
std::vector<uint32_t> skipUnusedCascade(std::span<const uint32_t> code) {
    if (code.size() <= blockEnd + 4 || code[0] != SpvMagicNumber || code[weightStore] != word(3, SpvOpStore) ||
        code[weightStore + 1] != weightTarget || code[weightStore + 2] != weightBits ||
        code[blockEnd] != word(2, SpvOpBranch) || code[blockEnd + 1] != merge ||
        code[blockEnd + 2] != word(2, SpvOpLabel) || code[blockEnd + 3] != merge) return {};
    const uint32_t used = code[3], filter = used + 1, done = used + 2;
    std::vector<uint32_t> result;
    result.reserve(code.size() + 18);
    const auto append = [&](size_t from, size_t to) { result.insert(result.end(), code.begin() + from, code.begin() + to); };
    append(0, weightStore + 3);
    result[3] = used + 3;
    // Unordered: a NaN weight takes the original path.
    result.insert(result.end(), {word(5, SpvOpFUnordNotEqual), boolType, used, weight, zero,
                                 word(3, SpvOpSelectionMerge), done, SpvSelectionControlMaskNone,
                                 word(4, SpvOpBranchConditional), used, filter, done,
                                 word(2, SpvOpLabel), filter});
    append(weightStore + 3, blockEnd);
    result.insert(result.end(), {word(2, SpvOpBranch), done, word(2, SpvOpLabel), done});
    append(blockEnd, code.size());
    return result;
}
} // namespace sotr
