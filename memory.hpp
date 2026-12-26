#pragma once
#include "render.hpp"
#include "sizing.hpp"
#include <atomic>
#include <cstddef>

namespace sotr {
// The first memory type with these properties that has room. Null when there is none.
VkDeviceMemory allocateMemory(const Device&, const VkMemoryRequirements&, VkMemoryPropertyFlags wanted, VkMemoryAllocateFlags = 0);

// One buffer in memory of its own.
struct Block {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkDeviceSize size{};
    VkDeviceAddress address{};
    std::byte* map{};
};
bool createBlock(const Device&, VkDeviceSize, VkBufferUsageFlags, VkMemoryPropertyFlags wanted, Block&);
void destroyBlock(VkDevice, Block&); // The GPU no longer uses it.

// One image that shaders write and read, with its view.
struct Picture {
    Image image;
    VkDeviceMemory memory{};
};
bool createPicture(const Device&, VkExtent2D, VkFormat, Picture&);
void destroyPicture(VkDevice, Picture&); // The GPU no longer uses it.

// The one place for everything a recorded frame may still use. A background
// thread destroys it once the GPU has finished that frame.
void retire(const Device&, Block&);
void retire(const Device&, Picture&);
void retire(const Device&, VkAccelerationStructureKHR);
// What the game destroys. Frames that are recorded already can still read it: the textures and materials of a cascade
// that is held for one more frame, and the meshes and matrices of the traced level, which are known by address only.
void retire(const Device&, VkObjectType, uint64_t handle);
void collectRetired(); // Once per frame.
bool freeRetired(); // Room for the game: destroy now what the GPU is through with. False when there is nothing.
// The device is idle: destroy what is left and stop the thread. What the game destroyed takes its normal turn, since a
// recorded frame may not be submitted yet, unless `all`.
void finishMemory(bool all = false);

// GPU memory whose contents live for one frame. It follows the demand: a
// background thread allocates the replacement, a frame start adopts it.
class ResizableBlock {
public:
    bool open(const Device&, VkBufferUsageFlags, VkDeviceSize start, VkDeviceSize largest);
    void close(); // The device is idle, after finishMemory().
    // What this frame needed. Urgent demands grow without waiting for a trend, and a
    // block that yields gives back early what others need.
    void demand(VkDeviceSize bytes, VkDeviceSize most, bool urgent, bool yield = false);
    bool adopt(); // Between two frames. True when the block changed.
    VkDeviceSize reserved() const { return std::max(live.size, requested); } // Also counts a larger block on its way.
    const Block& operator*() const { return live; }
    const Block* operator->() const { return &live; }

private:
    friend struct MemoryWorker;
    enum Phase { Idle, Busy, Ready, Failed };
    Device device{};
    VkBufferUsageFlags usage{};
    VkDeviceSize largest{}, requested{};
    Sizing sizing;
    Block live, next;
    std::atomic<Phase> phase{Idle};
};

// Small data that the CPU writes for one frame. The GPU reads it in place, so it
// needs neither a copy nor a barrier.
class FrameArena {
public:
    struct Slice {
        VkDeviceSize offset{};
        VkDeviceAddress address{};
        std::byte* data{}; // Write only: this memory is slow to read. Null when the frame is full.
    };
    bool open(const Device&, VkDeviceSize frameBytes, VkBufferUsageFlags);
    void close(); // The device is idle.
    bool next(); // Frame start. False while the GPU still uses every part.
    Slice take(VkDeviceSize bytes);
    VkBuffer buffer() const { return block.buffer; }

private:
    static constexpr uint32_t parts = 8;
    VkDevice device{};
    Block block;
    VkDeviceSize partBytes{}, used{};
    uint64_t uses[parts]{};
    uint32_t part{};
};
} // namespace sotr
