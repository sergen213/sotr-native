#include "vulkan_abi.hpp"

#include <cstdio>

namespace sotr {
namespace {
// Vulkan 1.3 with the names from before promotion, and what else a compute library may ask for.
// Left out on purpose: functions that take a callback, which the driver would call with the wrong
// convention, and vkCreateDevice, because only one device is bound at a time.
#define VULKAN_COMMANDS(X) \
    X(EnumeratePhysicalDevices) X(GetPhysicalDeviceFeatures) \
    X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(DestroyDevice) \
    X(EnumerateInstanceExtensionProperties) X(EnumerateDeviceExtensionProperties) \
    X(EnumerateInstanceLayerProperties) X(EnumerateDeviceLayerProperties) X(QueueSubmit) X(QueueWaitIdle) \
    X(DeviceWaitIdle) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(FlushMappedMemoryRanges) \
    X(InvalidateMappedMemoryRanges) X(GetDeviceMemoryCommitment) X(BindBufferMemory) X(BindImageMemory) \
    X(GetBufferMemoryRequirements) X(GetImageMemoryRequirements) X(GetImageSparseMemoryRequirements) \
    X(GetPhysicalDeviceSparseImageFormatProperties) X(QueueBindSparse) X(CreateFence) X(DestroyFence) \
    X(ResetFences) X(GetFenceStatus) X(WaitForFences) X(CreateSemaphore) X(DestroySemaphore) X(CreateQueryPool) \
    X(DestroyQueryPool) X(GetQueryPoolResults) X(CreateBuffer) X(DestroyBuffer) X(CreateImage) X(DestroyImage) \
    X(GetImageSubresourceLayout) X(CreateImageView) X(DestroyImageView) X(CreateCommandPool) X(DestroyCommandPool) \
    X(ResetCommandPool) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) \
    X(CmdCopyBuffer) X(CmdCopyImage) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdUpdateBuffer) \
    X(CmdFillBuffer) X(CmdPipelineBarrier) X(CmdBeginQuery) X(CmdEndQuery) X(CmdResetQueryPool) \
    X(CmdWriteTimestamp) X(CmdCopyQueryPoolResults) X(CmdExecuteCommands) X(CreateEvent) X(DestroyEvent) \
    X(GetEventStatus) X(SetEvent) X(ResetEvent) X(CreateBufferView) X(DestroyBufferView) X(CreateShaderModule) \
    X(DestroyShaderModule) X(CreatePipelineCache) X(DestroyPipelineCache) X(GetPipelineCacheData) \
    X(MergePipelineCaches) X(CreateComputePipelines) X(DestroyPipeline) X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) \
    X(AllocateDescriptorSets) X(FreeDescriptorSets) X(UpdateDescriptorSets) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdClearColorImage) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdSetEvent) \
    X(CmdResetEvent) X(CmdWaitEvents) X(CmdPushConstants) X(CreateGraphicsPipelines) X(CreateFramebuffer) \
    X(DestroyFramebuffer) X(CreateRenderPass) X(DestroyRenderPass) X(GetRenderAreaGranularity) X(CmdSetViewport) \
    X(CmdSetScissor) X(CmdSetLineWidth) X(CmdSetDepthBias) X(CmdSetBlendConstants) X(CmdSetDepthBounds) \
    X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetStencilReference) X(CmdBindIndexBuffer) \
    X(CmdBindVertexBuffers) X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) \
    X(CmdBlitImage) X(CmdClearDepthStencilImage) X(CmdClearAttachments) X(CmdResolveImage) X(CmdBeginRenderPass) \
    X(CmdNextSubpass) X(CmdEndRenderPass) X(EnumerateInstanceVersion) X(BindBufferMemory2) X(BindImageMemory2) \
    X(GetDeviceGroupPeerMemoryFeatures) X(CmdSetDeviceMask) X(EnumeratePhysicalDeviceGroups) \
    X(GetImageMemoryRequirements2) X(GetBufferMemoryRequirements2) X(GetImageSparseMemoryRequirements2) \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFormatProperties2) \
    X(GetPhysicalDeviceImageFormatProperties2) X(GetPhysicalDeviceQueueFamilyProperties2) \
    X(GetPhysicalDeviceMemoryProperties2) X(GetPhysicalDeviceSparseImageFormatProperties2) X(TrimCommandPool) \
    X(GetPhysicalDeviceExternalBufferProperties) X(GetPhysicalDeviceExternalFenceProperties) \
    X(GetPhysicalDeviceExternalSemaphoreProperties) X(CmdDispatchBase) X(CreateDescriptorUpdateTemplate) \
    X(DestroyDescriptorUpdateTemplate) X(UpdateDescriptorSetWithTemplate) X(GetDescriptorSetLayoutSupport) \
    X(CreateSamplerYcbcrConversion) X(DestroySamplerYcbcrConversion) X(ResetQueryPool) X(GetSemaphoreCounterValue) \
    X(WaitSemaphores) X(SignalSemaphore) X(GetBufferDeviceAddress) X(GetBufferOpaqueCaptureAddress) \
    X(GetDeviceMemoryOpaqueCaptureAddress) X(CmdDrawIndirectCount) X(CmdDrawIndexedIndirectCount) \
    X(CreateRenderPass2) X(CmdBeginRenderPass2) X(CmdNextSubpass2) X(CmdEndRenderPass2) \
    X(GetPhysicalDeviceToolProperties) X(CreatePrivateDataSlot) X(DestroyPrivateDataSlot) X(SetPrivateData) \
    X(GetPrivateData) X(CmdPipelineBarrier2) X(CmdWriteTimestamp2) X(QueueSubmit2) X(CmdCopyBuffer2) \
    X(CmdCopyImage2) X(CmdCopyBufferToImage2) X(CmdCopyImageToBuffer2) X(GetDeviceBufferMemoryRequirements) \
    X(GetDeviceImageMemoryRequirements) X(GetDeviceImageSparseMemoryRequirements) X(CmdSetEvent2) \
    X(CmdResetEvent2) X(CmdWaitEvents2) X(CmdBlitImage2) X(CmdResolveImage2) X(CmdBeginRendering) \
    X(CmdEndRendering) X(CmdSetCullMode) X(CmdSetFrontFace) X(CmdSetPrimitiveTopology) X(CmdSetViewportWithCount) \
    X(CmdSetScissorWithCount) X(CmdBindVertexBuffers2) X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) \
    X(CmdSetDepthCompareOp) X(CmdSetDepthBoundsTestEnable) X(CmdSetStencilTestEnable) X(CmdSetStencilOp) \
    X(CmdSetRasterizerDiscardEnable) X(CmdSetDepthBiasEnable) X(CmdSetPrimitiveRestartEnable) \
    X(ResetQueryPoolEXT) X(GetPhysicalDeviceFeatures2KHR) X(GetPhysicalDeviceProperties2KHR) \
    X(GetPhysicalDeviceFormatProperties2KHR) X(GetPhysicalDeviceImageFormatProperties2KHR) \
    X(GetPhysicalDeviceQueueFamilyProperties2KHR) X(GetPhysicalDeviceMemoryProperties2KHR) \
    X(GetPhysicalDeviceSparseImageFormatProperties2KHR) X(TrimCommandPoolKHR) \
    X(GetPhysicalDeviceExternalBufferPropertiesKHR) X(GetPhysicalDeviceExternalSemaphorePropertiesKHR) \
    X(GetPhysicalDeviceExternalFencePropertiesKHR) X(EnumeratePhysicalDeviceGroupsKHR) \
    X(GetDeviceGroupPeerMemoryFeaturesKHR) X(BindBufferMemory2KHR) X(BindImageMemory2KHR) X(CmdSetDeviceMaskKHR) \
    X(CmdDispatchBaseKHR) X(CreateDescriptorUpdateTemplateKHR) X(DestroyDescriptorUpdateTemplateKHR) \
    X(UpdateDescriptorSetWithTemplateKHR) X(GetBufferMemoryRequirements2KHR) X(GetImageMemoryRequirements2KHR) \
    X(GetImageSparseMemoryRequirements2KHR) X(GetDeviceBufferMemoryRequirementsKHR) \
    X(GetDeviceImageMemoryRequirementsKHR) X(GetDeviceImageSparseMemoryRequirementsKHR) \
    X(CreateSamplerYcbcrConversionKHR) X(DestroySamplerYcbcrConversionKHR) X(GetDescriptorSetLayoutSupportKHR) \
    X(CreateRenderPass2KHR) X(CmdBeginRenderPass2KHR) X(CmdNextSubpass2KHR) X(CmdEndRenderPass2KHR) \
    X(GetSemaphoreCounterValueKHR) X(WaitSemaphoresKHR) X(SignalSemaphoreKHR) X(CmdDrawIndirectCountKHR) \
    X(CmdDrawIndirectCountAMD) X(CmdDrawIndexedIndirectCountKHR) X(CmdDrawIndexedIndirectCountAMD) \
    X(GetBufferOpaqueCaptureAddressKHR) X(GetBufferDeviceAddressKHR) X(GetBufferDeviceAddressEXT) \
    X(GetDeviceMemoryOpaqueCaptureAddressKHR) X(GetPhysicalDeviceToolPropertiesEXT) X(CmdSetCullModeEXT) \
    X(CmdSetFrontFaceEXT) X(CmdSetPrimitiveTopologyEXT) X(CmdSetViewportWithCountEXT) X(CmdSetScissorWithCountEXT) \
    X(CmdBindVertexBuffers2EXT) X(CmdSetDepthTestEnableEXT) X(CmdSetDepthWriteEnableEXT) \
    X(CmdSetDepthCompareOpEXT) X(CmdSetDepthBoundsTestEnableEXT) X(CmdSetStencilTestEnableEXT) \
    X(CmdSetStencilOpEXT) X(CmdSetRasterizerDiscardEnableEXT) X(CmdSetDepthBiasEnableEXT) \
    X(CmdSetPrimitiveRestartEnableEXT) X(CreatePrivateDataSlotEXT) X(DestroyPrivateDataSlotEXT) \
    X(SetPrivateDataEXT) X(GetPrivateDataEXT) X(CmdCopyBuffer2KHR) X(CmdCopyImage2KHR) X(CmdBlitImage2KHR) \
    X(CmdCopyBufferToImage2KHR) X(CmdCopyImageToBuffer2KHR) X(CmdResolveImage2KHR) X(CmdSetEvent2KHR) \
    X(CmdResetEvent2KHR) X(CmdWaitEvents2KHR) X(CmdPipelineBarrier2KHR) X(QueueSubmit2KHR) \
    X(CmdWriteTimestamp2KHR) X(CmdBeginRenderingKHR) X(CmdEndRenderingKHR) \
    X(CmdPushDescriptorSetKHR) X(CmdPushDescriptorSetWithTemplateKHR) \
    X(GetPhysicalDeviceCalibrateableTimeDomainsEXT) X(GetCalibratedTimestampsEXT) \
    X(GetPhysicalDeviceCooperativeMatrixPropertiesKHR) X(GetPhysicalDeviceCalibrateableTimeDomainsKHR) \
    X(GetCalibratedTimestampsKHR) X(SetDebugUtilsObjectNameEXT) X(CmdBeginDebugUtilsLabelEXT) \
    X(CmdEndDebugUtilsLabelEXT) X(CmdInsertDebugUtilsLabelEXT)

