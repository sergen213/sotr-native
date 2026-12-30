#include "../menu.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace sotr;
constexpr Abilities everything{.fsr = true, .fsr4 = true, .xess = true, .generation = true, .xessGeneration = true, .antiLag = true,
                               .xell = false, .shadows = true, .light = true, .cortao = true};
constexpr Abilities plain{.fsr = true, .generation = true, .antiLag = true, .shadows = true, .cortao = true};

std::filesystem::path file() { return std::filesystem::path(std::getenv("XDG_CONFIG_HOME")) / "sotr-native.conf"; }

// Each child reads the same config afresh, like a new game session.
bool session(const char* name, Abilities abilities, bool (*check)()) {
    pid_t pid = fork();
    if (pid == 0) {
        configureGraphics(abilities);
        _exit(check() ? 0 : 1);
    }
    int status;
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status)) return true;
    std::fprintf(stderr, "Settings regression: %s\n", name);
    return false;
}
bool write(const char* text) {
    auto* out = std::fopen(file().c_str(), "w");
    return out && std::fputs(text, out) >= 0 && std::fclose(out) == 0;
}

bool regression() {
    return session("default", everything, [] { return upscaler() == Fsr3 && !selected(Generation) && !lowLatency(); }) &&
        // A file of version 0.4.0 keeps every choice and is written back with the new names.
        write("fsr=2\ngeneration=1\nshadows=1\nquality=346\nrestore=1000\nshadow_quality=3\nanti_lag=1\ncortao=1\n"
              "adaptive_rays=1\ndiagnostics=0\nglobal_illumination=3\nreflections=1\n") &&
        session("options of 0.4.0", everything, [] {
            if (upscaler() != Fsr4Int8 || generator() != FsrGenerator || lowLatency() != AntiLag || shadowQuality() != 3 ||
                lightQuality() != 3 || !selected(Reflections) || !selected(Cortao) || savedScale().quality != 346) return false;
            select(Diagnostics, 1, savedScale());
            return selected(Diagnostics);
        }) &&
        session("options of 0.4.0 saved again", everything, [] {
            char text[512]{};
            auto* in = std::fopen(file().c_str(), "r");
            const auto size = in ? std::fread(text, 1, sizeof(text) - 1, in) : 0;
            if (in) std::fclose(in);
            const std::string all(text, size);
            return all.find("upscaler=2\nframe_generation=1\nlow_latency=1\n") != all.npos && all.find("fsr=") == all.npos &&
                   upscaler() == Fsr4Int8 && generator() == FsrGenerator && lowLatency() == AntiLag && selected(Diagnostics);
        }) &&
        write("upscaler=4\nquality=112\nrestore=189\n") && session("sizes of 0.5.0 that the game does not allow", everything, [] {
            return savedScale().quality == 200 && savedScale().restore == 200; }) &&
        write("upscaler=4\nquality=99\nrestore=1000\n") && session("a size that never existed", everything, [] {
            return !savedScale().quality; }) &&
        write("fsr=0\ngeneration=0\nshadows=0\n") && session("off", plain, [] {
             select(Upscaling, Fsr4Int8, savedScale());
             return !upscaler() && !selected(Upscaling) && !shadowQuality();
        }) &&
        write("fsr=1\ngeneration=1\nshadows=0\n") && session("FSR 3 to INT8", everything, [] {
            if (upscaler() != Fsr3 || !selected(Generation) || shadowQuality()) return false;
            select(Upscaling, Fsr4Int8, {517, 810});
            return upscaler() == Fsr4Int8 && selected(Generation);
        }) &&
        session("unsupported device", plain, [] {
            if (offered(Upscaling, Fsr4Int8) || upscaler() != Fsr3 || !selected(Generation) ||
                savedScale().quality != 517 || savedScale().restore != 810) return false;
            selectScale({346, 810});
            select(Generation, NoGenerator, savedScale());
            select(SunShadows, 3, savedScale());
            select(Latency, AntiLag, savedScale());
            select(Cortao, 1, savedScale());
            return upscaler() == Fsr3 && !selected(Generation);
        }) &&
        session("runtime fallback survives reconfiguration", everything, [] {
            if (upscaler() != Fsr4Int8 || selected(Generation) || shadowQuality() != 3 || lowLatency() != AntiLag ||
                !selected(Cortao) || savedScale().quality != 346 || savedScale().restore != 810) return false;
            withdraw(Upscaling, Fsr4Int8);
            configureGraphics(everything);
            select(Generation, FsrGenerator, savedScale());
            return !offered(Upscaling, Fsr4Int8) && !offered(Upscaling, Fsr4Lite) && offered(Upscaling, XessUpscaler) &&
                   upscaler() == Fsr3 && selected(Generation);
        }) &&
        session("restored INT8 and FG", everything, [] {
            if (upscaler() != Fsr4Int8 || !selected(Generation)) return false;
            select(Upscaling, Fsr4Lite, savedScale());
            return upscaler() == Fsr4Lite && selected(Generation);
        }) &&
        // XeSS frame generation brings XeLL and gives the player's own choice back afterwards.
        session("XeSS", everything, [] {
            if (offered(Latency, XeLL)) return false;
            select(Upscaling, XessUpscaler, {444, 810});
            select(Generation, XessGenerator, savedScale());
            if (upscaler() != XessUpscaler || generator() != XessGenerator || lowLatency() != XeLL) return false;
            select(Generation, FsrGenerator, savedScale());
            if (generator() != FsrGenerator || lowLatency() != AntiLag) return false;
            select(Generation, XessGenerator, savedScale());
            select(Latency, NoLatency, savedScale());
            if (lowLatency() || offered(Latency, AntiLag)) return false;
            select(Generation, FsrGenerator, savedScale());
            if (lowLatency()) return false; // Off stays off with either.
            select(Generation, XessGenerator, savedScale());
            select(Latency, XeLL, savedScale());
            return lowLatency() == XeLL;
        }) &&
        session("XeSS without its files", plain, [] {
            if (upscaler() != Fsr3 || generator() != FsrGenerator || lowLatency() != AntiLag) return false;
            select(Upscaling, XessUpscaler, savedScale());
            select(Generation, XessGenerator, savedScale());
            return upscaler() == Fsr3 && generator() == FsrGenerator;
        }) &&
        session("XeSS frame generation fails", everything, [] {
            if (upscaler() != XessUpscaler || generator() != XessGenerator || savedScale().quality != 444) return false;
            withdraw(Generation, XessGenerator);
            return generator() == FsrGenerator && lowLatency() == AntiLag && upscaler() == XessUpscaler;
        }) &&
        session("frame generation turns on its own upscaler", everything, [] {
            select(Upscaling, NoUpscaler, savedScale());
            if (selected(Generation) || upscaler()) return false;
            select(Generation, XessGenerator, savedScale());
            if (upscaler() != XessUpscaler || generator() != XessGenerator) return false;
            select(Upscaling, NoUpscaler, savedScale());
            select(Generation, FsrGenerator, savedScale());
            return upscaler() == Fsr3 && generator() == FsrGenerator;
        }) &&
        // Several images have numbers behind the old ones, and those keep their meaning.
        write("upscaler=2\nframe_generation=2\n") && session("XeSS 2x of an older version", everything, [] {
            if (generator() != XessGenerator || generatedTimes(generator()).size() != 1) return false;
            select(Generation, FsrThree, savedScale());
            return generator() == FsrThree && lowLatency() != XeLL && upscaler() == Fsr4Int8 && generatedTimes(FsrThree).size() == 2;
        }) &&
        session("FSR 3x saved, XeSS 4x beside FSR", everything, [] {
            if (generator() != FsrThree || upscaler() != Fsr4Int8) return false;
            select(Generation, XessFour, savedScale());
            if (generator() != XessFour || lowLatency() || upscaler() != Fsr4Int8 || generatedTimes(XessFour).size() != 3) return false;
            withdraw(Generation, XessFour); // The second generator found no memory.
            return generator() == FsrGenerator && offered(Generation, XessGenerator) && !offered(Generation, XessFour);
        }) &&
        session("XeSS 4x without its files", plain, [] {
            return generator() == FsrGenerator && offered(Generation, FsrThree) && !offered(Generation, XessFour);
        }) &&
        session("FSR 3x beside XeSS", everything, [] {
            select(Upscaling, XessUpscaler, savedScale());
            select(Generation, FsrThree, savedScale());
            return upscaler() == XessUpscaler && generator() == FsrThree && lowLatency() != XeLL;
        }) &&
        write("upscaler=1\nframe_generation=1\nlow_latency=1\nshadows=1\nquality=444\nrestore=810\nshadow_quality=3\ncortao=1\n") &&
        session("an Intel card", {.fsr = true, .xess = true, .generation = true, .xell = true}, [] {
            return offered(Latency, XeLL) && !offered(Latency, AntiLag) && lowLatency() == XeLL;
        }) &&
        session("light and shadows", everything, [] {
            if (upscaler() != Fsr3 || !selected(Generation) || shadowQuality() != 3) return false;
            select(Upscaling, NoUpscaler, savedScale());
            if (upscaler() || selected(Generation)) return false;
            if (selected(AdaptiveRays) || selected(Diagnostics) || lightQuality() || selected(Reflections)) return false;
            select(IndirectLight, 3, savedScale());
            select(IndirectLight, 4, savedScale());
            select(Reflections, 1, savedScale());
            if (lightQuality() != 3 || shadowQuality() != 3) return false;
            select(AdaptiveRays, 1, savedScale());
            select(Diagnostics, 1, savedScale());
            select(Generation, FsrGenerator, savedScale());
            return upscaler() == Fsr3 && selected(Generation) && shadowQuality() == 3 && selected(Cortao);
        }) &&
        session("unsupported ray tracing", {.fsr = true, .fsr4 = true, .generation = true, .antiLag = true, .cortao = true}, [] {
            return !shadowQuality() && !selected(AdaptiveRays) && !lightQuality() && !selected(Reflections) && selected(Diagnostics);
        }) &&
        session("restored performance options", everything, [] {
            if (!selected(AdaptiveRays) || !selected(Diagnostics) || lowLatency() != AntiLag || upscaler() != Fsr3 ||
                savedScale().quality != 444 || savedScale().restore != 810 || lightQuality() != 3 || !selected(Reflections)) return false;
            select(IndirectLight, 0, savedScale());
            return !selected(IndirectLight) && selected(Reflections);
        }) &&
        write("upscaler=9\nframe_generation=1\nlow_latency=7\n") && session("nonsense", everything, [] {
            return upscaler() == Fsr3 && !generator() && !lowLatency();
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
