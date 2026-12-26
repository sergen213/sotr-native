#pragma once
#include <volk.h>
#include <vulkan/vk_layer.h>
#include <cstdint>

namespace sotr {
struct Device {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instanceProc;
    PFN_vkGetDeviceProcAddr deviceProc;
    PFN_vkSetDeviceLoaderData setLoaderData;
    uint32_t cutouts; // Combined image samplers available to each ray pass.
    bool geometry; // Geometry shaders may store to buffers.
    VkExtent2D outputExtent{};
};
struct Image {
    VkImage image{};
    VkImageView view{};
    VkExtent2D size{};
    VkFormat format{};
    VkImageLayout layout{};
};
struct Camera {
    float jitterX, jitterY, nearPlane, farPlane, verticalFov;
    bool reversed;
};
struct TemporalFrame {
    Image color, velocity, depth;
    Camera camera;
    VkExtent2D outputSize;
    uint64_t serial;
    bool generate;
    bool directColor;
    unsigned upscaler; // As upscaler(), never Off.
};
struct Output {
    Image upscaled, generated;
};
Output temporal(const Device&, VkCommandBuffer, const TemporalFrame&);
void destroyTemporal();

constexpr uint32_t shadowCascades = 4;
constexpr uint32_t maxCutoutTextures = 96;
struct ShadowMaterials {
    VkDescriptorBufferInfo vertices{}, draws{};
    VkDescriptorImageInfo textures[maxCutoutTextures]{};
    uint32_t textureLimit{}, textureCount{}, drawCount{}, offsets[shadowCascades]{};
};
// A local light as its rays see it, in world space and cm.
struct Lamp {
    float position[3]{}, range{}, axis[3]{}, slope{}, cone[3]{}, known{}; // Zero: not readable.
};
struct ShadowFrame {
    Image depth, mask;
    VkImage atlas;
    VkDescriptorBufferInfo constants[2];
    VkCompareOp compare;
    uint32_t maskLayer;
    VkAccelerationStructureKHR scene;
    uint32_t meshStep;
    uint32_t tracedLayers, completeLayers;
    const ShadowMaterials* materials;
    VkDescriptorBufferInfo filter{}, history{}, lists{};
    VkCommandPool commandPool{};
    uint64_t recording{};
    Lamp lamp{};
};
void shadows(const Device&, VkCommandBuffer, uint64_t frame, uint32_t cascades, ShadowFrame&);
void localShadows(const Device&, VkCommandBuffer, const ShadowFrame&, const VkDescriptorBufferInfo& records);
// Before the lamps of a frame: remember which pixels belong to something that moves on its own.
bool markMoving(const Device&, VkCommandBuffer, const Image& stencil);
void releaseShadowTextures(VkCommandPool, uint32_t count, const VkCommandBuffer*);
void prepareShadows(const Device&); // Compile in the background. Cheap once started.
void destroyShadows();

constexpr bool canCopyGeneratedFrame(const VkSwapchainCreateInfoKHR& swap) {
    return (swap.imageFormat == VK_FORMAT_B8G8R8A8_UNORM || swap.imageFormat == VK_FORMAT_R8G8B8A8_UNORM) &&
           (swap.imageUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}
bool captureHud(const Device&, VkCommandBuffer, const Image& hud, const Image& lut, const Image& sceneOverlay,
                VkBuffer finalConstants, VkDeviceSize finalOffset, const Output&, VkFormat swapFormat);
VkResult present(const Device&, VkQueue, uint32_t family, const VkPresentInfoKHR&, const VkSwapchainCreateInfoKHR&,
                 const Output&, uint32_t surfaceMinImages, bool fgRequested);
PFN_vkVoidFunction presentationProc(const char*);
VkResult finishFrame(VkQueue); // Before endFrame().
VkResult drainPresentation();
// For anything released later than it was last used. Keep frameValue() while recording that use;
// once completed() says yes, the GPU has finished with it. Never blocks, any thread.
uint64_t frameValue();
bool completed(uint64_t frame);
void forgetPresentationDevice(VkDevice);
void sampleDisplayRefresh();
// Also sample display refresh without AMD hardware. Return marker availability.
bool installInputHook(const Device&, bool antiLag);
void markPresentation();
void removeInputHook();
void releaseSwapchainCopies(); // Only what belongs to the current swapchain.
void destroyPresentation();
}