VkInstance boundInstance{};
VkDevice boundDevice{};
PFN_vkSetDeviceLoaderData setLoaderData{};

enum class Level { Global, Instance, Device };
template <class T> constexpr Level levelOf = Level::Global; // By the first parameter.
template <> constexpr Level levelOf<VkInstance> = Level::Instance;
template <> constexpr Level levelOf<VkPhysicalDevice> = Level::Instance;
template <> constexpr Level levelOf<VkDevice> = Level::Device;
template <> constexpr Level levelOf<VkQueue> = Level::Device;
template <> constexpr Level levelOf<VkCommandBuffer> = Level::Device;

// The driver would call the DLL's allocator with the wrong convention. It is optional, and never
// passing it on keeps create and destroy in agreement.
const VkAllocationCallbacks* pass(const VkAllocationCallbacks*) { return nullptr; }
template <class T> T pass(T value) { return value; }

// One function with Microsoft's convention per command. The tag keeps apart commands with equal parameters.
template <class Tag, class F> struct Thunk;
template <class Tag, class R, class First, class... Rest>
struct Thunk<Tag, R(VKAPI_PTR*)(First, Rest...)> {
    using Function = R(VKAPI_PTR*)(First, Rest...);
    static constexpr Level level = levelOf<First>;
    static inline PFN_vkVoidFunction next{};
    static MSABI R call(First first, Rest... rest) { return reinterpret_cast<Function>(next)(pass(first), pass(rest)...); }
};
#define THUNK(name) Thunk<struct name##Tag, PFN_vk##name>
#define NEXT(name) reinterpret_cast<PFN_vk##name>(THUNK(name)::next)

