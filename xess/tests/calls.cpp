#include "check.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// Everything in Intel's headers that answers without a graphics card. Without a context or a device, each
// function must say so with an error, also on 8 threads at once, and the versions must come out right.
namespace {
struct Library {
    const char* file;
    const char* version;
    std::vector<const char*> functions;
} const libraries[]{
    {"libxess.dll", "xessGetVersion", {
        "xessGetIntelXeFXVersion", "xessGetProperties", "xessGetInputResolution", "xessGetOptimalInputResolution", "xessGetJitterScale",
        "xessGetVelocityScale", "xessDestroyContext", "xessSetJitterScale", "xessSetVelocityScale", "xessSetExposureMultiplier",
        "xessGetExposureMultiplier", "xessSetMaxResponsiveMaskValue", "xessGetMaxResponsiveMaskValue", "xessSetLoggingCallback",
        "xessIsOptimalDriver", "xessForceLegacyScaleFactors", "xessGetPipelineBuildStatus", "xessVKGetRequiredInstanceExtensions",
        "xessVKGetRequiredDeviceExtensions", "xessVKGetRequiredDeviceFeatures", "xessVKCreateContext", "xessVKBuildPipelines",
        "xessVKInit", "xessVKGetInitParams", "xessVKExecute", "xessSelectNetworkModel", "xessStartDump", "xessGetProfilingData",
        "xessVKGetResourcesToDump",}},
    {"libxess_fg.dll", "xefgSwapChainGetVersion", {
        "xefgSwapChainGetProperties", "xefgSwapChainTagFrameConstants", "xefgSwapChainSetEnabled", "xefgSwapChainSetPresentId",
        "xefgSwapChainGetLastPresentStatus", "xefgSwapChainSetLoggingCallback", "xefgSwapChainDestroy", "xefgSwapChainSetLatencyReduction",
        "xefgSwapChainSetSceneChangeThreshold", "xefgSwapChainGetPipelineBuildStatus", "xefgSwapChainSetNumInterpolatedFrames",
        "xefgSwapChainSetUiCompositionState", "xefgSwapChainD3D12BuildPipelines", "xefgSwapChainD3D12GetProperties",
        "xefgSwapChainD3D12InitFromSwapChain", "xefgSwapChainD3D12InitFromSwapChainDesc", "xefgSwapChainD3D12GetSwapChainPtr",
        "xefgSwapChainD3D12TagFrameResource", "xefgSwapChainD3D12SetDescriptorHeap", "xefgSwapChainD3D12UpdateExternalHeapOnResize",
        "xefgSwapChainD3D12GetInitializationParameters", "xefgSwapChainEnableDebugFeature", "xefgSwapChainD3D12CreateContext",}},
    {"libxell.dll", "xellGetVersion", {
        "xellD3D12CreateContext", "xellAddMarkerData", "xellDestroyContext", "xellGetFramesReports", "xellGetSleepMode",
        "xellSetLoggingCallback", "xellSetSleepMode", "xellSleep",}},
};
constexpr int32_t escaped = 12345;

template <class F>
F* find(host::Module* module, const char* name) {
    auto found = host::symbol(module, name);
    if (!found) std::printf("no %s\n", name), std::exit(1);
    return reinterpret_cast<F*>(found);
}
void callAll(host::Module* module, const Library& library) {
    uint16_t version[4]{};
    CHECK(host::call(escaped, find<int32_t MSABI(uint16_t*)>(module, library.version), version) == 0 && version[0]);
    for (auto name : library.functions) {
        // All arguments are 0, in the integer registers and on the stack. None takes more than seven.
        auto function = find<int32_t MSABI(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(module, name);
        const int32_t result = host::call(escaped, function, 0, 0, 0, 0, 0, 0, 0);
        if (result != -4 && result != -8) std::printf("%s: %d\n", name, result), std::exit(1); // Invalid argument or context.
    }
}
} // namespace

int main(int count, char** arguments) {
    if (count < 2) return 77;
    std::vector<host::Module*> modules;
    for (auto& library : libraries) {
        const auto path = std::string(arguments[1]) + "/" + library.file;
        if (!std::filesystem::exists(path)) return 77;
        modules.push_back(host::load(path.c_str()));
        CHECK(modules.back());
    }
    auto all = [&] {
        for (size_t i = 0; i < modules.size(); i++) callAll(modules[i], libraries[i]);
    };
    all();
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) threads.emplace_back(all);
    for (auto& thread : threads) thread.join();

    // This one asks for vulkan-1.dll, which is not part of the host: a clean error is right without it.
    uint32_t extensions = 0, api = 0;
    const char* const* names = nullptr;
    auto required = find<int32_t MSABI(uint32_t*, const char* const**, uint32_t*)>(modules[0], "xessVKGetRequiredInstanceExtensions");
    const int32_t result = host::call(escaped, required, &extensions, &names, &api);
    std::printf("Vulkan: result %d, version %u.%u, %u instance extensions\n", result, api >> 22, api >> 12 & 1023, extensions);
    CHECK(result < 0 || (!result && api >> 22 && (!extensions || names)));
    std::puts("ok");
}
