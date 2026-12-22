#include "cortao.hpp"
#include "profile.hpp"
#include "cortao_prepass.comp.h"
#include "cortao_main.comp.h"
#include "cortao_table.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

namespace sotr {
namespace {
constexpr VkDescriptorType bindings[]{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
struct Frame {
    uint32_t packedResolution, mipCount, seed;
    uint32_t mipOffset[9]; // End offset of the final mip gives the total word count.
};
static_assert(sizeof(Frame) == 48 && sizeof(occluders) == 24 * 24 * 16 * 2);

// Keep the packed mip chain in one allocation. No image recreation
// or descriptor indexing is needed when dynamic resolution changes.
constexpr Frame frameFor(uint32_t width, uint32_t height) {
    Frame frame{width | (height << 16), std::clamp<uint32_t>(std::bit_width(std::min(width, height) / 64u), 1, 8)};
    for (uint32_t i = 0; i < frame.mipCount; ++i)
        frame.mipOffset[i + 1] = frame.mipOffset[i] + (width >> i) * (height >> i);
    return frame;
}
static_assert(frameFor(257, 259).mipOffset[3] == 257 * 259 + 128 * 129 + 64 * 64);
static_assert(frameFor(1, 1).mipOffset[1] == 1);

struct Buffer {
    VkBuffer handle{};
    VkDeviceMemory memory{};
    VkDeviceSize capacity{};
};
struct Renderer {
    VkDevice device{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkDeviceSize limit{};
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline passes[2]{};
    uint32_t seed{};
    Buffer table;
    std::vector<Buffer> scratch;
    bool failed{};
} ao;

void check(VkResult status) {
    if (status != VK_SUCCESS) throw status;
}
void allocate(Buffer& buffer, VkDeviceSize size, VkMemoryPropertyFlags required) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    check(vkCreateBuffer(ao.device, &info, nullptr, &buffer.handle));
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(ao.device, buffer.handle, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = ao.memory.memoryTypeCount;
    for (uint32_t i = 0; i < ao.memory.memoryTypeCount; ++i) {
        auto flags = ao.memory.memoryTypes[i].propertyFlags;
        if (!(req.memoryTypeBits & (1u << i)) || (flags & required) != required ||
            (flags & (VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))) continue;
        alloc.memoryTypeIndex = i;
        if (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
    }
    if (alloc.memoryTypeIndex == ao.memory.memoryTypeCount) throw VK_ERROR_FEATURE_NOT_PRESENT;
    check(vkAllocateMemory(ao.device, &alloc, nullptr, &buffer.memory));
    check(vkBindBufferMemory(ao.device, buffer.handle, buffer.memory, 0));
    buffer.capacity = size;
}

void initialize(const Device& gpu) {
    ao.device = gpu.device;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(gpu.physical, &properties);
    ao.limit = properties.limits.maxStorageBufferRange;
    vkGetPhysicalDeviceMemoryProperties(gpu.physical, &ao.memory);
    allocate(ao.table, sizeof(occluders), VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped{};
    check(vkMapMemory(ao.device, ao.table.memory, 0, sizeof(occluders), 0, &mapped));
    std::memcpy(mapped, occluders, sizeof(occluders));
    vkUnmapMemory(ao.device, ao.table.memory);

    VkDescriptorSetLayoutBinding slots[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(slots); ++i) slots[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = std::size(slots);
    set.pBindings = slots;
    check(vkCreateDescriptorSetLayout(ao.device, &set, nullptr, &ao.set));
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Frame)};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &ao.set;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &constants;
    check(vkCreatePipelineLayout(ao.device, &layout, nullptr, &ao.layout));
    auto compile = [&](const auto& code, VkPipeline& pipeline) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = sizeof(code);
        module.pCode = code;
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.layout = ao.layout;
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.pName = "main";
        check(vkCreateShaderModule(ao.device, &module, nullptr, &info.stage.module));
        auto status = vkCreateComputePipelines(ao.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
        vkDestroyShaderModule(ao.device, info.stage.module, nullptr);
        check(status);
    };
    compile(cortao_prepass, ao.passes[0]);
    compile(cortao_main, ao.passes[1]);
}
} // namespace

bool cortao(const Device& gpu, VkCommandBuffer cmd, const Image& depth, const Image& normals,
            const Image& mask, VkDescriptorBufferInfo camera) {
    const auto [width, height] = mask.size;
    if (!vkCmdPushDescriptorSetKHR || !depth.view || !mask.view || !width || !height || width > 65535 || height > 65535 ||
        !normals.view || normals.format != VK_FORMAT_R8G8B8A8_UNORM ||
        width != depth.size.width || height != depth.size.height || mask.format != VK_FORMAT_R16_SFLOAT ||
        mask.layout != VK_IMAGE_LAYOUT_GENERAL || !camera.buffer || camera.range < 19 * 16)
        return false;
    if (ao.failed || (ao.device && ao.device != gpu.device)) return false;
    // Bound the full pyramid (under 4/3 of the base level) before 32-bit indexing.
    if (VkDeviceSize(width) * height > UINT32_MAX / sizeof(uint32_t)) return false;
    Frame frame = frameFor(width, height);
    const VkDeviceSize bytes = VkDeviceSize(frame.mipOffset[frame.mipCount]) * sizeof(uint32_t);
    try {
        if (!ao.device) initialize(gpu);
        if (bytes > ao.limit) return false;
        // Older recordings may still reference the smaller buffers. Retire
        // those at the next idle swapchain reset rather than waiting here.
        auto capacity = ao.scratch.empty() ? 0 : ao.scratch.back().capacity;
        if (capacity < bytes) {
            auto size = std::max(bytes, std::min(ao.limit, capacity * 2));
            allocate(ao.scratch.emplace_back(), size, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            std::fprintf(stderr, "[SOTR] CORTAO: %ux%u visibility, %u depth levels\n", width, height, frame.mipCount);
        }
    } catch (VkResult status) {
        ao.failed = true;
        std::fprintf(stderr, "[sotr] CORTAO initialization failed (%d); retaining native AO\n", status);
        return false;
    }

    // The native AO reprojection pass accumulates a new sample pattern each frame.
    ao.seed = ao.seed * 1664525u + 1013904223u;
    frame.seed = ao.seed;
    const VkDescriptorImageInfo source{VK_NULL_HANDLE, depth.view, depth.layout};
    const VkDescriptorImageInfo surface{VK_NULL_HANDLE, normals.view, normals.layout};
    const VkDescriptorImageInfo target{VK_NULL_HANDLE, mask.view, mask.layout};
    const VkDescriptorBufferInfo scratch{ao.scratch.back().handle, 0, bytes}, table{ao.table.handle, 0, sizeof(occluders)};
    VkWriteDescriptorSet writes[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(writes); ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = bindings[i];
    }
    writes[0].pBufferInfo = &camera;
    writes[1].pImageInfo = &source;
    writes[2].pBufferInfo = &scratch;
    writes[3].pBufferInfo = &table;
    writes[4].pImageInfo = &target;
    writes[5].pImageInfo = &surface;
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ao.layout, 0, std::size(writes), writes);
    vkCmdPushConstants(cmd, ao.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(frame), &frame);
    // Same queue, including reuse across frames. The game's own mask barrier
    // orders the last pass against the lighting pass that consumes it.
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    for (VkPipeline pass : ao.passes) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &barrier, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass);
        vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
        if (profileLevel()) profileEffect(cmd, pass == ao.passes[0] ? "companion: CORTAO depth chain" : "companion: CORTAO");
    }
    return true;
}

void destroyCortao() {
    if (!ao.device) return;
    for (auto pipeline : ao.passes) vkDestroyPipeline(ao.device, pipeline, nullptr);
    vkDestroyPipelineLayout(ao.device, ao.layout, nullptr);
    vkDestroyDescriptorSetLayout(ao.device, ao.set, nullptr);
    auto release = [](const Buffer& buffer) {
        vkDestroyBuffer(ao.device, buffer.handle, nullptr);
        vkFreeMemory(ao.device, buffer.memory, nullptr);
    };
    for (const auto& buffer : ao.scratch) release(buffer);
    release(ao.table);
    ao = {};
}
} // namespace sotr
