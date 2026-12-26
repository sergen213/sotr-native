#include "probe_light.hpp"
#include <bit>
#include <initializer_list>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.h>
#include <utility>

namespace sotr {
namespace {
constexpr uint32_t word(uint32_t count, uint32_t op) { return count << SpvWordCountShift | op; }
// Ids that both modules share. The registers of the translated shader are global ivec4 variables.
constexpr uint32_t glsl = 1, voidType = 2, boolType = 59, uvec3 = 7, uvec2 = 15, intType = 30, floatType = 38, ivec3 = 48, vec3 = 104, ivec4 = 113,
                   pixelInput = 117, ivec2 = 122, vec4 = 139, sampledImage = 169, sampledPointer = 170;
constexpr uint32_t r0 = 115, r1 = 135, r5 = 374, r6 = 404, r7 = 412, r8 = 422, r9 = 443;
struct Module {
    uint64_t hash;
    size_t reflection; // Word after the store that finishes the radiance of the probes, before that of the screen.
    size_t light;      // The load of r8 that starts "environment times radiance".
    size_t function;   // The first function.
    uint32_t storageImage;
};
constexpr Module modules[] = {{applyPass, 0x11a1c / 4, 0x16098 / 4, 0x1f24 / 4, 5220},
                              {flaggedApplyPass, 0x1280c / 4, 0x16e88 / 4, 0x2074 / 4, 5382}};
// How much of the screen-space occlusion stays. The rays see large things, but not every leaf or finger.
constexpr float keptOcclusion = 0.5f;
} // namespace

std::vector<uint32_t> traceIndirectLight(std::span<const uint32_t> code, uint64_t hash) {
    const Module* m = nullptr;
    for (const auto& module : modules)
        if (module.hash == hash) m = &module;
    if (!m || code.size() < m->light + 16 || code[0] != SpvMagicNumber) return {};
    // Load r8, shuffle, bitcast, load r9: the specular product that follows the finished probe light.
    if (code[m->light] != word(4, SpvOpLoad) || code[m->light + 1] != ivec4 || code[m->light + 3] != r8 ||
        code[m->light + 16] != word(4, SpvOpLoad) || code[m->light + 19] != r9 ||
        code[m->reflection - 3] != word(3, SpvOpStore) || code[m->reflection - 2] != r9 ||
        code[m->reflection] != word(5, SpvOpAccessChain) || code[m->reflection + 3] != r7 ||
        code[m->function] != word(5, SpvOpFunction) || code[m->function + 1] != voidType) return {};
    size_t types = 0;
    for (size_t at = 5; at < m->function; at += code[at] >> SpvWordCountShift) {
        if (!(code[at] >> SpvWordCountShift)) return {};
        if (code[at] != word(2, SpvOpTypeVoid)) continue;
        types = at;
        break;
    }
    if (!types || code[types + 1] != voidType) return {};

    uint32_t bound = code[3];
    std::vector<uint32_t> marks, globals, body;
    const auto emit = [](std::vector<uint32_t>& out, uint32_t op, std::initializer_list<uint32_t> args) {
        out.push_back(word(uint32_t(args.size()) + 1, op));
        out.insert(out.end(), args);
    };
    const auto value = [&](uint32_t op, uint32_t type, std::initializer_list<uint32_t> args) {
        const auto id = bound++;
        body.push_back(word(uint32_t(args.size()) + 3, op));
        body.insert(body.end(), {type, id});
        body.insert(body.end(), args);
        return id;
    };
    const auto constant = [&](uint32_t type, uint32_t bits) {
        const auto id = bound++;
        emit(globals, SpvOpConstant, {type, id, bits});
        return id;
    };
    const auto resource = [&](uint32_t pointer, uint32_t binding) {
        const auto id = bound++;
        emit(globals, SpvOpVariable, {pointer, id, SpvStorageClassUniformConstant});
        emit(marks, SpvOpDecorate, {id, SpvDecorationDescriptorSet, 1});
        emit(marks, SpvOpDecorate, {id, SpvDecorationBinding, binding});
        return id;
    };
    const auto zero = constant(intType, 0), none = constant(floatType, 0), one = constant(floatType, std::bit_cast<uint32_t>(1.f));
    const auto kept = constant(floatType, std::bit_cast<uint32_t>(keptOcclusion));
    const auto ones = bound++;
    emit(globals, SpvOpConstantComposite, {vec3, ones, one, one, one});
    const auto bounce = resource(sampledPointer, bounceBinding), mirror = resource(sampledPointer, mirrorBinding);
    // The module has the same type and pointer for the image that the game writes.
    const auto leaving = resource(m->storageImage + 1, leavingBinding);
    emit(marks, SpvOpDecorate, {leaving, SpvDecorationNonReadable});

    const auto rgb = [&](uint32_t loaded) {
        return value(SpvOpBitcast, vec3, {value(SpvOpVectorShuffle, ivec3, {loaded, loaded, 0, 1, 2})});
    };
    uint32_t pixel, traced, share;
    const auto fetch = [&](uint32_t image) {
        const auto id = value(SpvOpLoad, uvec3, {pixelInput});
        pixel = value(SpvOpBitcast, ivec2, {value(SpvOpVectorShuffle, uvec2, {id, id, 0, 1})});
        traced = value(SpvOpImageFetch, vec4, {value(SpvOpLoad, sampledImage, {image}), pixel, SpvImageOperandsLodMask, zero});
        share = value(SpvOpCompositeExtract, floatType, {traced, 3});
    };
    // Keep the share of a register's light that reaches the surface, and add what blocked directions send.
    const auto replace = [&](uint32_t target) {
        const auto before = value(SpvOpLoad, ivec4, {target});
        const auto stays = value(SpvOpExtInst, floatType, {glsl, GLSLstd450FAbs, share});
        const auto light = value(SpvOpFAdd, vec3, {value(SpvOpVectorTimesScalar, vec3, {rgb(before), stays}),
                                                  value(SpvOpVectorShuffle, vec3, {traced, traced, 0, 1, 2})});
        emit(body, SpvOpStore, {target, value(SpvOpVectorShuffle, ivec4, {before, value(SpvOpBitcast, ivec3, {light}), 4, 5, 6, 3})});
        return light;
    };
    fetch(mirror);
    replace(r9);
    const auto reflected = std::exchange(body, {});
    fetch(bounce);
    const auto light = replace(r5);
    // r0.y: occlusion from the screen times that of the material, which r1.w still holds alone.
    const auto weight = value(SpvOpSelect, floatType, {value(SpvOpFOrdLessThan, boolType, {share, none}), one, kept});
    const auto rest = value(SpvOpFSub, floatType, {one, weight});
    const auto shade = value(SpvOpLoad, ivec4, {r0});
    const auto both = value(SpvOpBitcast, floatType, {value(SpvOpCompositeExtract, intType, {shade, 1})});
    const auto own = value(SpvOpBitcast, floatType, {value(SpvOpCompositeExtract, intType, {value(SpvOpLoad, ivec4, {r1}), 3})});
    const auto occlusion = value(SpvOpFAdd, floatType, {value(SpvOpFMul, floatType, {both, weight}), value(SpvOpFMul, floatType, {own, rest})});
    emit(body, SpvOpStore, {r0, value(SpvOpCompositeInsert, ivec4, {value(SpvOpBitcast, intType, {occlusion}), shade, 1})});
    // The matt part, as the game is about to compute it: light * r6 * (1 - r7) * occlusion.
    const auto matt = value(SpvOpFMul, vec3, {value(SpvOpFMul, vec3, {light, rgb(value(SpvOpLoad, ivec4, {r6}))}),
                                              value(SpvOpFSub, vec3, {ones, rgb(value(SpvOpLoad, ivec4, {r7}))})});
    const auto sent = value(SpvOpCompositeConstruct, vec4, {value(SpvOpVectorTimesScalar, vec3, {matt, occlusion}), one});
    emit(body, SpvOpImageWrite, {value(SpvOpLoad, m->storageImage, {leaving}), pixel, sent});

    std::vector<uint32_t> result;
    result.reserve(code.size() + marks.size() + globals.size() + reflected.size() + body.size());
    const auto append = [&](size_t from, size_t to) { result.insert(result.end(), code.begin() + from, code.begin() + to); };
    append(0, types);
    result[3] = bound;
    result.insert(result.end(), marks.begin(), marks.end());
    append(types, m->function);
    result.insert(result.end(), globals.begin(), globals.end());
    append(m->function, m->reflection);
    result.insert(result.end(), reflected.begin(), reflected.end());
    append(m->reflection, m->light);
    result.insert(result.end(), body.begin(), body.end());
    append(m->light, code.size());
    return result;
}
} // namespace sotr
