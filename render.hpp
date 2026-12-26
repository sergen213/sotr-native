#pragma once
#include <volk.h>
#include <vulkan/vk_layer.h>
#include <chrono>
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
// The functions of the next layer, except that queues are shared with the presenter. For libraries that call Vulkan themselves.
PFN_vkVoidFunction VKAPI_PTR sharedDeviceProc(VkDevice, const char* name);
constexpr uint32_t mostGenerated = 3; // Images between two rendered ones.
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
    // Rows of matrices that multiply from the right, in cm. The projection has no jitter, and 0 is near.
    float view[16], projection[16];
};
struct TemporalFrame {
    Image color, velocity, depth;
    Camera camera;
    VkExtent2D outputSize;
    uint64_t serial;
    unsigned generator; // As generator(), Off while paused.
    bool directColor;
    unsigned upscaler; // As upscaler(), never Off.
};
struct Output {
    Image upscaled, depth, motion; // The last two as the upscaler got them.
    bool reset; // The frame before shows something else.
    unsigned generating; // The generator for the images between this frame and the last one. FSR: generate().
};
Output temporal(const Device&, VkCommandBuffer, const TemporalFrame&);
// The image of FSR at one of the generatedTimes(), for the frame upscaled last. Every frame that wants one gets all
// calls, in the order of the times. No view when there is nothing to show yet.
Image generate(VkCommandBuffer, float at);
void destroyGeneration(); // The GPU no longer uses it. Made again when a frame asks for it.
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
// What the game puts over the graded scene. Borrowed until the scene's fence.
struct Interface {
    Image hud, lut, overlay; // The overlay goes below the grading, if there is one.
    VkBuffer constants;
    VkDeviceSize offset;
    float gamma; // Also in the constants, which the game has overwritten when XeSS answers.
};
// Record frame generation for a frame of gameFrames whose interface the game has just drawn into `composite`.
void recordGeneration(const Device&, uint32_t family, uint64_t frame, VkCommandBuffer composite, const Interface&,
                      const Output&, const Camera&, VkFormat swapFormat);
enum class Generating { Off, Paused, On };
// Shows `frame` of gameFrames, or none, with the generated images in front if there are any.
VkResult present(const Device&, VkQueue, uint32_t family, const VkPresentInfoKHR&, const VkSwapchainCreateInfoKHR&,
                 uint64_t frame, uint32_t surfaceMinImages, Generating);
PFN_vkVoidFunction presentationProc(const char*);
// The worker, the game and libraries share one queue, so nobody may use it without going through here.
VkResult presentAlone(VkQueue, const VkPresentInfoKHR*);
VkResult waitForDevice(VkDevice);
VkResult finishFrame(VkQueue); // Before endFrame().
VkResult drainPresentation();
// For anything released later than it was last used. Keep frameValue() while recording that use;
// once completed() says yes, the GPU has finished with it. Never blocks, any thread.
uint64_t frameValue();
bool completed(uint64_t frame);
void forgetPresentationDevice(VkDevice);
void sampleDisplayRefresh();
uint32_t displayRefresh(); // In Hz, zero when unknown.
// Also sample display refresh without AMD hardware. Return marker availability.
bool installInputHook(const Device&, bool antiLag);
// After it: calls `begins` on the game's render thread before each frame is recorded. False when that place was not found.
bool countFrames(void (*begins)());
void removeInputHook();
void markPresentation(); // Before a present of the game.
void markPresented(); // After it, also when it only handed the images on.
void markSubmission(); // Before every submission of the game.
void markLastSubmission(); // After the one that signals the semaphore of the frame's present.
// The least time per rendered frame that the presenter allows while it generates images, zero otherwise. Any thread.
// With low latency on, the game's main loop then waits before it reads the input, instead of letting frames queue up.
void holdFrames(std::chrono::nanoseconds shortest);
class Xell;
// The latency limiter of XeSS frame generation, or null when it stops. Any thread. Waits for a sleep in progress;
// afterwards nobody uses the old one any more. Anti-Lag 2 pauses meanwhile.
void useXell(Xell*);
// For the frame that is presented now. Counts up by one per present while a Xell is in use, zero otherwise.
uint32_t presentedNumber();
void releaseSwapchainCopies(); // Only what belongs to the current swapchain.
void forgetGeneration(); // What belongs to frame generation alone.
void destroyPresentation();
}