// Named here, or the functions below would each declare a tag of their own.
struct AllocateCommandBuffersTag;
struct GetDeviceQueueTag;
struct GetDeviceQueue2Tag;

// Layers below find their data through a pointer that the loader keeps in these handles. The loader
// fills it in for the application only, so whoever sits in a layer has to do it for its own.
MSABI VkResult allocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) {
    const auto result = NEXT(AllocateCommandBuffers)(device, info, out);
    if (result == VK_SUCCESS && setLoaderData)
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) setLoaderData(device, out[i]);
    return result;
}
MSABI void getDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* out) {
    NEXT(GetDeviceQueue)(device, family, index, out);
    if (*out && setLoaderData) setLoaderData(device, *out);
}
MSABI void getDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* out) {
    NEXT(GetDeviceQueue2)(device, info, out);
    if (*out && setLoaderData) setLoaderData(device, *out);
}

// The DLL makes an instance of its own to look around when it is asked what it needs. It gets ours:
// a second one cannot be made from inside a layer.
MSABI VkResult createInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks*, VkInstance* out) {
    if (tracingXess()) {
        std::fprintf(stderr, "[SOTR] XeSS wants an instance: Vulkan %x", info->pApplicationInfo ? info->pApplicationInfo->apiVersion : 0);
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) std::fprintf(stderr, " %s", info->ppEnabledExtensionNames[i]);
        std::fputc('\n', stderr);
    }
    *out = boundInstance;
    return boundInstance ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}
