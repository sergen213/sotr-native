#include "halfway.hpp"
#include "sync.hpp"
#include "halfway.comp.h"

#include <iterator>

namespace sotr {
namespace {
constexpr auto texture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
constexpr VkDescriptorType bindings[]{texture, texture, storage, storage, storage, storage};
struct Push { // As in the shader.
    float back[2];
    uint32_t turn;
};
} // namespace

bool Halfway::create(const Device& d, VkExtent2D render) {
    destroy(d.device);
    VkDescriptorSetLayoutBinding entries[std::size(bindings)];
    for (uint32_t i = 0; i < std::size(bindings); ++i) entries[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkSamplerCreateInfo plain{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    const VkDescriptorSetLayoutCreateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                               VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, uint32_t(std::size(entries)), entries};
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layouts{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set, 1, &range};
    const VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(::halfway), ::halfway};
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, {}, "main", nullptr};
    if (createPicture(d, render, VK_FORMAT_R32_UINT, nearest) && createPicture(d, render, VK_FORMAT_R32_UINT, origin) &&
        !vkCreateSampler(d.device, &plain, nullptr, &sampler) && !vkCreateDescriptorSetLayout(d.device, &sets, nullptr, &set) &&
        !vkCreatePipelineLayout(d.device, &layouts, nullptr, &layout) && !vkCreateShaderModule(d.device, &code, nullptr, &info.stage.module)) {
        info.layout = layout;
        vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    }
    vkDestroyShaderModule(d.device, info.stage.module, nullptr);
    if (!pipeline) destroy(d.device);
    return pipeline;
}

void Halfway::destroy(VkDevice d) {
    vkDestroyPipeline(d, pipeline, nullptr);
    vkDestroyPipelineLayout(d, layout, nullptr);
    vkDestroyDescriptorSetLayout(d, set, nullptr);
    vkDestroySampler(d, sampler, nullptr);
    destroyPicture(d, nearest);
    destroyPicture(d, origin);
    *this = {};
}

void Halfway::record(VkCommandBuffer cb, const Image& depth, const Image& motion, const float (&scale)[2], const Image& halfDepth, const Image& halfMotion) const {
    const VkImageMemoryBarrier2 begin[]{
        imageBarrier(nearest.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, computeRead | computeWrite, computeWrite),
        imageBarrier(origin.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, computeRead | computeWrite, computeWrite)};
    barrier(cb, {}, begin);
    const VkDescriptorImageInfo pictures[]{{sampler, depth.view, depth.layout}, {sampler, motion.view, motion.layout},
                                           {VK_NULL_HANDLE, nearest.image.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, origin.image.view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, halfDepth.view, halfDepth.layout}, {VK_NULL_HANDLE, halfMotion.view, halfMotion.layout}};
    VkWriteDescriptorSet writes[std::size(bindings)];
    for (uint32_t i = 0; i < std::size(bindings); ++i)
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, i, 0, 1, bindings[i], &pictures[i], nullptr, nullptr};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, uint32_t(std::size(writes)), writes);
    for (Push push{{scale[0] / 2, scale[1] / 2}, 0}; push.turn < 4; ++push.turn) {
        if (push.turn) barrier(cb, computeWrite, computeRead | computeWrite);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (depth.size.width + 7) / 8, (depth.size.height + 7) / 8, 1);
    }
}
} // namespace sotr
