#include "engine.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace sotr {
namespace {
int matchingBuild(dl_phdr_info* info, size_t, void*) {
    if (info->dlpi_addr || *info->dlpi_name) return 0;
    constexpr unsigned char build[] = {0x55,0x59,0xbd,0x11,0xcf,0xb1,0xca,0xe5,0x34,0xd9,
                                       0x61,0xa0,0x60,0xa6,0x04,0x40,0xfb,0xe0,0x33,0x28};
    for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
        const auto& p = info->dlpi_phdr[i];
        if (p.p_type == PT_LOAD && p.p_flags == PF_R && p.p_vaddr == 0x400000 && p.p_filesz >= 0x30c + sizeof(build))
            return !std::memcmp(reinterpret_cast<const void*>(0x40030c), build, sizeof(build));
    }
    return 0;
}

// Feral's hidden preference DrawcallCountPerContext, read again for every draw list. Zero means 128:
// a busy frame then needs about 80 command buffers, and the GPU pays for restarting each one.
// With 2048 too few jobs share the recording and the render thread becomes the limit.
uint32_t* const drawsPerBuffer = reinterpret_cast<uint32_t*>(0x4833dbc);
constexpr uint32_t tunedDraws = 512;

// `if (modifier < 200) modifier = 200;` in the check of the display settings, in thousandths of the pixels.
// The low bytes of both constants, in one page.
uint8_t* const fewestPixels[] = {reinterpret_cast<uint8_t*>(0x17ffe0b), reinterpret_cast<uint8_t*>(0x17ffe10)};
} // namespace

bool knownGame() {
    static const bool known = dl_iterate_phdr(matchingBuild, nullptr);
    return known;
}

void tuneEngine(bool on) {
    if (!knownGame()) return;
    // Keep a value that the player set in the preferences file.
    uint32_t expected = on ? 0 : tunedDraws;
    if (__atomic_compare_exchange_n(drawsPerBuffer, &expected, on ? tunedDraws : 0, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && on)
        std::fprintf(stderr, "[SOTR] Engine: %u draws per command buffer\n", tunedDraws);
}

void allowSmallScales() {
    if (!knownGame()) return;
    const auto size = uintptr_t(sysconf(_SC_PAGESIZE));
    auto* page = reinterpret_cast<void*>(uintptr_t(fewestPixels[0]) & ~(size - 1));
    // Another thread may be running code of this page.
    if (mprotect(page, size, PROT_READ | PROT_WRITE | PROT_EXEC)) return;
    for (auto* constant : fewestPixels) *constant = 100;
    mprotect(page, size, PROT_READ | PROT_EXEC);
}
} // namespace sotr
