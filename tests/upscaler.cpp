#include "../menu.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace sotr;

// Each child reads the same config afresh, like a new game session.
bool session(const char* name, bool (*check)()) {
    pid_t pid = fork();
    if (pid == 0) {
        configureGraphics(true, true, true, true, true, true, true);
        _exit(check() ? 0 : 1);
    }
    int status;
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status)) return true;
    std::fprintf(stderr, "Settings regression: %s\n", name);
    return false;
}

bool legacy(unsigned fsr) {
    auto path = std::filesystem::path(std::getenv("XDG_CONFIG_HOME")) / "sotr-native.conf";
    auto* file = std::fopen(path.c_str(), "w");
    if (!file) return false;
    int written = std::fprintf(file, "fsr=%u\ngeneration=%u\nshadows=0\n", fsr, fsr);
    return std::fclose(file) == 0 && written > 0;
}

bool regression() {
    return session("default", [] { return upscaler() == 1 && !selected(Generation); }) &&
         legacy(0) && session("legacy off", [] {
             configureGraphics(true, true, true, true, true, false, false);
             select(Upscaling, 2, savedScale());
             return !upscaler() && !selected(Upscaling) && !shadowQuality();
        }) &&
        legacy(1) && session("legacy on to INT8", [] {
            if (upscaler() != 1 || !selected(Generation) || shadowQuality()) return false;
            select(Upscaling, 2, {517, 810});
            return upscaler() == 2 && selected(Upscaling) && selected(Generation);
        }) &&
        session("unsupported device", [] {
            configureGraphics(true, true, true, true, true, false, false);
            if (fsr4Supported() || upscaler() != 1 || !selected(Generation) ||
                savedScale().quality != 517 || savedScale().restore != 810) return false;
            selectScale({346, 810});
            select(Generation, 0, savedScale());
            select(SunShadows, 3, savedScale());
            select(AntiLag, 1, savedScale());
            select(Cortao, 1, savedScale());
            return upscaler() == 1 && !selected(Generation);
        }) &&
        session("runtime fallback survives reconfiguration", [] {
            if (upscaler() != 2 || selected(Generation) || shadowQuality() != 3 || !selected(AntiLag) ||
                !selected(Cortao) || savedScale().quality != 346 || savedScale().restore != 810) return false;
            disableFsr4();
            configureGraphics(true, true, true, true, true, true, false);
            select(Generation, 1, savedScale());
            return !fsr4Supported() && upscaler() == 1 && selected(Generation);
        }) &&
        session("restored INT8 and FG", [] {
            if (upscaler() != 2 || !selected(Generation)) return false;
            select(Upscaling, 3, savedScale());
            return upscaler() == 3 && selected(Generation);
        }) &&
        session("unsupported Lite", [] {
            configureGraphics(true, true, true, true, true, false, false);
            return upscaler() == 1 && selected(Generation);
        }) &&
        session("restored Lite and FG", [] {
            if (upscaler() != 3 || !selected(Generation) || shadowQuality() != 3) return false;
            select(Upscaling, 1, savedScale());
            if (upscaler() != 1 || !selected(Generation)) return false;
            select(Upscaling, 0, savedScale());
            if (upscaler() || selected(Generation)) return false;
            if (selected(AdaptiveRays) || selected(Diagnostics) || lightQuality() || selected(Reflections)) return false;
            select(IndirectLight, 3, savedScale());
            select(IndirectLight, 4, savedScale());
            select(Reflections, 1, savedScale());
            if (lightQuality() != 3 || shadowQuality() != 3) return false;
            select(AdaptiveRays, 1, savedScale());
            select(Diagnostics, 1, savedScale());
            select(Generation, 1, savedScale());
            return upscaler() == 1 && selected(Generation) && shadowQuality() == 3 && selected(Cortao);
        }) &&
        session("unsupported ray tracing", [] {
            configureGraphics(true, true, false, true, true, true, false);
            return !shadowQuality() && !selected(AdaptiveRays) && !lightQuality() && !selected(Reflections) && selected(Diagnostics);
        }) &&
        session("restored performance options", [] {
            if (!selected(AdaptiveRays) || !selected(Diagnostics) || !selected(AntiLag) || upscaler() != 1 ||
                savedScale().quality != 346 || savedScale().restore != 810 || lightQuality() != 3 || !selected(Reflections)) return false;
            select(IndirectLight, 0, savedScale());
            return !selected(IndirectLight) && selected(Reflections);
        });
}
} // namespace

int main() {
    char dir[] = "/tmp/sotr-upscaler-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    bool ok = setenv("XDG_CONFIG_HOME", dir, 1) == 0 && unsetenv("SOTR_FG") == 0 &&
              unsetenv("SOTR_ANTILAG") == 0 && regression();
    std::filesystem::remove_all(dir);
    return ok ? 0 : 1;
}
