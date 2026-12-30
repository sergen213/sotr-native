#include "menu.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <unistd.h>

namespace sotr {
namespace {
// All choices share one word, so that the renderer never sees half of a change.
constexpr unsigned widths[]{3, 3, 2, 2, 1, 1, 1, 2, 1};
constexpr unsigned highest[]{XessUpscaler, XessFour, 3, XeLL, 1, 1, 1, 3, 1};
static_assert(std::size(widths) == FeatureCount && std::size(highest) == FeatureCount);
constexpr unsigned shift(Feature f) {
    unsigned bits = 0;
    for (unsigned i = 0; i < f; ++i) bits += widths[i];
    return bits;
}
constexpr unsigned get(unsigned flags, Feature f) { return flags >> shift(f) & ((1u << widths[f]) - 1); }
constexpr unsigned with(unsigned flags, Feature f, unsigned choice) {
    return (flags & ~(((1u << widths[f]) - 1) << shift(f))) | choice << shift(f);
}
static_assert(get(with(~0u, Generation, XessFour), Generation) == XessFour && get(with(0, Upscaling, 7), Generation) == 0);

std::atomic<Abilities> able{};
// Choices that failed in this session. Only the rows up to Latency have some that can.
std::atomic<unsigned> withdrawn{};
constexpr unsigned bit(Feature f, unsigned choice) { return 1u << (f * 8 + choice); }
static_assert(Latency * 8 + XeLL < 32);

std::filesystem::path settingsFile() {
    if (auto* root = std::getenv("XDG_CONFIG_HOME"); root && *root == '/')
        return std::filesystem::path(root) / "sotr-native.conf";
    if (auto* home = std::getenv("HOME"); home && *home == '/')
        return std::filesystem::path(home) / ".config/sotr-native.conf";
    return {};
}
struct Settings {
    std::atomic<unsigned> flags;
    RenderScale scale; // Only the native menu thread reads or edits the scale.
};
bool optIn(const char* name) {
    const char* value = std::getenv(name);
    return value && value[0] == '1' && value[1] == '\0';
}
Settings readSettings() {
    // Every generated image costs GPU time, which can lower even the total frame rate.
    unsigned upscaler = Fsr3, generation = optIn("SOTR_FG"), shadows = 1, level = 0, latency = optIn("SOTR_ANTILAG");
    unsigned cortao = 0, adaptive = 0, diagnostics = 0, light = 0, reflections = 0;
    RenderScale scale{0, 0};
    const struct { const char* key; unsigned& value; } fields[] = {
        {"upscaler", upscaler}, {"frame_generation", generation}, {"low_latency", latency},
        {"shadows", shadows}, {"quality", scale.quality}, {"restore", scale.restore}, {"shadow_quality", level},
        {"cortao", cortao}, {"adaptive_rays", adaptive}, {"diagnostics", diagnostics},
        {"global_illumination", light}, {"reflections", reflections},
        // Up to 0.4.0, with the same numbers. Saving replaces them.
        {"fsr", upscaler}, {"generation", generation}, {"anti_lag", latency}};
    auto file = settingsFile();
    if (auto* in = std::fopen(file.c_str(), "r")) {
        char key[32];
        unsigned value;
        while (std::fscanf(in, " %31[a-z_]=%u", key, &value) == 2)
            for (auto& field : fields)
                if (!std::strcmp(field.key, key)) field.value = value;
        std::fclose(in);
    }
    if (upscaler > highest[Upscaling] || generation > (upscaler ? highest[Generation] : 0u) || shadows > 1) {
        upscaler = Fsr3;
        shadows = 1;
        generation = optIn("SOTR_FG");
        cortao = adaptive = diagnostics = level = light = reflections = 0;
        scale = {0, 0};
    }
    // Version 0.5.0 saved sizes down to 112. The game allows no less than 200.
    if (scale.quality < 100 || scale.quality > 1000 || scale.restore < 100 || scale.restore > 1000) scale = {};
    else scale = {std::max(scale.quality, 200u), std::max(scale.restore, 200u)};
    if (level < 1 || level > 3) level = 2;
    if (light > 3) light = 0;
    if (latency > highest[Latency]) latency = NoLatency;
    unsigned flags = 0;
    flags = with(flags, Upscaling, upscaler);
    flags = with(flags, Generation, generation);
    flags = with(flags, SunShadows, shadows ? level : 0);
    flags = with(flags, Latency, latency);
    flags = with(flags, Cortao, cortao == 1);
    flags = with(flags, AdaptiveRays, adaptive == 1);
    flags = with(flags, Diagnostics, diagnostics == 1);
    flags = with(flags, IndirectLight, light);
    flags = with(flags, Reflections, reflections == 1);
    return {flags, scale};
}
Settings& requested() {
    static Settings settings = readSettings();
    return settings;
}
bool save(unsigned flags, RenderScale scale) {
    auto path = settingsFile();
    if (path.empty()) return false;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;
    auto temporary = path.string() + ".XXXXXX";
    int fd = mkstemp(temporary.data());
    if (fd < 0) return false;
    const unsigned level = get(flags, SunShadows);
    bool written = dprintf(fd, "upscaler=%u\nframe_generation=%u\nlow_latency=%u\nshadows=%u\nquality=%u\nrestore=%u\nshadow_quality=%u\n"
                               "cortao=%u\nadaptive_rays=%u\ndiagnostics=%u\nglobal_illumination=%u\nreflections=%u\n",
                           get(flags, Upscaling), get(flags, Generation), get(flags, Latency), unsigned(level != 0), scale.quality,
                           scale.restore, level, get(flags, Cortao), get(flags, AdaptiveRays), get(flags, Diagnostics),
                           get(flags, IndirectLight), get(flags, Reflections)) > 0;
    if (close(fd) == 0 && written && rename(temporary.c_str(), path.c_str()) == 0) return true;
    unlink(temporary.c_str());
    return false;
}
unsigned firstOffered(Feature f) {
    for (unsigned choice = 1; choice <= highest[f]; ++choice)
        if (offered(f, choice)) return choice;
    return 0;
}
unsigned effective(Feature f) {
    const auto wanted = get(requested().flags.load(), f);
    return offered(f, wanted) ? wanted : firstOffered(f);
}
void update(unsigned flags, RenderScale scale) {
    Settings& settings = requested();
    if (settings.flags.exchange(flags) == flags && settings.scale.quality == scale.quality &&
        settings.scale.restore == scale.restore) return;
    settings.scale = scale;
    if (!save(flags, scale)) std::perror("[SOTR] Saving graphics options");
    constexpr const char *upscalers[]{"Off", "FSR 3.1.4", "FSR 4.1.2 INT8", "FSR 4.1.2 Lite", "XeSS"},
                         *generators[]{"Off", "FSR 2x", "XeSS 2x", "FSR 3x", "XeSS 4x"}, *latencies[]{"Off", "Anti-Lag 2", "XeLL"};
    std::fprintf(stderr, "[SOTR] Graphics: Upscaler=%s FG=%s Latency=%s RT=%u CORTAO=%d Adaptive=%d Diagnostics=%d GI=%u Reflections=%d\n",
                 upscalers[upscaler()], generators[generator()], latencies[lowLatency()], shadowQuality(), selected(Cortao),
                 selected(AdaptiveRays), selected(Diagnostics), lightQuality(), selected(Reflections));
}
} // namespace

void configureGraphics(Abilities abilities) { able = abilities; }
bool offered(Feature f, unsigned choice) {
    if (!choice) return true;
    if (choice > highest[f] || (f <= Latency && (withdrawn.load() & bit(f, choice)))) return false;
    const auto a = able.load();
    switch (f) {
    case Upscaling: return choice == Fsr3 ? a.fsr : choice == XessUpscaler ? a.xess : a.fsr4;
    // Both need the inputs that the layer prepares for an upscaler.
    case Generation: return (a.fsr || a.xess) && (madeByFsr(choice) ? a.generation : a.xessGeneration);
    // XeLL allows no other pacing next to it, and XeSS frame generation never runs without it. Off means that it does not wait.
    case Latency: return madeByXess(generator()) ? choice == XeLL : choice == AntiLag ? a.antiLag : a.xell;
    case SunShadows: case AdaptiveRays: return a.shadows;
    case IndirectLight: case Reflections: return a.light;
    case Cortao: return a.cortao;
    default: return true;
    }
}
bool supported(Feature f) { return firstOffered(f) != 0; }
void withdraw(Feature f, unsigned choice) {
    // Both networks of FSR 4 come from the same place.
    const bool network = f == Upscaling && (choice == Fsr4Int8 || choice == Fsr4Lite);
    withdrawn |= network ? bit(f, Fsr4Int8) | bit(f, Fsr4Lite) : bit(f, choice);
}
unsigned upscaler() { return effective(Upscaling); }
unsigned generator() { return upscaler() ? effective(Generation) : 0u; }
unsigned lowLatency() { return effective(Latency); }
unsigned shadowQuality() { return effective(SunShadows); }
unsigned lightQuality() { return effective(IndirectLight); }
bool selected(Feature f) { return (f == Generation ? generator() : effective(f)) != 0; }
RenderScale savedScale() { return requested().scale; }
void selectScale(RenderScale scale) {
    // A quality edit must not persist the fallback mode in place of the user's choice.
    update(requested().flags.load(), scale);
}
void select(Feature f, unsigned choice, RenderScale scale) {
    // Native AO and preset changes must also clear a preference saved on another device.
    if (!(supported(f) || (f == Cortao && !choice)) || !offered(f, choice)) return;
    auto flags = with(requested().flags.load(), f, choice);
    if (f == Generation && choice && !get(flags, Upscaling))
        flags = with(flags, Upscaling, madeByXess(choice) && offered(Upscaling, XessUpscaler) ? unsigned(XessUpscaler) : firstOffered(Upscaling));
    if (f == Upscaling && !choice) flags = with(flags, Generation, NoGenerator);
    update(flags, scale);
}
} // namespace sotr
