#include "fsr4.hpp"
#include "fsr4_notices.hpp"
#include "sync.hpp"

// The provider is private to this translation unit. Its layer adapter borrows our
// image views and uses the downstream Vulkan dispatch table, not libvulkan.
#define SOTR_FULL_INT8
#include "src/fsr4up.cpp"

namespace sotr {
static_assert(FFX_UPSCALER_VERSION == FFX_UPSCALER_MAKE_VERSION(4, 1, 2) && NET_COUNT == 2);

Fsr4::~Fsr4() {
    if (context) ffxDestroyContext(&context, nullptr);
}

int Fsr4::create(const Device& device, VkExtent2D render, VkExtent2D display, bool lite) {
    const GenNetId net = lite ? NET_LITE : NET_I8;
    // The provider selects its largest tensor allocation even for out-of-range sizes.
    const auto& bucket = *bucket_for(GEN_NETS[net], display.width, display.height);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(device.physical, &props);
    if (display.width > bucket.max_w || display.height > bucket.max_h ||
        bucket.scratch > props.limits.maxStorageBufferRange) return FFX_API_RETURN_NO_PROVIDER;

    LayerBackend backend{{{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK},
                          {device.device, device.physical, device.deviceProc}}, net};
    ffxCreateContextDescUpscaleVersion version{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend.desc.header},
                                               FFX_UPSCALER_VERSION};
    ffxCreateContextDescUpscale up{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &version.header}};
    up.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    up.maxRenderSize = {render.width, render.height};
    up.maxUpscaleSize = {display.width, display.height};
    return ffxCreateContext(&context, &up.header, nullptr);
}

int Fsr4::dispatch(VkCommandBuffer cmd, const TemporalFrame& frame, const Image& color, const Image& depth,
                   const Image& motion, const Image& output, float milliseconds, bool reset) {
    auto input = [](const Image& image) {
        FfxApiResource resource{};
        resource.resource = image.image;
        resource.state = image.layout == VK_IMAGE_LAYOUT_GENERAL ? FFX_API_RESOURCE_STATE_GENERIC_READ
                                                                 : FFX_API_RESOURCE_STATE_COMPUTE_READ;
        return resource;
    };
    LayerUpscale layer{{}, color.view, depth.view, motion.view, output.view};
    auto& up = layer.desc;
    up.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    up.commandList = cmd;
    up.color = input(color);
    up.depth = input(depth);
    up.motionVectors = input(motion);
    up.output.resource = output.image;
    up.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    up.renderSize = {color.size.width, color.size.height};
    up.upscaleSize = {output.size.width, output.size.height};
    up.motionVectorScale = {float(color.size.width), float(color.size.height)};
    up.jitterOffset = {frame.camera.jitterX, frame.camera.jitterY};
    up.frameTimeDelta = milliseconds;
    up.preExposure = 1.f;
    up.reset = reset;
    up.cameraNear = frame.camera.nearPlane;
    up.cameraFar = frame.camera.farPlane;
    up.cameraFovAngleVertical = frame.camera.verticalFov;
    up.viewSpaceToMetersFactor = 1.f;
    auto& provider = *static_cast<Context*>(context);
    const auto result = dispatch_upscale(provider, layer);
    if (result == FFX_API_RETURN_OK && provider.frames == 1)
        std::fprintf(stderr, "[SOTR] Upscaler dispatched: FSR 4.1.2 INT8 (%s) %ux%u -> %ux%u\n",
                     provider.net->amd_name, color.size.width, color.size.height, output.size.width, output.size.height);
    return result;
}
}
