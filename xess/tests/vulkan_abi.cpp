// Calls the Vulkan stand-ins the way a Windows DLL does and looks at what reaches the driver. No GPU.
#include "../vulkan_abi.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
using namespace sotr;

const auto instance = reinterpret_cast<VkInstance>(0x10);
const auto device = reinterpret_cast<VkDevice>(0x20), second = reinterpret_cast<VkDevice>(0x30);
const auto cmd = reinterpret_cast<VkCommandBuffer>(0x40);
const VkAllocationCallbacks* seen;
int fromDevice, fromInstance, claimed;
float bias[3];
bool passed;

VkResult createBuffer(VkDevice d, const VkBufferCreateInfo* info, const VkAllocationCallbacks* a, VkBuffer* out) {
    seen = a;
    *out = reinterpret_cast<VkBuffer>(info->size);
    return d == device ? VK_INCOMPLETE : VK_ERROR_UNKNOWN;
}
void destroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks* a) { seen = a; }
void depthBias(VkCommandBuffer, float a, float b, float c) { bias[0] = a, bias[1] = b, bias[2] = c; }
void barrier(VkCommandBuffer c, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags, uint32_t n,
             const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* i) {
    passed = c == cmd && src == 1 && dst == 2 && flags == 3 && n == 4 && !m && nb == 5 && !b && ni == 6 && i == reinterpret_cast<void*>(7);
}
VkResult allocate(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*) { return VK_SUCCESS; }
VkResult claim(VkDevice, void*) { return ++claimed, VK_SUCCESS; }
VkResult version(uint32_t* v) { return *v = 77, VK_SUCCESS; }
template <class F> PFN_vkVoidFunction any(F f) { return reinterpret_cast<PFN_vkVoidFunction>(f); }

PFN_vkVoidFunction nextDevice(VkDevice, const char* name) {
    ++fromDevice;
    const auto is = [&](const char* n) { return !std::strcmp(name, n); };
    if (is("vkCreateBuffer")) return any(createBuffer);
    if (is("vkDestroyBuffer")) return any(destroyBuffer);
    if (is("vkCmdSetDepthBias")) return any(depthBias);
    if (is("vkCmdPipelineBarrier")) return any(barrier);
    if (is("vkAllocateCommandBuffers")) return any(allocate);
    CHECK(!is("vkGetPhysicalDeviceProperties"));
    return nullptr;
}
PFN_vkVoidFunction nextInstance(VkInstance i, const char* name) {
    ++fromInstance;
    CHECK(i == (std::strncmp(name, "vkEnumerateInstance", 19) ? instance : nullptr));
    if (!std::strcmp(name, "vkEnumerateInstanceVersion")) return any(version);
    return !std::strcmp(name, "vkGetPhysicalDeviceProperties") ? any(version) : nullptr;
}

template <class R, class... A> auto msabi(R (*)(A...), void* f) { return reinterpret_cast<R(MSABI*)(A...)>(f); }

int main() {
    const auto table = vulkanExports();
    CHECK(table.size() == 2 && !std::strcmp(table[0].name, "vkGetInstanceProcAddr"));
    const auto instanceProc = reinterpret_cast<void*(MSABI*)(VkInstance, const char*)>(table[0].address);
    const auto deviceProc = reinterpret_cast<void*(MSABI*)(VkDevice, const char*)>(table[1].address);
    CHECK(!instanceProc(nullptr, "vkEnumerateInstanceVersion")); // Nothing is bound yet.

    bindVulkan(instance, nullptr, nextInstance, nextDevice);
    CHECK(!fromDevice && fromInstance);
    bindVulkan(instance, device, nextInstance, nextDevice, claim);
    CHECK(fromDevice);

    CHECK(instanceProc(instance, "vkGetInstanceProcAddr") == table[0].address);
    CHECK(instanceProc(instance, "vkGetDeviceProcAddr") == table[1].address);
    CHECK(!instanceProc(instance, "vkNoSuchCommand") && !deviceProc(device, "vkNoSuchCommand"));
    CHECK(!deviceProc(device, "vkCreateImage"));                  // The driver does not have it.
    CHECK(instanceProc(instance, "vkGetPhysicalDeviceProperties"));
    CHECK(!deviceProc(device, "vkGetPhysicalDeviceProperties"));  // Not a device command.
    CHECK(!deviceProc(second, "vkCreateBuffer"));                 // Would reach the wrong device.

    uint32_t v = 0;
    CHECK(msabi(version, instanceProc(nullptr, "vkEnumerateInstanceVersion"))(&v) == VK_SUCCESS && v == 77);

    // The DLL gets our instance for its own, and cannot destroy it.
    VkInstance made{};
    VkInstanceCreateInfo wish{};
    CHECK(reinterpret_cast<VkResult(MSABI*)(const VkInstanceCreateInfo*, const void*, VkInstance*)>(instanceProc(nullptr, "vkCreateInstance"))(&wish, nullptr, &made) == VK_SUCCESS && made == instance);
    CHECK(instanceProc(instance, "vkDestroyInstance") && !deviceProc(device, "vkDestroyInstance"));

    const VkAllocationCallbacks windows{};
    VkBufferCreateInfo info{};
    info.size = 1234;
    VkBuffer buffer{};
    seen = &windows;
    CHECK(msabi(createBuffer, deviceProc(device, "vkCreateBuffer"))(device, &info, &windows, &buffer) == VK_INCOMPLETE);
    CHECK(!seen && buffer == reinterpret_cast<VkBuffer>(1234));
    seen = &windows;
    msabi(destroyBuffer, deviceProc(device, "vkDestroyBuffer"))(device, buffer, &windows);
    CHECK(!seen);

    msabi(depthBias, instanceProc(instance, "vkCmdSetDepthBias"))(cmd, 1.5f, 2.5f, 3.5f);
    CHECK(bias[0] == 1.5f && bias[1] == 2.5f && bias[2] == 3.5f);
    msabi(barrier, deviceProc(device, "vkCmdPipelineBarrier"))(cmd, 1, 2, 3, 4, nullptr, 5, nullptr, 6, reinterpret_cast<VkImageMemoryBarrier*>(7));
    CHECK(passed);

    VkCommandBufferAllocateInfo three{};
    three.commandBufferCount = 3;
    VkCommandBuffer buffers[3]{};
    msabi(allocate, deviceProc(device, "vkAllocateCommandBuffers"))(device, &three, buffers);
    CHECK(claimed == 3);
}
