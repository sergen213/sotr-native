#include "memory.hpp"
#include "fsr4.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "sync.hpp"
#include "xess/super_resolution.hpp"
#include "prepare.comp.h"
#include "prepare_direct.comp.h"
#include <bit>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <yami_ffx_vulkan.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>

// Our copy of the frame interpolation shaders, see fsr3.patch.
extern "C" FfxErrorCode interpolationBlob(FfxEffect, FfxPass, FfxBindStage, uint32_t options, FfxShaderBlob*);
extern "C" FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect, FfxPass, FfxBindStage, uint32_t options, FfxShaderBlob*);

namespace sotr {
namespace {
using Clock = std::chrono::steady_clock;
constexpr VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
// Both upscaled formats hold linear scene RGB, before the game's display LUT. With 0..80 nits
// the SDK's scRGB conversion is identity; optical flow then encodes perceptual luma.
constexpr auto sceneTransfer = FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
constexpr float sceneNits = 80;

struct Failure {
    const char* operation;
    int code;
};

void check(int result, const char* operation) {
    if (result != 0) throw Failure{operation, result};
}
// Intel's codes above zero are warnings.
void checkXess(int result, const char* operation) {
    if (result < 0) throw Failure{operation, result};
}

bool same(VkExtent2D a, VkExtent2D b) {
    return a.width == b.width && a.height == b.height;
}

struct Texture {
    Image image;
    VkDeviceMemory memory{};
    FfxResource resource{};
};

struct Temporal {
    Device device;
    VkDescriptorSetLayout layout{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipelines[2]{};
    VkDescriptorPool pool{};
    VkDescriptorSet sets[FFX_MAX_QUEUED_FRAMES]{};
    uint32_t initializedBindings[FFX_MAX_QUEUED_FRAMES]{};
    unsigned nextSet{};

    Texture color, motion, depth, dilatedDepth, dilatedMotion, previousDepth, upscaled, generated;
    std::array<Texture*, 8> textures{&color, &motion, &depth, &dilatedDepth, &dilatedMotion,
                                     &previousDepth, &upscaled, &generated};
    std::unique_ptr<std::byte[]> upscaleScratch, generationScratch;
    std::unique_ptr<FfxFsr3UpscalerContext> scaler;
    Fsr4 fsr4;
    std::unique_ptr<Xess> xess;
    unsigned mode{};
    std::unique_ptr<FfxOpticalflowContext> flow;
    std::unique_ptr<FfxFrameInterpolationContext> interpolation;
    FfxInterface generation{};
    uint32_t sharedContext{};
    bool sharedCreated{};
    FfxResourceInternal flowVector{-1}, sceneChange{-1};

    Clock::time_point lastTime{};
    uint64_t lastSerial{}, generatedSerial{};
    bool history{}, lastReversed{}, failed{};
    FfxFsr3UpscalerDispatchDescription toGenerate{}; // What generate() needs of the frame that was upscaled last.
    unsigned generating{}; // The generator, until it has made all images of the frame.

    ~Temporal() {
        destroyGeneration();
        if (scaler) ffxFsr3UpscalerContextDestroy(scaler.get());
        const VkDevice vk = device.device;
        vkDestroyDescriptorPool(vk, pool, nullptr);
        for (auto pipeline : pipelines) vkDestroyPipeline(vk, pipeline, nullptr);
        vkDestroyPipelineLayout(vk, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(vk, layout, nullptr);
        for (auto* t : textures) destroyTexture(*t);
    }

    void destroyTexture(Texture& t) {
        vkDestroyImageView(device.device, t.image.view, nullptr);
        vkDestroyImage(device.device, t.image.image, nullptr);
        vkFreeMemory(device.device, t.memory, nullptr);
        t = {};
    }
    // The GPU has finished with it. The upscaler goes on.
    void destroyGeneration() {
        if (std::exchange(sharedCreated, false)) {
            for (auto* resource : {&flowVector, &sceneChange}) {
                if (resource->internalIndex >= 0) generation.fpDestroyResource(&generation, *resource, sharedContext);
                resource->internalIndex = -1;
            }
            generation.fpDestroyBackendContext(&generation, sharedContext);
        }
        if (interpolation) ffxFrameInterpolationContextDestroy(interpolation.get());
        if (flow) ffxOpticalflowContextDestroy(flow.get());
        interpolation.reset();
        flow.reset();
        generationScratch.reset();
        generating = NoGenerator;
        destroyTexture(generated);
        // Only FSR 3 also upscales with these.
        if (!scaler)
            for (auto* t : {&dilatedDepth, &dilatedMotion, &previousDepth}) destroyTexture(*t);
    }

    void createTexture(Texture& t, VkExtent2D size, VkFormat format, VkImageUsageFlags transfer, bool view) {
        const VkDevice vk = device.device;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {size.width, size.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer;
        auto& image = t.image;
        image.size = size;
        image.format = format;
        check(vkCreateImage(vk, &info, nullptr, &image.image), "create image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(vk, image.image, &req);
        t.memory = allocateMemory(device, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!t.memory) throw Failure{"allocate image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY};
        check(vkBindImageMemory(vk, image.image, t.memory, 0), "bind image memory");
        if (view) {
            VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            iv.image = image.image;
            iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
            iv.format = format;
            iv.subresourceRange = colorRange;
            check(vkCreateImageView(vk, &iv, nullptr, &image.view), "create image view");
        }
        // The SDK transitions read inputs to SRV and restores every external resource to its supplied state.
        t.resource = ffxGetResourceVK(image.image, ffxGetImageResourceDescriptionVK(image.image, info),
                                      nullptr, FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    void createPrepareDescriptors() {
        const VkDevice vk = device.device;
        VkDescriptorSetLayoutBinding bindings[6]{};
        for (uint32_t i = 0; i < 6; ++i) {
            const auto type = i % 2 == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[i] = {i, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.bindingCount = 6;
        setInfo.pBindings = bindings;
        check(vkCreateDescriptorSetLayout(vk, &setInfo, nullptr, &layout), "prepare descriptor layout");
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(vk, &pl, nullptr, &pipelineLayout), "prepare pipeline layout");

        constexpr uint32_t count = FFX_MAX_QUEUED_FRAMES;
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * count},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * count}};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = count;
        pi.poolSizeCount = 2;
        pi.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(vk, &pi, nullptr, &pool), "prepare descriptor pool");
        std::array<VkDescriptorSetLayout, count> layouts;
        layouts.fill(layout);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = count;
        ai.pSetLayouts = layouts.data();
        check(vkAllocateDescriptorSets(vk, &ai, sets), "prepare descriptor sets");
    }

    void createPreparePipeline(bool direct) {
        const VkDevice vk = device.device;
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = direct ? sizeof(prepare_direct) : sizeof(prepare);
        moduleInfo.pCode = direct ? prepare_direct : prepare;
        VkShaderModule module{};
        check(vkCreateShaderModule(vk, &moduleInfo, nullptr, &module), "prepare shader");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = pipelineLayout;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        auto result = vkCreateComputePipelines(vk, VK_NULL_HANDLE, 1, &ci, nullptr, &pipelines[direct]);
        vkDestroyShaderModule(vk, module, nullptr);
        check(result, "prepare pipeline");
        if (!direct) createTexture(color, motion.image.size, VK_FORMAT_R16G16B16A16_SFLOAT, 0, true);
    }

    FfxInterface backend(std::unique_ptr<std::byte[]>& scratch, size_t contexts) {
        VkDeviceContext context{device.device, device.physical, yami_ffx_device_proc};
        const size_t bytes = ffxGetScratchMemorySizeVK(device.physical, contexts);
        scratch = std::make_unique<std::byte[]>(bytes);
        FfxInterface api{};
        check(ffxGetInterfaceVK(&api, ffxGetDeviceVK(&context), scratch.get(), bytes, contexts), "Vulkan backend");
        yami_ffx_clamp_capabilities(api);
        api.fpGetPermutationBlobByIndex = [](FfxEffect effect, FfxPass pass, FfxBindStage stage, uint32_t options, FfxShaderBlob* out) {
            return (effect == FFX_EFFECT_FRAMEINTERPOLATION ? interpolationBlob : ffxGetPermutationBlobByIndex)(effect, pass, stage, options, out);
        };
        return api;
    }

    void createIntermediates(VkExtent2D render) {
        // FSR clears the shared textures with vkCmdClearColorImage.
        createTexture(dilatedDepth, render, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
        createTexture(dilatedMotion, render, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
        createTexture(previousDepth, render, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
    }

    void createUpscaler(VkExtent2D render, VkExtent2D display, unsigned upscaler) {
        mode = upscaler;
        const bool useFsr4 = mode == Fsr4Int8 || mode == Fsr4Lite;
        createPrepareDescriptors();
        createTexture(motion, render, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true);
        createTexture(depth, render, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true);
        // Match the native float resolve or the scaled RGBA8 target, never clamp before reconstruction.
        const auto outputFormat = same(render, display) ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
        createTexture(upscaled, display, outputFormat, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, true);
        if (useFsr4) {
            check(fsr4.create(device, render, display, mode == Fsr4Lite), "create FSR 4.1.2 upscaler");
            return;
        }
        if (mode == XessUpscaler) {
            Device shared = device;
            shared.deviceProc = sharedDeviceProc;
            xess = std::make_unique<Xess>();
            const QuietQueue quiet(device.device);
            checkXess(xess->create(shared, render, display), "create XeSS upscaler");
            return;
        }
        createIntermediates(render);
        FfxFsr3UpscalerContextDescription desc{};
        desc.backendInterface = backend(upscaleScratch, FFX_FSR3UPSCALER_CONTEXT_COUNT);
        desc.maxRenderSize = {render.width, render.height};
        desc.maxUpscaleSize = {display.width, display.height};
        // FSR handles compression and expansion within accumulation, as the stock TAA/resolve pair does.
        desc.flags = FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE;
        auto context = std::make_unique_for_overwrite<FfxFsr3UpscalerContext>();
        check(ffxFsr3UpscalerContextCreate(context.get(), &desc), "create FSR 3.1 upscaler");
        scaler = std::move(context);
    }

    void createGeneration(VkExtent2D render, VkExtent2D display) {
        // Only FSR 3 needs these for upscaling itself. Allocate before prepareInputs transitions new images.
        if (!scaler) createIntermediates(render);
        const auto outputFormat = upscaled.image.format;
        // FI stores the inpainting weight in alpha; the native packed RGB history has no alpha.
        const auto generatedFormat = outputFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32
            ? VK_FORMAT_R16G16B16A16_SFLOAT : outputFormat;
        createTexture(generated, display, generatedFormat, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, true);
        generation = backend(generationScratch, FFX_OPTICALFLOW_CONTEXT_COUNT + FFX_FRAMEINTERPOLATION_CONTEXT_COUNT + 1);
        FfxOpticalflowContextDescription of{};
        of.backendInterface = generation;
        of.resolution = {display.width, display.height};
        auto optical = std::make_unique_for_overwrite<FfxOpticalflowContext>();
        check(ffxOpticalflowContextCreate(optical.get(), &of), "create optical flow");
        flow = std::move(optical);
        FfxFrameInterpolationContextDescription fi{};
        fi.backendInterface = generation;
        fi.maxRenderSize = {render.width, render.height};
        fi.displaySize = {display.width, display.height};
        fi.backBufferFormat = fi.previousInterpolationSourceFormat = ffxGetSurfaceFormatVK(outputFormat);
        auto context = std::make_unique_for_overwrite<FfxFrameInterpolationContext>();
        check(ffxFrameInterpolationContextCreate(context.get(), &fi), "create frame interpolation");
        interpolation = std::move(context);
        check(generation.fpCreateBackendContext(&generation, FFX_EFFECT_SHAREDRESOURCES, nullptr, &sharedContext),
              "create shared optical flow context");
        sharedCreated = true;
        FfxOpticalflowSharedResourceDescriptions outputs{};
        check(ffxOpticalflowGetSharedResourceDescriptions(flow.get(), &outputs), "optical flow descriptions");
        check(generation.fpCreateResource(&generation, &outputs.opticalFlowVector, sharedContext, &flowVector), "flow vector");
        check(generation.fpCreateResource(&generation, &outputs.opticalFlowSCD, sharedContext, &sceneChange), "scene change");
    }

    const Image& prepareInputs(VkCommandBuffer cmd, const TemporalFrame& frame) {
        // The SDK creates a full-image view and transitions every mip and layer, not just the bound view.
        const auto& source = frame.color;
        const bool direct = frame.directColor && (source.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                                                  source.layout == VK_IMAGE_LAYOUT_GENERAL);
        if (!pipelines[direct]) createPreparePipeline(direct);
        VkImageMemoryBarrier2 initial[8];
        uint32_t count = 0;
        for (auto* t : textures) {
            auto& img = t->image;
            if (!img.image || img.layout == VK_IMAGE_LAYOUT_GENERAL) continue;
            img.layout = VK_IMAGE_LAYOUT_GENERAL;
            initial[count++] = imageBarrier(img.image, VK_IMAGE_LAYOUT_UNDEFINED, img.layout, untouched, effectUse);
        }
        // The game already made the TAA inputs visible to compute. Only our history and the
        // previous frame's compute/transfer consumers need to finish before we reuse the images.
        // FSR 4 and XeSS alone use nothing but compute, and naming copies would make the GPU wait for its pixel work too.
        const bool computeOnly = !scaler && !interpolation;
        const auto reuse = computeOnly ? memoryBarrier(computeWrite, computeRead | computeWrite) : memoryBarrier(effectWrite, effectUse);
        barrier(cmd, {&reuse, 1}, {initial, count});

        const auto set = sets[nextSet];
        const Image* images[]{&frame.velocity, &motion.image, &frame.depth, &depth.image, &source, &color.image};
        const uint32_t bindingCount = direct ? 4 : 6;
        // Odd bindings are our permanent storage views. Initialize each retired set
        // once, extending it if the fallback color image is needed later.
        auto& initialized = initializedBindings[nextSet];
        const uint32_t stride = initialized < bindingCount ? 1 : 2;
        initialized = std::max(initialized, bindingCount);
        nextSet = (nextSet + 1) % FFX_MAX_QUEUED_FRAMES;
        VkDescriptorImageInfo views[6]{};
        VkWriteDescriptorSet writes[6]{};
        uint32_t writeCount = 0;
        for (uint32_t i = 0; i < bindingCount; i += stride) {
            views[i] = {VK_NULL_HANDLE, images[i]->view, images[i]->layout};
            auto& write = writes[writeCount++];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = set;
            write.dstBinding = i;
            write.descriptorCount = 1;
            write.descriptorType = i % 2 == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            write.pImageInfo = &views[i];
        }
        vkUpdateDescriptorSets(device.device, writeCount, writes, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[direct]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
        const uint32_t reversed = frame.camera.reversed;
        vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(reversed), &reversed);
        vkCmdDispatch(cmd, (source.size.width + 7) / 8, (source.size.height + 7) / 8, 1);
        return direct ? source : color.image;
    }

    FfxResource fsr3Color(const Image& source) const {
        if (source.image == color.image.image) return color.resource;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = source.format;
        info.extent = {source.size.width, source.size.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        const auto state = source.layout == VK_IMAGE_LAYOUT_GENERAL ? FFX_RESOURCE_STATE_GENERIC_READ
                                                                   : FFX_RESOURCE_STATE_COMPUTE_READ;
        return ffxGetResourceVK(source.image, ffxGetImageResourceDescriptionVK(source.image, info), nullptr, state);
    }

    // Once per rendered frame. Both images between it and the one before use the result.
    void prepareGeneration(const FfxFsr3UpscalerDispatchDescription& up, uint64_t serial, bool reset) {
        // Only FSR 3 exports the dilated inputs and reconstructed depth.
        if (!scaler) {
            FfxFrameInterpolationPrepareDescription prep{};
            prep.commandList = up.commandList;
            prep.renderSize = up.renderSize;
            prep.jitterOffset = up.jitterOffset;
            prep.motionVectorScale = up.motionVectorScale;
            prep.frameTimeDelta = up.frameTimeDelta;
            prep.cameraNear = up.cameraNear;
            prep.cameraFar = up.cameraFar;
            prep.viewSpaceToMetersFactor = up.viewSpaceToMetersFactor;
            prep.cameraFovAngleVertical = up.cameraFovAngleVertical;
            prep.depth = up.depth;
            prep.motionVectors = up.motionVectors;
            prep.frameID = serial;
            prep.dilatedDepth = up.dilatedDepth;
            prep.dilatedMotionVectors = up.dilatedMotionVectors;
            prep.reconstructedPrevDepth = up.reconstructedPrevNearestDepth;
            check(ffxFrameInterpolationPrepare(interpolation.get(), &prep), "prepare frame interpolation");
        }

        FfxOpticalflowDispatchDescription of{};
        of.commandList = up.commandList;
        of.color = up.output;
        of.color.description.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        of.opticalFlowVector = generation.fpGetResource(&generation, flowVector);
        of.opticalFlowSCD = generation.fpGetResource(&generation, sceneChange);
        of.reset = reset;
        of.backbufferTransferFunction = sceneTransfer;
        of.minMaxLuminance = {0.f, sceneNits};
        check(ffxOpticalflowContextDispatch(flow.get(), &of), "dispatch optical flow");
        if (profileLevel()) profileEffect(static_cast<VkCommandBuffer>(up.commandList), "companion: optical flow");
    }

    void interpolate(const FfxFsr3UpscalerDispatchDescription& up, uint64_t serial, bool reset, float at, bool last) {
        FfxFrameInterpolationDispatchDescription fi{};
        fi.commandList = up.commandList;
        fi.displaySize = up.upscaleSize;
        fi.renderSize = up.renderSize;
        fi.currentBackBuffer = up.output;
        fi.currentBackBuffer.description.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        fi.output = generated.resource;
        fi.interpolationRect = {0, 0, int(fi.displaySize.width), int(fi.displaySize.height)};
        // Re-query after optical flow: the first import consumed the undefined-layout flags.
        fi.opticalFlowVector = generation.fpGetResource(&generation, flowVector);
        fi.opticalFlowSceneChangeDetection = generation.fpGetResource(&generation, sceneChange);
        fi.opticalFlowBlockSize = 8;
        fi.opticalFlowScale = {1.f / float(fi.displaySize.width), 1.f / float(fi.displaySize.height)};
        fi.cameraNear = up.cameraNear;
        fi.cameraFar = up.cameraFar;
        fi.cameraFovAngleVertical = up.cameraFovAngleVertical;
        fi.viewSpaceToMetersFactor = up.viewSpaceToMetersFactor;
        fi.frameTimeDelta = up.frameTimeDelta;
        fi.reset = reset;
        fi.backBufferTransferFunction = sceneTransfer;
        fi.minMaxLuminance[1] = sceneNits;
        fi.frameID = serial;
        fi.interpolationTime = at;
        fi.lastImage = last;
        fi.dilatedDepth = up.dilatedDepth;
        fi.dilatedMotionVectors = up.dilatedMotionVectors;
        fi.reconstructedPrevDepth = up.reconstructedPrevNearestDepth;
        fi.dilatedDepth.description.usage = fi.dilatedMotionVectors.description.usage =
            fi.reconstructedPrevDepth.description.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        check(ffxFrameInterpolationDispatch(interpolation.get(), &fi), "dispatch frame interpolation");
    }

    // Behind the scene, in a command buffer of its own. No image after a restart of the history.
    Image generateFrame(VkCommandBuffer cmd, float at) {
        if (!generating) return {};
        const auto inputs = memoryBarrier(effectWrite, effectUse);
        barrier(cmd, {&inputs, 1}, {});
        toGenerate.commandList = ffxGetCommandListVK(cmd);
        if (generatedSerial != lastSerial) {
            // After a menu both histories need one frame before there is anything between two.
            toGenerate.reset |= generatedSerial + 1 != lastSerial;
            generatedSerial = lastSerial;
            prepareGeneration(toGenerate, lastSerial, toGenerate.reset);
        }
        const bool last = at == generatedTimes(generating).back();
        interpolate(toGenerate, lastSerial, toGenerate.reset, at, last);
        if (last) generating = NoGenerator;
        if (profileLevel()) profileEffect(cmd, "companion: frame interpolation");
        return toGenerate.reset ? Image{} : generated.image;
    }

    Output dispatch(VkCommandBuffer cmd, const TemporalFrame& frame) {
        const auto render = frame.color.size;
        const auto display = frame.outputSize;
        if (madeByFsr(frame.generator) && !interpolation) createGeneration(render, display);
        FfxFsr3UpscalerDispatchDescription up{};
        up.commandList = ffxGetCommandListVK(cmd);
        const auto& preparedColor = prepareInputs(cmd, frame);
        if (profileLevel()) profileEffect(cmd, "companion: upscaler inputs");
        const auto now = Clock::now();
        const bool reset = !history || frame.serial != lastSerial + 1 || frame.camera.reversed != lastReversed;
        up.depth = depth.resource;
        up.motionVectors = motion.resource;
        // The SDK otherwise creates and retires an unused storage view per input per dispatch.
        up.depth.description.usage = up.motionVectors.description.usage = FFX_RESOURCE_USAGE_READ_ONLY;
        up.dilatedDepth = dilatedDepth.resource;
        up.dilatedMotionVectors = dilatedMotion.resource;
        up.reconstructedPrevNearestDepth = previousDepth.resource;
        up.output = upscaled.resource;
        up.jitterOffset = {frame.camera.jitterX, frame.camera.jitterY};
        up.motionVectorScale = {float(render.width), float(render.height)};
        up.renderSize = {render.width, render.height};
        up.upscaleSize = {display.width, display.height};
        up.frameTimeDelta = reset ? 1000.f / 60.f :
            std::clamp(std::chrono::duration<float, std::milli>(now - lastTime).count(), 0.1f, 1000.f);
        up.preExposure = 1.f;
        up.reset = reset;
        up.cameraNear = frame.camera.nearPlane;
        up.cameraFar = frame.camera.farPlane;
        up.cameraFovAngleVertical = frame.camera.verticalFov;
        up.viewSpaceToMetersFactor = 1.f;
        if (fsr4) {
            check(fsr4.dispatch(cmd, frame, preparedColor, depth.image, motion.image, upscaled.image, up.frameTimeDelta, reset),
                  "dispatch FSR 4.1.2 upscaler");
        } else if (xess) {
            checkXess(xess->dispatch(cmd, frame, preparedColor, depth.image, motion.image, upscaled.image, reset), "dispatch XeSS upscaler");
            if (!history) std::fprintf(stderr, "[SOTR] Upscaler dispatched: XeSS %s\n", Xess::version());
        } else {
            up.color = fsr3Color(preparedColor);
            up.color.description.usage = FFX_RESOURCE_USAGE_READ_ONLY;
            check(ffxFsr3UpscalerContextDispatch(scaler.get(), &up), "dispatch FSR 3.1 upscaler");
            if (!history) std::fprintf(stderr, "[SOTR] Upscaler dispatched: FSR 3.1.4\n");
        }
        if (profileLevel()) profileEffect(cmd, fsr4 ? "companion: FSR 4" : xess ? "companion: XeSS" : "companion: FSR 3");
        generating = madeByFsr(frame.generator) ? frame.generator : unsigned(NoGenerator);
        if (generating) toGenerate = up;

        // onScale and generateFrame issue the transfer-read and compute-read barriers at first use.
        history = true;
        lastTime = now;
        lastSerial = frame.serial;
        lastReversed = frame.camera.reversed;
        return {upscaled.image, depth.image, motion.image, reset, frame.generator};
    }
};

// Only destroyTemporal, called by the host after idle, releases Vulkan resources.
Temporal* active{};

PFN_vkVoidFunction VKAPI_PTR downstream(VkInstance instance, const char* name) {
    const Device& d = active->device;
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(d.deviceProc);
    if (!std::strcmp(name, "vkCreateBuffer")) return d.deviceProc(d.device, name);
    return d.instanceProc(instance, name);
}
} // namespace

Output temporal(const Device& device, VkCommandBuffer cmd, const TemporalFrame& frame) {
    const auto render = frame.color.size;
    if (!frame.color.view || !frame.velocity.view || !frame.depth.view || !render.width || !render.height ||
        !same(render, frame.velocity.size) || !same(render, frame.depth.size) ||
        render.width > frame.outputSize.width || render.height > frame.outputSize.height) return {};
    try {
        if (!active) {
            active = new Temporal{};
            active->device = device;
            if (!yami_ffx_load_vulkan(downstream, device.instance))
                throw Failure{"load downstream Vulkan functions", VK_ERROR_INITIALIZATION_FAILED};
            active->createUpscaler(render, frame.outputSize, frame.upscaler);
        }
        // The host retires the previous context at idle on a resize or upscaler change.
        if (active->failed || active->mode != frame.upscaler ||
            !same(active->motion.image.size, render) || !same(active->upscaled.image.size, frame.outputSize))
            return {};
        return active->dispatch(cmd, frame);
    } catch (const Failure& e) {
        std::fprintf(stderr, "[sotr-native] %s failed (%d); %s\n", e.operation, e.code,
                     frame.upscaler == Fsr3 ? "disabling temporal processing until teardown" : "using FSR 3.1.4 for this session");
    } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "[sotr-native] out of memory initializing FidelityFX\n");
    }
    // A failed SDK dispatch may already be recorded. Keep its resources alive until device idle.
    if (active) active->failed = true;
    if (frame.upscaler != Fsr3) withdraw(Upscaling, frame.upscaler);
    return {};
}

Image generate(VkCommandBuffer cmd, float at) {
    if (!active || active->failed) return {};
    try {
        return active->generateFrame(cmd, at);
    } catch (const Failure& e) {
        std::fprintf(stderr, "[sotr-native] %s failed (%d); disabling temporal processing until teardown\n", e.operation, e.code);
    }
    active->failed = true;
    return {};
}

void destroyGeneration() {
    if (active) active->destroyGeneration();
}

void destroyTemporal() {
    delete active;
    active = nullptr;
}
} // namespace sotr
