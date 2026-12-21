#include "menu.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>

namespace sotr {
namespace {
// The shadow level occupies the two bits starting at SunShadows.
constexpr unsigned bit(Feature f) { return 1u << (unsigned(f) + (f > SunShadows)); }
constexpr unsigned shadowMask = 3u << SunShadows;
static_assert((shadowMask & bit(AntiLag)) == 0);
constexpr unsigned shadowLevel(unsigned flags) { return (flags & shadowMask) >> SunShadows; }
std::atomic<unsigned> available{};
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
    unsigned antiLag = optIn("SOTR_ANTILAG");
    auto file = settingsFile();
    if (auto* in = std::fopen(file.c_str(), "r")) {
        unsigned fsr, generation, shadows, level;
        RenderScale scale;
        int parsed = std::fscanf(in, "fsr=%u generation=%u shadows=%u quality=%u restore=%u shadow_quality=%u",
                                 &fsr, &generation, &shadows, &scale.quality, &scale.restore, &level);
        unsigned savedAntiLag, savedCortao;
        if (std::fscanf(in, " anti_lag=%u", &savedAntiLag) == 1) antiLag = savedAntiLag == 1;
        const bool cortao = std::fscanf(in, " cortao=%u", &savedCortao) == 1 && savedCortao == 1;
        std::fclose(in);
        if (parsed >= 3 && fsr <= 1 && generation <= fsr && shadows <= 1) {
            if (parsed < 5 || scale.quality < 200 || scale.quality > 1000 ||
                scale.restore < 200 || scale.restore > 1000) scale = {};
            if (parsed < 6 || level < 1 || level > 3) level = 2;
            return {fsr * bit(Upscaling) | generation * bit(Generation) |
                    ((shadows ? level : 0u) << SunShadows) | antiLag * bit(AntiLag) | cortao * bit(Cortao), scale};
        }
    }
    // Pacing the extra present can reduce even the total frame rate.
    return {bit(Upscaling) | (2u << SunShadows) | optIn("SOTR_FG") * bit(Generation) |
            antiLag * bit(AntiLag), {}};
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
    bool written = dprintf(fd, "fsr=%u\ngeneration=%u\nshadows=%u\nquality=%u\nrestore=%u\nshadow_quality=%u\nanti_lag=%u\ncortao=%u\n",
                           unsigned(bool(flags & bit(Upscaling))), unsigned(bool(flags & bit(Generation))),
                           unsigned(level != 0), scale.quality, scale.restore, level, unsigned(bool(flags & bit(AntiLag))),
                           unsigned(bool(flags & bit(Cortao)))) > 0;
    if (close(fd) == 0 && written && rename(temporary.c_str(), path.c_str()) == 0) return true;
    unlink(temporary.c_str());
    return false;
}
}

void configureGraphics(bool fsr, bool generation, bool shadows, bool antiLag, bool cortao) {
    available = fsr * bit(Upscaling) | (fsr && generation) * bit(Generation) |
                shadows * bit(SunShadows) | antiLag * bit(AntiLag) | cortao * bit(Cortao);
}
bool supported(Feature f) {
    return (available.load() & bit(f)) != 0;
}
unsigned shadowQuality() {
    return supported(SunShadows) ? shadowLevel(requested().flags.load()) : 0u;
}
bool selected(Feature f) {
    if (f == SunShadows) return shadowQuality() != 0;
    return supported(f) && (requested().flags.load() & bit(f));
}
RenderScale savedScale() { return requested().scale; }
void select(Feature f, unsigned choice, RenderScale scale) {
    // Native AO and preset changes must also clear a preference saved on another device.
    if (!supported(f) && !(f == Cortao && choice == 0)) return;
    if (choice > (f == SunShadows ? 3u : 1u)) return;
    Settings& settings = requested();
    unsigned mask = f == SunShadows ? shadowMask : bit(f);
    unsigned value = (settings.flags.load() & ~mask) | (choice * bit(f));
    if (f == Generation && choice) value |= bit(Upscaling);
    if (f == Upscaling && !choice) value &= ~bit(Generation);
    if (settings.flags.exchange(value) == value && settings.scale.quality == scale.quality &&
        settings.scale.restore == scale.restore) return;
    settings.scale = scale;
    if (!save(value, scale)) std::perror("[SOTR] Saving graphics options");
    std::fprintf(stderr, "[SOTR] Graphics: FSR=%d FG=%d RT=%u Anti-Lag=%d CORTAO=%d\n",
                 selected(Upscaling), selected(Generation), shadowQuality(), selected(AntiLag), selected(Cortao));
}
} // namespace sotr
