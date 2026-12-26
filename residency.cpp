#include "residency.hpp"
#include "menu.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace sotr {
namespace {
constexpr VkDeviceSize MiB = 1ull << 20;
// The game notices a full card about half a second late, and memory it frees comes back later still.
constexpr VkDeviceSize margin = 1024 * MiB;
constexpr unsigned settledQueries = 600;

struct {
    const Device* device;
    PFN_vkGetDeviceProcAddr proc;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory free;
    VkPhysicalDeviceMemoryProperties types;
    bool prioritize, discrete;
} next;
std::mutex mutex;
std::unordered_map<VkDeviceMemory, VkDeviceSize> sizes;
std::atomic<VkDeviceSize> held{};
// What the companion really held in a level, without and with ray-traced shadows and light. Zero until known.
VkDeviceSize known[2][2]{}, last{};
unsigned unchanged{};

VkDeviceSize localHeap(const VkPhysicalDeviceMemoryProperties& memory) {
    VkDeviceSize heap = 0;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap = std::max(heap, memory.memoryHeaps[i].size);
    return heap;
}
constexpr VkDeviceSize expected(VkDeviceSize heap, uint64_t outputPixels, bool shadows, bool generation) {
    const auto images = outputPixels * (generation ? 80 : 40);
    if (!shadows) return images;
    // The most that the ray tracing scene and its lists take on this card.
    return images + heap / 104 + (heap <= 16384 * MiB ? heap / 12 : std::min(3072 * MiB, heap / 8));
}
// The same for traced light: its own copy of the level, and 53 bytes per rendered pixel.
constexpr VkDeviceSize expectedLight(VkDeviceSize heap, uint64_t outputPixels) {
    return 64 * MiB + std::clamp(heap / 32, 128 * MiB, 512 * MiB) + outputPixels * 53;
}
// Never hide more than a third: a tiny card must still load the level.
constexpr VkDeviceSize hidden(VkDeviceSize budget, VkDeviceSize want, VkDeviceSize have) {
    return std::min(margin + (want > have ? want - have : 0), budget / 3);
}
static_assert(hidden(6144 * MiB, 900 * MiB, 0) == 1924 * MiB);
static_assert(hidden(6144 * MiB, 900 * MiB, 1000 * MiB) == margin);
static_assert(hidden(1536 * MiB, 900 * MiB, 0) == 512 * MiB);

VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    auto copy = *info;
    // Our passes use all of their memory every frame. Most of the game's textures are off screen.
    VkMemoryPriorityAllocateInfoEXT priority{VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, info->pNext, 1.f};
    if (next.prioritize) copy.pNext = &priority;
    const auto result = next.allocate(device, &copy, a, out);
    if (result == VK_SUCCESS && next.types.memoryTypes[info->memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
        std::lock_guard lock(mutex);
        sizes[*out] = info->allocationSize;
        held += info->allocationSize;
    }
    return result;
}
VKAPI_ATTR void VKAPI_CALL release(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* a) {
    {
        std::lock_guard lock(mutex);
        if (auto it = sizes.find(memory); it != sizes.end()) {
            held -= it->second;
            sizes.erase(it);
        }
    }
    next.free(device, memory, a);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL countingProc(VkDevice device, const char* name) {
    if (!std::strcmp(name, "vkAllocateMemory")) return reinterpret_cast<PFN_vkVoidFunction>(allocate);
    if (!std::strcmp(name, "vkFreeMemory")) return reinterpret_cast<PFN_vkVoidFunction>(release);
    return next.proc(device, name);
}
} // namespace

void trackMemory(Device& d, bool priorities) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(d.physical, &props);
    next = {&d, d.deviceProc, vkAllocateMemory, vkFreeMemory, {}, priorities,
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU};
    vkGetPhysicalDeviceMemoryProperties(d.physical, &next.types);
    d.deviceProc = countingProc;
    vkAllocateMemory = allocate;
    vkFreeMemory = release;
}
void memoryProperties2(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2* memory) {
    (vkGetPhysicalDeviceMemoryProperties2 ? vkGetPhysicalDeviceMemoryProperties2 : vkGetPhysicalDeviceMemoryProperties2KHR)(physical, memory);
    auto* extra = static_cast<VkBaseOutStructure*>(memory->pNext);
    while (extra && extra->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) extra = extra->pNext;
    // System memory is all an integrated GPU has, so nothing can be parked there.
    if (!extra || !next.discrete || physical != next.device->physical) return;
    const auto have = held.load();
    const bool shadows = selected(SunShadows), light = selected(IndirectLight) || selected(Reflections);
    VkDeviceSize want;
    {
        std::lock_guard lock(mutex);
        auto& level = known[shadows][light];
        unchanged = have == last && have && inGameplay() ? unchanged + 1 : 0;
        last = have;
        if (unchanged >= settledQueries && level != have) {
            level = have;
            std::fprintf(stderr, "[SOTR] Companion holds %lu MiB of video memory\n", have / MiB);
        }
        want = level;
    }
    if (!want) {
        const auto size = next.device->outputExtent;
        const auto heap = localHeap(next.types), pixels = size.width ? uint64_t(size.width) * size.height : 3840 * 2160;
        want = expected(heap, pixels, shadows, selected(Generation)) + (light ? expectedLight(heap, pixels) : 0);
    }
    auto& budget = *reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(extra);
    for (uint32_t i = 0; i < memory->memoryProperties.memoryHeapCount; ++i)
        if (memory->memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            budget.heapBudget[i] -= hidden(budget.heapBudget[i], want, have);
}
} // namespace sotr
