#include "menu.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unistd.h>

namespace sotr {
namespace {
// Pack the upscaler and the levels of shadows and light into two bits each.
constexpr unsigned bit(Feature f) { return 1u << (unsigned(f) + (f > Upscaling) + (f > SunShadows) + (f > IndirectLight)); }
constexpr unsigned fsrMask = 3u * bit(Upscaling), shadowMask = 3u * bit(SunShadows), lightMask = 3u * bit(IndirectLight);
constexpr unsigned fsr4Bit = 2u * bit(Upscaling);
static_assert((fsrMask & bit(Generation)) == 0 && (shadowMask & bit(AntiLag)) == 0 && (lightMask & bit(Reflections)) == 0);
constexpr unsigned shadowLevel(unsigned flags) { return (flags & shadowMask) / bit(SunShadows); }
constexpr unsigned lightLevel(unsigned flags) { return (flags & lightMask) / bit(IndirectLight); }
std::atomic<unsigned> available{};
std::atomic<bool> fsr4Failed{};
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
    // Pacing the extra present can reduce even the total frame rate.
    unsigned fsr = 1, generation = optIn("SOTR_FG"), shadows = 1, level = 0, antiLag = optIn("SOTR_ANTILAG");
    unsigned cortao = 0, adaptive = 0, diagnostics = 0, light = 0, reflections = 0;
    RenderScale scale{0, 0};
    const struct { const char* key; unsigned& value; } fields[] = {
        {"fsr", fsr}, {"generation", generation}, {"shadows", shadows}, {"quality", scale.quality}, {"restore", scale.restore},
        {"shadow_quality", level}, {"anti_lag", antiLag}, {"cortao", cortao}, {"adaptive_rays", adaptive}, {"diagnostics", diagnostics},
        {"global_illumination", light}, {"reflections", reflections}};
    auto file = settingsFile();
    if (auto* in = std::fopen(file.c_str(), "r")) {
        char key[32];
        unsigned value;
        while (std::fscanf(in, " %31[a-z_]=%u", key, &value) == 2)
            for (auto& field : fields)
                if (!std::strcmp(field.key, key)) field.value = value;
        std::fclose(in);
    }
    if (fsr > 3 || generation > unsigned(fsr != 0) || shadows > 1) {
        fsr = shadows = 1;
        generation = optIn("SOTR_FG");
        cortao = adaptive = diagnostics = level = light = reflections = 0;
        scale = {0, 0};
    }
    if (scale.quality < 200 || scale.quality > 1000 || scale.restore < 200 || scale.restore > 1000) scale = {};
    if (level < 1 || level > 3) level = 2;
    if (light > 3) light = 0;
    return {fsr * bit(Upscaling) | generation * bit(Generation) | (shadows ? level : 0u) * bit(SunShadows) |
            (antiLag == 1) * bit(AntiLag) | (cortao == 1) * bit(Cortao) | (adaptive == 1) * bit(AdaptiveRays) |
            (diagnostics == 1) * bit(Diagnostics) | light * bit(IndirectLight) | (reflections == 1) * bit(Reflections), scale};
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
    const unsigned level = shadowLevel(flags);
    bool written = dprintf(fd, "fsr=%u\ngeneration=%u\nshadows=%u\nquality=%u\nrestore=%u\nshadow_quality=%u\nanti_lag=%u\ncortao=%u\n"
                             "adaptive_rays=%u\ndiagnostics=%u\nglobal_illumination=%u\nreflections=%u\n",
                            flags & fsrMask, unsigned(bool(flags & bit(Generation))),
                           unsigned(level != 0), scale.quality, scale.restore, level, unsigned(bool(flags & bit(AntiLag))),
                           unsigned(bool(flags & bit(Cortao))), unsigned(bool(flags & bit(AdaptiveRays))),
                           unsigned(bool(flags & bit(Diagnostics))), lightLevel(flags), unsigned(bool(flags & bit(Reflections)))) > 0;
    if (close(fd) == 0 && written && rename(temporary.c_str(), path.c_str()) == 0) return true;
    unlink(temporary.c_str());
    return false;
}
void update(unsigned value, RenderScale scale) {
    Settings& settings = requested();
    if (settings.flags.exchange(value) == value && settings.scale.quality == scale.quality &&
        settings.scale.restore == scale.restore) return;
    settings.scale = scale;
    if (!save(value, scale)) std::perror("[SOTR] Saving graphics options");
    std::fprintf(stderr, "[SOTR] Graphics: FSR=%u FG=%d RT=%u Anti-Lag=%d CORTAO=%d Adaptive=%d Diagnostics=%d GI=%u Reflections=%d\n",
                  upscaler(), selected(Generation), shadowQuality(), selected(AntiLag), selected(Cortao),
                  selected(AdaptiveRays), selected(Diagnostics), lightQuality(), selected(Reflections));
}
}

void configureGraphics(bool fsr, bool generation, bool shadows, bool antiLag, bool cortao, bool fsr4, bool light) {
    available = fsr * bit(Upscaling) | (fsr && fsr4) * fsr4Bit | (fsr && generation) * bit(Generation) |
                shadows * (bit(SunShadows) | bit(AdaptiveRays)) | antiLag * bit(AntiLag) | cortao * bit(Cortao) | bit(Diagnostics) |
                light * (bit(IndirectLight) | bit(Reflections));
}
bool fsr4Supported() {
    return (available.load() & fsr4Bit) && !fsr4Failed.load();
}
void disableFsr4() { fsr4Failed = true; }
unsigned upscaler() {
    if (!supported(Upscaling)) return 0;
    unsigned mode = requested().flags.load() & fsrMask;
    return mode >= 2 && !fsr4Supported() ? 1 : mode;
}
bool supported(Feature f) {
    return (available.load() & bit(f)) != 0;
}
unsigned shadowQuality() {
    return supported(SunShadows) ? shadowLevel(requested().flags.load()) : 0u;
}
unsigned lightQuality() {
    return supported(IndirectLight) ? lightLevel(requested().flags.load()) : 0u;
}
bool selected(Feature f) {
    if (f == Upscaling) return upscaler() != 0;
    if (f == SunShadows) return shadowQuality() != 0;
    if (f == IndirectLight) return lightQuality() != 0;
    return supported(f) && (requested().flags.load() & bit(f));
}
RenderScale savedScale() { return requested().scale; }
void selectScale(RenderScale scale) {
    // A quality edit must not persist the fallback mode in place of the user's choice.
    update(requested().flags.load(), scale);
}
void select(Feature f, unsigned choice, RenderScale scale) {
    // Native AO and preset changes must also clear a preference saved on another device.
    if (!supported(f) && !(f == Cortao && choice == 0)) return;
    unsigned mask = bit(f), limit = 1;
    if (f == Upscaling) {
        mask = fsrMask;
        limit = fsr4Supported() ? 3 : 1;
    } else if (f == SunShadows) {
        mask = shadowMask;
        limit = 3;
    } else if (f == IndirectLight) {
        mask = lightMask;
        limit = 3;
    }
    if (choice > limit) return;
    unsigned value = (requested().flags.load() & ~mask) | (choice * bit(f));
    if (f == Generation && choice && !(value & fsrMask)) value |= bit(Upscaling);
    if (f == Upscaling && !choice) value &= ~bit(Generation);
    update(value, scale);
}
} // namespace sotr
