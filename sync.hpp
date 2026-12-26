#pragma once
#include <volk.h>
#include <span>
#include <vector>

namespace sotr {
// Set at device creation when synchronization2 is enabled, null otherwise.
inline PFN_vkCmdPipelineBarrier2 pipelineBarrier2{};

// One side of a dependency: which stages, and what they do to the memory.
struct Use {
    VkPipelineStageFlags2 stages{};
    VkAccessFlags2 access{};
    constexpr Use operator|(Use other) const { return {stages | other.stages, access | other.access}; }
};
constexpr Use untouched{};
constexpr Use computeRead{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
constexpr Use computeWrite{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
constexpr Use transferRead{VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
constexpr Use transferWrite{VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
// The upscalers and frame generation compute, copy and clear.
constexpr Use effectWrite = computeWrite | transferWrite, effectUse = effectWrite | computeRead | transferRead;
constexpr Use uniformRead{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_UNIFORM_READ_BIT};
constexpr Use indirectRead{VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};
// Whatever the game may have done. Only for memory whose writers are unknown.
constexpr Use anyWrite{VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT};
// Vertices, indices and instances. Scratch counts as part of a structure.
constexpr Use buildInput{VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_SHADER_READ_BIT};
constexpr Use buildRead{VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
constexpr Use buildWrite{VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR};
constexpr Use traceRead{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
constexpr Use hostRead{VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
constexpr Use colorTarget{VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
// A depth buffer that is tested against and sampled by any shader at the same time.
constexpr Use depthTarget{VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};

// Both generations share the low 32 bits. Anything newer without an exact
// counterpart waits for everything rather than for nothing.
constexpr VkPipelineStageFlags legacyStages(VkPipelineStageFlags2 stages, VkPipelineStageFlags none) {
    if (stages >> 32) return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    return stages ? VkPipelineStageFlags(stages) : none;
}
constexpr VkAccessFlags legacyAccess(VkAccessFlags2 access) {
    constexpr auto reads = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    constexpr auto writes = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    auto result = VkAccessFlags(access);
    if (access & reads) result |= VK_ACCESS_SHADER_READ_BIT;
    if (access & writes) result |= VK_ACCESS_SHADER_WRITE_BIT;
    if ((access & ~(reads | writes)) >> 32) result |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    return result;
}
static_assert(legacyStages(transferWrite.stages, 0) == VK_PIPELINE_STAGE_TRANSFER_BIT);
static_assert(legacyStages(VK_PIPELINE_STAGE_2_COPY_BIT, 0) == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
static_assert(legacyStages(untouched.stages, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
static_assert(legacyAccess((computeRead | computeWrite | transferRead).access) ==
              (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT));

constexpr VkMemoryBarrier2 memoryBarrier(Use from, Use to) {
    return {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, from.stages, from.access, to.stages, to.access};
}
constexpr VkImageMemoryBarrier2 imageBarrier(VkImage image, VkImageLayout before, VkImageLayout after, Use from, Use to,
                                             VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}) {
    return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, from.stages, from.access, to.stages, to.access,
            before, after, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, range};
}

// The older command has one pair of stage masks for all its barriers, so it
// waits for the union. That is never less than what was asked for.
inline void barrier(VkCommandBuffer cb, std::span<const VkMemoryBarrier2> memory, std::span<const VkImageMemoryBarrier2> images) {
    if (pipelineBarrier2) {
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.memoryBarrierCount = uint32_t(memory.size());
        info.pMemoryBarriers = memory.data();
        info.imageMemoryBarrierCount = uint32_t(images.size());
        info.pImageMemoryBarriers = images.data();
        pipelineBarrier2(cb, &info);
        return;
    }
    Use from, to;
    std::vector<VkMemoryBarrier> globals;
    std::vector<VkImageMemoryBarrier> transitions;
    globals.reserve(memory.size());
    transitions.reserve(images.size());
    for (const auto& b : memory) {
        from.stages |= b.srcStageMask;
        to.stages |= b.dstStageMask;
        globals.push_back({VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, legacyAccess(b.srcAccessMask), legacyAccess(b.dstAccessMask)});
    }
    for (const auto& b : images) {
        from.stages |= b.srcStageMask;
        to.stages |= b.dstStageMask;
        transitions.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, legacyAccess(b.srcAccessMask), legacyAccess(b.dstAccessMask),
                               b.oldLayout, b.newLayout, b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.image, b.subresourceRange});
    }
    vkCmdPipelineBarrier(cb, legacyStages(from.stages, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT),
                         legacyStages(to.stages, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT), 0, uint32_t(globals.size()), globals.data(),
                         0, nullptr, uint32_t(transitions.size()), transitions.data());
}
inline void barrier(VkCommandBuffer cb, Use from, Use to) {
    const auto b = memoryBarrier(from, to);
    barrier(cb, {&b, 1}, {});
}
} // namespace sotr
