#include "super_resolution.hpp"
#include "host.hpp"
#include "root_signature.hpp"
#include "vulkan_abi.hpp"
#include "../sync.hpp"

#include <xess/xess_vk.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace sotr {
namespace {
// Intel's headers describe the functions, the DLL has them with Microsoft's calling convention.
template <class> struct Entry;
template <class R, class... A> struct Entry<R(A...)> {
    R(MSABI* address)(A...);
    R operator()(std::type_identity_t<A>... args) const { return host::call(XESS_RESULT_ERROR_UNKNOWN, address, args...); }
};
#define FUNCTIONS(X) \
    X(xessGetVersion) X(xessVKGetRequiredInstanceExtensions) X(xessVKGetRequiredDeviceExtensions) X(xessVKGetRequiredDeviceFeatures) \
    X(xessVKCreateContext) X(xessDestroyContext) X(xessSetLoggingCallback) X(xessGetOptimalInputResolution) X(xessVKBuildPipelines) \
    X(xessGetPipelineBuildStatus) X(xessVKInit) X(xessSetVelocityScale) X(xessVKExecute)
struct {
#define X(name) Entry<decltype(::name)> name;
    FUNCTIONS(X)
#undef X
    char version[24];
} dll;

// Of the DLL's own threads too.
MSABI void log(const char* message, xess_logging_level_t level) {
    std::fprintf(stderr, "[SOTR] XeSS %s: %s\n", level >= XESS_LOGGING_LEVEL_WARNING ? "warns" : "says", message);
}

void bind(const Device& device) { bindVulkan(device.instance, device.device, device.instanceProc, device.deviceProc, device.setLoaderData); }

// Measured with tools/upscale.cpp. No flag: colour is linear and may exceed 1, motion has the size of
// the input and no jitter in it, near is 0 in the depth of prepare.comp. Exposure hardly matters: the
// result is as good for a scene 30 times darker or 100 times brighter, so there is no need to pay for
// the automatic one.
constexpr uint32_t flags = XESS_INIT_FLAG_NONE;
constexpr float exposure = 1;
} // namespace

bool Xess::load(const char* folder) {
    static const bool loaded = [&] {
        host::provide(vulkanExports());
        host::provide(rootSignatureExports());
        auto* module = host::load((std::string(folder) + "/libxess.dll").c_str());
        if (!module) return false;
        bool complete = true;
#define X(name) complete &= (dll.name.address = reinterpret_cast<decltype(dll.name.address)>(host::symbol(module, #name))) != nullptr;
        FUNCTIONS(X)
#undef X
        xess_version_t version{};
        if (!complete || dll.xessGetVersion(&version) < 0) {
            std::fprintf(stderr, "[SOTR] XeSS: %s/libxess.dll is not a version that we know\n", folder);
            return false;
        }
        std::snprintf(dll.version, sizeof(dll.version), "%u.%u.%u", version.major, version.minor, version.patch);
        return true;
    }();
    return loaded;
}

const char* Xess::version() { return dll.version; }

int Xess::needs(const Device& device, Needs& needs) {
    if (!dll.version[0]) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
    bind(device);
    const auto list = [](auto& into, auto ask) {
        uint32_t count = 0;
        const char* const* names = nullptr;
        const int result = ask(&count, &names);
        into = {names, count};
        return result;
    };
    int result = list(needs.instanceExtensions, [&](auto... out) { return dll.xessVKGetRequiredInstanceExtensions(out..., &needs.apiVersion); });
    if (result >= 0)
        result = list(needs.deviceExtensions, [&](auto... out) { return dll.xessVKGetRequiredDeviceExtensions(device.instance, device.physical, out...); });
    void* features = nullptr;
    if (result >= 0) result = dll.xessVKGetRequiredDeviceFeatures(device.instance, device.physical, &features);
    needs.features = features;
    return result;
}

Xess::~Xess() {
    if (uploader.joinable()) uploader.join();
    if (context) dll.xessDestroyContext(context);
}

int Xess::open(const Device& device) {
    if (context) return 0;
    if (!dll.version[0]) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
    bind(device);
    const int result = dll.xessVKCreateContext(device.instance, device.physical, device.device, &context);
    if (result < 0) context = nullptr;
    else dll.xessSetLoggingCallback(context, tracingXess() ? XESS_LOGGING_LEVEL_DEBUG : XESS_LOGGING_LEVEL_WARNING,
                                    reinterpret_cast<xess_app_log_callback_t>(log));
    return result;
}

