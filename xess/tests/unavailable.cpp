// Without a GPU, a driver, vkd3d-proton or Intel's DLL there is a reason and no crash. Needs none of them.
#include "../d3d12.hpp"
#include "../frame_generation.hpp"

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unistd.h>

using namespace sotr;

namespace {
// A game whose Vulkan answers, on a GPU that no driver in this process knows.
VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice, VkPhysicalDeviceProperties2* out) {
    std::strcpy(out->properties.deviceName, "Test GPU");
    std::memset(static_cast<VkPhysicalDeviceIDProperties*>(out->pNext)->deviceUUID, 0x5a, VK_UUID_SIZE);
}
VKAPI_ATTR void VKAPI_CALL memory(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* out) { *out = {}; }
VKAPI_ATTR void VKAPI_CALL uncalled() { assert(false); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instanceProc(VkInstance, const char* name) {
    if (!std::strcmp(name, "vkGetPhysicalDeviceProperties2")) return reinterpret_cast<PFN_vkVoidFunction>(properties);
    return reinterpret_cast<PFN_vkVoidFunction>(memory);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL noInstanceProc(VkInstance, const char*) { return nullptr; }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char*) { return uncalled; }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL noSharing(VkDevice, const char* name) { return std::strstr(name, "FdKHR") ? nullptr : uncalled; }

void refused(const char* what, const Device& game, const char* library) {
    std::string why;
    assert(!D3d12::create(game, library, why) && !why.empty());
    std::printf("%s: %s\n", what, why.c_str());
}
void failed(const char* what, const char* folder) {
    // Such a context is never used: the DLL or D3D12 is missing before anybody asks for it.
    FrameGeneration fg(nullptr, reinterpret_cast<_xell_context_handle_t*>(1), folder, {1920, 1080}, {960, 540}, true, 60);
    fg.skip(1);
    for (int i = 0; i < 5000 && fg.state() == FrameGeneration::State::Starting; i++) usleep(1000);
    assert(fg.state() == FrameGeneration::State::Failed && *fg.reason() && !fg.acquire());
    std::printf("%s: %s\n", what, fg.reason());
    assert(fg.finish());
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    Device game{};
    game.instanceProc = instanceProc;
    game.deviceProc = deviceProc;
    refused("no vkd3d-proton", game, "/nowhere/libvkd3d-proton-d3d12core.so");
    refused("some other library", game, "libm.so.6");
    auto old = game;
    old.instanceProc = noInstanceProc;
    refused("old Vulkan", old, argv[1]);
    old = game;
    old.deviceProc = noSharing;
    refused("no shared memory", old, argv[1]);
    refused("no driver for the GPU", game, argv[1]);

    failed("no DLL", "/nowhere");
    char folder[] = "/tmp/xess-test-XXXXXX";
    assert(mkdtemp(folder));
    const auto broken = std::string(folder) + "/libxess_fg.dll";
    std::ofstream(broken) << "MZ, but not a DLL";
    failed("broken DLL", folder);
    unlink(broken.c_str());
    rmdir(folder);
}
