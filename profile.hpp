#pragma once
#include "render.hpp"
#include <atomic>
#include <chrono>

namespace sotr {
// Opt-in performance diagnostics. While off, a hook costs one load.
// 1: GPU time per pass and counters. 2: also every barrier. 3: also pipeline statistics.
extern std::atomic<unsigned> profiling;
inline unsigned profileLevel() { return profiling.load(std::memory_order_acquire); }
// SOTR_AB=<frames> flips this between 0 and 1 while diagnostics run. A feature under test
// turns itself off at 1, so both variants share one session, camera and GPU clock.
extern std::atomic<unsigned> abVariant;
inline bool abOff() { return abVariant.load(std::memory_order_relaxed) != 0; }

enum class Counter : unsigned {
    CommandBuffers, Submits, RenderPasses, Draws, IndirectDraws, Instances, Triangles, Dispatches, Barriers, ImageBarriers,
    Transfers, TransferBytes, PipelineBinds, DescriptorBinds, DescriptorUpdates,
    CapturedDraws, SkippedDraws, BlasBuilds, BlasTriangles, TlasInstances, Count
};
enum class Stall : unsigned { Submit, Present, Fence, Acquire, Idle, Casters, Count };

// Remembered at creation, so that diagnostics can start at any time.
void profileFramebuffer(VkFramebuffer, const Image* attachments, uint32_t count, uint32_t layer);
void profilePipeline(VkPipeline, uint64_t shader, bool strip);
void forgetProfileFramebuffer(VkFramebuffer);
void forgetProfilePipeline(VkPipeline);

void profileBegin(VkCommandBuffer, const VkCommandBufferBeginInfo&);
void profileEnd(VkCommandBuffer);
void profileRenderBegin(VkCommandBuffer, VkFramebuffer);
void profileRenderEnd(VkCommandBuffer);
void profileBind(VkCommandBuffer, VkPipelineBindPoint, VkPipeline);
void profileDraw(VkCommandBuffer, uint32_t vertices, uint32_t instances);
void profileIndirectDraw(VkCommandBuffer);
void profileDispatch(VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z);
void profileTransfer(VkCommandBuffer, const char* name, uint64_t bytes);
void profileBarrier(VkCommandBuffer, uint32_t images, const VkImageMemoryBarrier*);
void profileEffect(VkCommandBuffer, const char* name); // One of our own passes just ended.
void profileCount(VkCommandBuffer, Counter, uint64_t = 1);
void profileCount(Counter, uint64_t = 1); // Outside any command buffer.
void profileSubmit(uint32_t count, const VkSubmitInfo*);

struct ProfileFrame {
    VkExtent2D render, output;
    bool generated;
};
// Follow the setting and close the frame. Called once per present, after the queue operation.
void profileFrame(const Device&, VkQueue, const ProfileFrame&);
void destroyProfile();

void addStall(Stall, std::chrono::steady_clock::duration);
class StallTimer {
    using Clock = std::chrono::steady_clock;
    Stall kind;
    bool on = profileLevel() != 0;
    Clock::time_point start = on ? Clock::now() : Clock::time_point{};
public:
    explicit StallTimer(Stall k) : kind(k) {}
    ~StallTimer() { if (on) addStall(kind, Clock::now() - start); }
    StallTimer(const StallTimer&) = delete;
};
} // namespace sotr
