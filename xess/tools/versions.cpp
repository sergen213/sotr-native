// Loads Intel's three DLLs and prints what each says its version is, how long loading took and what memory it uses.
//   xess_versions <folder with the DLLs>
#include "../host.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

using namespace sotr;
namespace {
struct Memory {
    long own = 0, file = 0; // In KB.
    Memory() {
        auto status = std::fopen("/proc/self/status", "re");
        for (char line[256]; status && std::fgets(line, sizeof line, status);)
            std::sscanf(line, "RssAnon: %ld", &own), std::sscanf(line, "RssFile: %ld", &file);
        if (status) std::fclose(status);
    }
};
struct Version {
    uint16_t major, minor, patch, reserved;
};
} // namespace

int main(int count, char** arguments) {
    static constexpr struct {
        const char *file, *function;
    } dlls[] = {{"libxell.dll", "xellGetVersion"}, {"libxess.dll", "xessGetVersion"}, {"libxess_fg.dll", "xefgSwapChainGetVersion"}};
    const std::filesystem::path folder = count > 1 ? arguments[1] : ".";
    for (auto& dll : dlls)
        if (!std::filesystem::exists(folder / dll.file)) return std::printf("no %s in %s\n", dll.file, folder.c_str()), 77;
    bool all = true;
    for (auto& [file, function] : dlls) {
        const Memory before;
        const auto start = std::chrono::steady_clock::now();
        auto module = host::load((folder / file).c_str());
        const std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;
        Version version{};
        const auto ask = module ? reinterpret_cast<int MSABI (*)(Version*)>(host::symbol(module, function)) : nullptr;
        if (!ask || host::call(-1, ask, &version) < 0) {
            std::printf("%s: not available\n", file);
            all = false;
            continue;
        }
        const Memory after;
        std::printf("%s %u.%u.%u: loaded in %.2f ms, %.1f MB of its own and %.1f MB of the file in memory\n", file, version.major, version.minor,
                    version.patch, time.count(), (after.own - before.own) / 1024.0, (after.file - before.file) / 1024.0);
    }
    return !all;
}