int Xess::sizes(VkExtent2D output, Quality quality, Sizes& sizes) const {
    if (!context) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    const xess_2d_t size{output.width, output.height};
    xess_2d_t best{}, smallest{}, largest{};
    const int result = dll.xessGetOptimalInputResolution(context, &size, xess_quality_settings_t(quality), &best, &smallest, &largest);
    sizes = {{best.x, best.y}, {smallest.x, smallest.y}, {largest.x, largest.y}};
    return result;
}

int Xess::create(const Device& device, VkExtent2D from, VkExtent2D to) {
    if (state != Closed) return XESS_RESULT_ERROR_WRONG_CALL_ORDER;
    int result = open(device);
    if (result < 0) return result;
    render = from, output = to;
    result = dll.xessVKBuildPipelines(context, VK_NULL_HANDLE, false, flags);
    state = result < 0 ? Failed : Building;
    return result;
}

int Xess::ready() {
    if (state == Uploading) {
        if (!uploaded.load(std::memory_order_acquire)) return 0;
        uploader.join();
        state = uploadResult < 0 ? Failed : Ready;
        return uploadResult < 0 ? uploadResult : 1;
    }
    if (state != Building) return state == Ready ? 1 : XESS_RESULT_ERROR_UNINITIALIZED;
    const int result = dll.xessGetPipelineBuildStatus(context);
    if (result == XESS_RESULT_ERROR_OPERATION_IN_PROGRESS) return 0;
    if (result < 0) {
        state = Failed;
        return result;
    }
    // Never on the caller's thread: it waits for all the work that is already on the queue, and some of
    // that may itself wait for the caller to go on.
    state = Uploading;
    uploader = std::thread([this] {
        uploadResult = upload();
        uploaded.store(true, std::memory_order_release);
    });
    return 0;
}

int Xess::upload() {
    xess_vk_init_params_t init{};
    init.outputResolution = {output.width, output.height};
    init.initFlags = flags;
    // The strictest setting whose range has our size. The game rounds 1.7 down where Intel rounds up.
    for (int setting = XESS_QUALITY_SETTING_AA; setting >= XESS_QUALITY_SETTING_ULTRA_PERFORMANCE && !init.qualitySetting; --setting) {
        Sizes range;
        if (sizes(output, Quality(setting), range) >= 0 && render.width >= range.smallest.width && render.height >= range.smallest.height &&
            render.width <= range.largest.width && render.height <= range.largest.height)
            init.qualitySetting = xess_quality_settings_t(setting);
    }
    if (!init.qualitySetting) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    const int result = dll.xessVKInit(context, &init);
    return result < 0 ? result : dll.xessSetVelocityScale(context, float(render.width), float(render.height));
}

int Xess::dispatch(VkCommandBuffer cmd, const TemporalFrame& frame, const Image& color, const Image& depth, const Image& motion,
                   const Image& target, bool reset) {
    if (state != Ready) return XESS_RESULT_ERROR_UNINITIALIZED;
    // The DLL looks at the handles only.
    const auto fits = [](VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; };
    if (!fits(color.size, render) || !fits(depth.size, render) || !fits(motion.size, render) || !fits(target.size, output))
        return XESS_RESULT_ERROR_INVALID_ARGUMENT;

    constexpr auto readable = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageMemoryBarrier2 before[3], after[3];
    uint32_t count = 0;
    for (auto* image : {&color, &depth, &motion})
        if (image->layout != readable) {
            before[count] = imageBarrier(image->image, image->layout, readable, computeWrite, computeRead);
            after[count++] = imageBarrier(image->image, readable, image->layout, computeRead, computeRead);
        }
    if (count) barrier(cmd, {}, {before, count});

    const auto view = [](const Image& image) {
        return xess_vk_image_view_info{image.view, image.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, image.format, image.size.width, image.size.height};
    };
    xess_vk_execute_params_t run{};
    run.colorTexture = view(color);
    run.depthTexture = view(depth);
    run.velocityTexture = view(motion);
    run.outputTexture = view(target);
    // The DLL refuses more than half a pixel.
    run.jitterOffsetX = std::clamp(frame.camera.jitterX, -0.5f, 0.5f);
    run.jitterOffsetY = std::clamp(frame.camera.jitterY, -0.5f, 0.5f);
    run.exposureScale = exposure;
    run.resetHistory = reset;
    run.inputWidth = color.size.width;
    run.inputHeight = color.size.height;
    const int result = dll.xessVKExecute(context, cmd, &run);

    if (count) barrier(cmd, {}, {after, count});
    return result;
}
} // namespace sotr