MSABI void destroyInstance(VkInstance, const VkAllocationCallbacks*) {}

struct Command {
    const char* name;
    Level level;
    PFN_vkVoidFunction* next;
    void* thunk;
};
#define COMMAND(name, function) {"vk" #name, THUNK(name)::level, &THUNK(name)::next, reinterpret_cast<void*>(function)},
#define PLAIN(name) COMMAND(name, &THUNK(name)::call)
const Command commands[]{
    COMMAND(AllocateCommandBuffers, allocateCommandBuffers)
    COMMAND(GetDeviceQueue, getDeviceQueue)
    COMMAND(GetDeviceQueue2, getDeviceQueue2)
    VULKAN_COMMANDS(PLAIN)
};

void trace(const char* name, const char* problem) {
    if (tracingXess()) std::fprintf(stderr, "[SOTR] XeSS asked Vulkan for %s: %s\n", name, problem);
}

MSABI void* instanceProc(VkInstance, const char*);
MSABI void* deviceProc(VkDevice, const char*);

void* find(const char* name, bool known, bool deviceOnly) {
    if (!known) return trace(name, "not our instance or device"), nullptr;
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<void*>(deviceProc);
    if (!deviceOnly) {
        if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<void*>(instanceProc);
        if (!std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<void*>(createInstance);
        if (!std::strcmp(name, "vkDestroyInstance")) return reinterpret_cast<void*>(destroyInstance);
    }
    for (const auto& c : commands)
        if (!std::strcmp(name, c.name)) {
            if (*c.next && (c.level == Level::Device || !deviceOnly)) return c.thunk;
            return trace(name, "not available here"), nullptr;
        }
    return trace(name, "unknown"), nullptr;
}
MSABI void* instanceProc(VkInstance instance, const char* name) {
    return find(name, !instance || instance == boundInstance, false);
}
MSABI void* deviceProc(VkDevice device, const char* name) {
    return find(name, device && device == boundDevice, true);
}
} // namespace

void bindVulkan(VkInstance instance, VkDevice device, PFN_vkGetInstanceProcAddr nextInstance, PFN_vkGetDeviceProcAddr nextDevice,
                PFN_vkSetDeviceLoaderData loaderData) {
    boundInstance = instance;
    boundDevice = device;
    setLoaderData = loaderData;
    for (const auto& c : commands)
        *c.next = c.level == Level::Device && device ? nextDevice(device, c.name)
                                                     : nextInstance(c.level == Level::Global ? nullptr : instance, c.name);
}

std::span<const host::Export> vulkanExports() {
    static const host::Export table[]{{"vkGetInstanceProcAddr", reinterpret_cast<void*>(instanceProc)},
                                      {"vkGetDeviceProcAddr", reinterpret_cast<void*>(deviceProc)}};
    return table;
}
} // namespace sotr
