#pragma once
#include "memory.hpp"

namespace sotr {
// Depth and motion for a generated picture halfway between two rendered ones, see halfway.comp. With them the second
// generator of XeSS takes that picture for a rendered one.
class Halfway {
    Picture nearest, origin;
    VkSampler sampler{};
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};

public:
    bool create(const Device&, VkExtent2D render); // False: out of memory.
    void destroy(VkDevice); // The GPU no longer uses it.
    explicit operator bool() const { return pipeline; }
    // The inputs are readable by compute shaders, the outputs writable, all in their layouts. Motion times `scale` is
    // in pixels, from the later picture to the one before.
    void record(VkCommandBuffer, const Image& depth, const Image& motion, const float (&scale)[2], const Image& halfDepth, const Image& halfMotion) const;
};
} // namespace sotr
