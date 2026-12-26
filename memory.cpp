#include "memory.hpp"
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace sotr {
VkDeviceMemory allocateMemory(const Device& d, const VkMemoryRequirements& needs, VkMemoryPropertyFlags wanted, VkMemoryAllocateFlags flags) {
    // These need opt-in features or make every access slower.
    constexpr VkMemoryPropertyFlags avoid = VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
                                            VK_MEMORY_PROPERTY_PROTECTED_BIT;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(d.physical, &memory);
    const VkMemoryAllocateFlagsInfo extra{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, flags};
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, flags ? &extra : nullptr, needs.size};
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        const auto& type = memory.memoryTypes[i];
        if (!(needs.memoryTypeBits >> i & 1) || (type.propertyFlags & wanted) != wanted || type.propertyFlags & avoid ||
            needs.size > memory.memoryHeaps[type.heapIndex].size) continue;
        info.memoryTypeIndex = i;
        VkDeviceMemory out;
        if (vkAllocateMemory(d.device, &info, nullptr, &out) == VK_SUCCESS) return out;
    }
    return VK_NULL_HANDLE;
}
bool createBlock(const Device& d, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags wanted, Block& out) {
    out = {};
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    if (vkCreateBuffer(d.device, &info, nullptr, &out.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(d.device, out.buffer, &needs);
    const bool addressed = usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    out.memory = allocateMemory(d, needs, wanted, addressed ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0);
    bool ready = out.memory && vkBindBufferMemory(d.device, out.buffer, out.memory, 0) == VK_SUCCESS;
    if (ready && addressed) {
        const VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, out.buffer};
        out.address = vkGetBufferDeviceAddress ? vkGetBufferDeviceAddress(d.device, &address) : vkGetBufferDeviceAddressKHR(d.device, &address);
        ready = out.address != 0;
    }
    if (ready && wanted & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        void* data;
        ready = vkMapMemory(d.device, out.memory, 0, VK_WHOLE_SIZE, 0, &data) == VK_SUCCESS;
        if (ready) out.map = static_cast<std::byte*>(data);
    }
    out.size = size;
    if (!ready) destroyBlock(d.device, out);
    return ready;
}
void destroyBlock(VkDevice device, Block& block) {
    vkDestroyBuffer(device, block.buffer, nullptr);
    vkFreeMemory(device, block.memory, nullptr);
    block = {};
}

bool createPicture(const Device& d, VkExtent2D size, VkFormat format, Picture& out) {
    out = {};
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {size.width, size.height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    auto& image = out.image;
    image.size = size;
    image.format = format;
    if (vkCreateImage(d.device, &info, nullptr, &image.image) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(d.device, image.image, &needs);
    out.memory = allocateMemory(d, needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (out.memory && vkBindImageMemory(d.device, image.image, out.memory, 0) == VK_SUCCESS &&
        vkCreateImageView(d.device, &view, nullptr, &image.view) == VK_SUCCESS) return true;
    destroyPicture(d.device, out);
    return false;
}
void destroyPicture(VkDevice device, Picture& picture) {
    vkDestroyImageView(device, picture.image.view, nullptr);
    vkDestroyImage(device, picture.image.image, nullptr);
    vkFreeMemory(device, picture.memory, nullptr);
    picture = {};
}

namespace {
struct Retired {
    uint64_t frame;
    VkDevice device;
    VkAccelerationStructureKHR structure;
    Block block;
    Picture picture;
    VkObjectType type; // Of the game's.
    uint64_t handle;
};
template <class T> T theirs(const Retired& r) { return reinterpret_cast<T>(r.handle); }
void destroy(Retired& r) {
    if (r.structure) vkDestroyAccelerationStructureKHR(r.device, r.structure, nullptr);
    if (r.block.buffer) destroyBlock(r.device, r.block);
    if (r.picture.image.image) destroyPicture(r.device, r.picture);
    switch (r.type) {
    case VK_OBJECT_TYPE_DEVICE_MEMORY: return vkFreeMemory(r.device, theirs<VkDeviceMemory>(r), nullptr);
    case VK_OBJECT_TYPE_BUFFER: return vkDestroyBuffer(r.device, theirs<VkBuffer>(r), nullptr);
    case VK_OBJECT_TYPE_IMAGE: return vkDestroyImage(r.device, theirs<VkImage>(r), nullptr);
    case VK_OBJECT_TYPE_IMAGE_VIEW: return vkDestroyImageView(r.device, theirs<VkImageView>(r), nullptr);
    case VK_OBJECT_TYPE_SAMPLER: return vkDestroySampler(r.device, theirs<VkSampler>(r), nullptr);
    default: return;
    }
}
// Bytes the driver would still give this process. Negative when it uses too much already.
bool freeMemory(const Device& d, int64_t& bytes) {
    static const bool supported = [&] {
        uint32_t count{};
        vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &count, extensions.data());
        return std::ranges::any_of(extensions, [](const auto& e) {
            return std::string_view(e.extensionName) == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
        });
    }();
    if (!supported || !vkGetPhysicalDeviceMemoryProperties2) return false;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
    vkGetPhysicalDeviceMemoryProperties2(d.physical, &memory);
    bytes = INT64_MIN;
    for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i)
        if (memory.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            bytes = std::max(bytes, int64_t(budget.heapBudget[i]) - int64_t(budget.heapUsage[i]));
    return true;
}
} // namespace

// Allocating or freeing hundreds of megabytes takes milliseconds. No thread that
// records a frame may do that.
struct MemoryWorker {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::vector<Retired> retired, dead;
    std::vector<ResizableBlock*> requests;
    std::atomic<bool> pressure{};
    Device device{};
    uint32_t frames{};
    bool look{};
    std::jthread thread; // Last, so that it stops before the rest goes.

    void start(const Device& d) { // With the mutex.
        device = d;
        if (!thread.joinable()) thread = std::jthread([this](std::stop_token stop) { run(stop); });
    }
    static void replace(ResizableBlock& b, VkDeviceSize size) {
        int64_t room;
        // The old block goes only after the switch, so both must fit for a moment.
        const bool fits = size < b.live.size || !freeMemory(b.device, room) || int64_t(size) <= room;
        const bool made = fits && createBlock(b.device, size, b.usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b.next);
        b.phase.store(made ? ResizableBlock::Ready : ResizableBlock::Failed, std::memory_order_release);
    }
    void run(std::stop_token stop) {
        std::unique_lock lock(mutex);
        while (wake.wait(lock, stop, [this] { return look || !dead.empty() || !requests.empty(); })) {
            auto done = std::exchange(dead, {});
            auto wanted = std::exchange(requests, {});
            const bool check = std::exchange(look, false);
            const auto d = device;
            lock.unlock();
            for (auto& r : done) destroy(r);
            for (auto* b : wanted) replace(*b, b->requested);
            if (int64_t room; check && freeMemory(d, room)) pressure.store(room < 0, std::memory_order_relaxed);
            lock.lock();
        }
    }
};
static MemoryWorker worker;

static void retire(const Device& d, VkAccelerationStructureKHR structure, const Block& block, const Picture& picture) {
    std::lock_guard lock(worker.mutex);
    worker.start(d);
    worker.retired.push_back({frameValue(), d.device, structure, block, picture, {}, 0});
}
void retire(const Device& d, Block& block) {
    if (block.buffer) retire(d, VK_NULL_HANDLE, std::exchange(block, {}), {});
}
void retire(const Device& d, Picture& picture) {
    if (picture.image.image) retire(d, VK_NULL_HANDLE, {}, std::exchange(picture, {}));
}
void retire(const Device& d, VkAccelerationStructureKHR structure) {
    if (structure) retire(d, structure, {}, {});
}
void retire(const Device& d, VkObjectType type, uint64_t handle) {
    if (!handle) return;
    std::lock_guard lock(worker.mutex);
    worker.start(d);
    // One frame more than for ours: this comes from any thread, also in the middle of a present that does not count yet.
    worker.retired.push_back({frameValue() + 1, d.device, {}, {}, {}, type, handle});
}
// With the mutex. Moves out what the GPU is through with.
static void takeDone(std::vector<Retired>& to) {
    const auto done = std::ranges::partition(worker.retired, [](const Retired& r) { return !completed(r.frame); });
    to.insert(to.end(), done.begin(), done.end());
    worker.retired.erase(done.begin(), done.end());
}
void collectRetired() {
    std::lock_guard lock(worker.mutex);
    if (worker.retired.empty() && !worker.thread.joinable()) return;
    worker.start(worker.device); // finishMemory() can have stopped it and left something of the game.
    takeDone(worker.dead);
    if (++worker.frames % 128 == 0) worker.look = true;
    if (worker.look || !worker.dead.empty()) worker.wake.notify_one();
}
bool freeRetired() {
    std::vector<Retired> done;
    {
        std::lock_guard lock(worker.mutex);
        done.swap(worker.dead);
        takeDone(done);
    }
    for (auto& r : done) destroy(r);
    return !done.empty();
}
void finishMemory(bool all) {
    std::jthread thread;
    std::vector<Retired> done;
    {
        std::lock_guard lock(worker.mutex);
        thread.swap(worker.thread);
        done.swap(worker.dead);
        const auto ours = std::ranges::partition(worker.retired, [all](const Retired& r) { return r.handle && !all; });
        done.insert(done.end(), ours.begin(), ours.end());
        worker.retired.erase(ours.begin(), ours.end());
        worker.requests.clear();
        worker.look = false;
        worker.pressure = false;
    }
    thread = {}; // Stops and joins. The game's threads can start a new one meanwhile.
    for (auto& r : done) destroy(r);
}

bool ResizableBlock::open(const Device& d, VkBufferUsageFlags use, VkDeviceSize start, VkDeviceSize most) {
    device = d;
    usage = use;
    largest = most;
    sizing = {};
    sizing.start = std::min(start, most);
    phase = Idle;
    if (!createBlock(d, sizing.start, use, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, live)) return false;
    sizing.resized(live.size);
    sizing.pause = 0;
    std::lock_guard lock(worker.mutex);
    worker.start(d);
    return true;
}
void ResizableBlock::close() {
    if (live.buffer) destroyBlock(device.device, live);
    if (next.buffer) destroyBlock(device.device, next);
    requested = 0;
    phase = Idle;
}
void ResizableBlock::demand(VkDeviceSize bytes, VkDeviceSize most, bool urgent, bool yield) {
    const auto now = phase.load(std::memory_order_acquire);
    if (now == Failed) {
        requested = 0;
        sizing.failed();
        phase.store(Idle, std::memory_order_relaxed);
    } else if (now != Idle) return;
    yield |= worker.pressure.load(std::memory_order_relaxed);
    const auto size = sizing.next(bytes, std::min(most, largest), urgent, yield);
    if (!size) return;
    requested = size;
    phase.store(Busy, std::memory_order_relaxed);
    std::lock_guard lock(worker.mutex);
    worker.start(device);
    worker.requests.push_back(this);
    worker.wake.notify_one();
}
bool ResizableBlock::adopt() {
    if (phase.load(std::memory_order_acquire) != Ready) return false;
    retire(device, live);
    live = std::exchange(next, {});
    requested = 0;
    sizing.resized(live.size);
    phase.store(Idle, std::memory_order_relaxed);
    return true;
}

bool FrameArena::open(const Device& d, VkDeviceSize frameBytes, VkBufferUsageFlags usage) {
    device = d.device;
    partBytes = (frameBytes + 255) & ~255ull;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!createBlock(d, parts * partBytes, usage, host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, block) &&
        !createBlock(d, parts * partBytes, usage, host, block)) return false;
    std::fill_n(uses, parts, 0);
    part = 0;
    used = partBytes; // Nothing to take before the first frame starts.
    return true;
}
void FrameArena::close() {
    if (block.buffer) destroyBlock(device, block);
    used = partBytes;
}
bool FrameArena::next() {
    if (!block.buffer) return false;
    const auto candidate = (part + 1) % parts;
    if (!completed(uses[candidate])) {
        used = partBytes;
        return false;
    }
    part = candidate;
    // The game's present asks for this part just before it ends the previous frame, so the
    // recordings that use the part begin one frame later than this call.
    uses[part] = frameValue() + 1;
    used = 0;
    return true;
}
FrameArena::Slice FrameArena::take(VkDeviceSize bytes) {
    bytes = (bytes + 255) & ~255ull; // Covers every storage buffer and instance alignment.
    if (bytes > partBytes - used) return {};
    const auto offset = part * partBytes + used;
    used += bytes;
    return {offset, block.address + offset, block.map + offset};
}
} // namespace sotr
