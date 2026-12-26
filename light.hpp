#pragma once
#include "render.hpp"
#include <span>

namespace sotr {
// Traced indirect light in place of the game's light probes. It runs where the game applies all of
// its indirect light in one compute pass, reads what the game bound for that pass, and then runs a
// changed copy of it. The pass itself stays as it is for every other frame.

// Keep the game's pass: the layout of its only descriptor set, its push constants and its shader.
void keepApplyPass(uint64_t shader, VkDescriptorSetLayout, std::span<const VkPushConstantRange>, std::span<const uint32_t> code);
void prepareLight(const Device&); // Compile and allocate in the background. Cheap once started.
struct ApplyFrame {
    uint64_t shader;
    VkExtent2D size;
    VkImageView motion;
    VkDescriptorBufferInfo camera; // The game's view constants, a copy source.
    uint32_t groupsX, groupsY;
};
// Runs in place of the game's dispatch, with the game's descriptor set bound. When it returns false
// nothing was recorded. Otherwise the caller binds the game's pipeline and set again.
bool applyTracedLight(const Device&, VkCommandBuffer, const ApplyFrame&);
void destroyLight(); // The device is idle.
} // namespace sotr
