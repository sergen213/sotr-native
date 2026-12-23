#include "culling.hpp"
#include "profile.hpp"
#include "caster_cull.comp.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace sotr {
namespace {
constexpr uint32_t side = 128, blocks = side / 8, spreads = 6, streams = 8, history = 6; // As in caster_cull.comp.
constexpr uint32_t lampSide = 64;
constexpr VkDeviceSize tileBytes = 3 * side * side * sizeof(uint32_t), countOffset = 2 * tileBytes + 3 * blocks * blocks * sizeof(uint32_t),
                       countBytes = streams * sizeof(uint32_t), lampOffset = countOffset + countBytes,
                       lampListBytes = 16 + maxLamps * sizeof(Lamp), lampMapOffset = lampOffset + lampListBytes,
                       lampMapBytes = maxLamps * 3 * (1 + lampSide * lampSide) * sizeof(uint32_t);
static_assert(sizeof(Lamp) == 48); // Three vec4 in the shader.
struct Pass {
    int32_t stage;
    float lightZ;
    uint32_t layers, cascade, count, rows, source, target, reserved, primitive, drawCount, complete;
};
// Written by the GPU, tagged with the frame whose survivors it holds.
struct Report {
    uint32_t survivors[streams], frame, pad[7];
};
struct Sent {
    uint64_t frame{};
    uint32_t lamps{};
    uint32_t counts[streams]{}, reserved[streams]{};
};
struct Buffer {
    VkBuffer handle{};
    VkDeviceMemory memory{};
};
struct State {
    VkDevice device{};
    bool unavailable{};
    Buffer tiles, reports;
    const Report* mapped{};
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    Sent sent[history]{};
    uint64_t frames{}, overflows{};
    struct { uint64_t frame{}; uint32_t count{}; Lamp lamps[maxLamps]; } noted, used;
} state;
constexpr VkDescriptorType bindings[] = {
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};

bool create(const Device& d, Buffer& out, VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags wanted) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = usage;
    if (vkCreateBuffer(d.device, &info, nullptr, &out.handle) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(d.device, out.handle, &needs);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(d.physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(needs.memoryTypeBits >> i & 1) || (memory.memoryTypes[i].propertyFlags & wanted) != wanted) continue;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, i};
        if (vkAllocateMemory(d.device, &alloc, nullptr, &out.memory) == VK_SUCCESS)
            return vkBindBufferMemory(d.device, out.handle, out.memory, 0) == VK_SUCCESS;
    }
    return false;
}
bool initialize(const Device& d) {
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
    vkGetPhysicalDeviceProperties2(d.physical, &props);
    if (!vkCmdPushDescriptorSetKHR || !(subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) ||
        !(subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BALLOT_BIT)) return false;
    VkDescriptorSetLayoutBinding slots[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(slots); ++i) slots[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = std::size(slots);
    set.pBindings = slots;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Pass)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &state.set;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    if (vkCreateDescriptorSetLayout(d.device, &set, nullptr, &state.set) != VK_SUCCESS ||
        vkCreatePipelineLayout(d.device, &layout, nullptr, &state.layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    code.codeSize = sizeof(caster_cull);
    code.pCode = caster_cull;
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.layout = state.layout;
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.pName = "main";
    if (vkCreateShaderModule(d.device, &code, nullptr, &info.stage.module) != VK_SUCCESS) return false;
    const auto built = vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &info, nullptr, &state.pipeline);
    vkDestroyShaderModule(d.device, info.stage.module, nullptr);
    if (built != VK_SUCCESS) return false;
    void* data{};
    if (!create(d, state.tiles, lampMapOffset + lampMapBytes,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !create(d, state.reports, history * sizeof(Report), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ||
        vkMapMemory(d.device, state.reports.memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS) return false;
    std::memset(data, 0, history * sizeof(Report));
    state.mapped = static_cast<const Report*>(data);
    return true;
}
void barrier(VkCommandBuffer cb, VkPipelineStageFlags from, VkPipelineStageFlags to, VkAccessFlags writes, VkAccessFlags uses) {
    const VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, writes, uses};
    vkCmdPipelineBarrier(cb, from, to, 0, 1, &b, 0, nullptr, 0, nullptr);
}
} // namespace

void noteLamp(uint64_t frame, const Lamp& lamp) {
    auto& n = state.noted;
    if (n.frame != frame) n.frame = frame, n.count = 0;
    if (n.count >= maxLamps || lamp.known == 0) n.count = maxLamps + 1;
    else n.lamps[n.count++] = lamp;
}
bool knowsLamps(uint64_t frame) { return state.noted.frame + 2 < frame || state.noted.count <= maxLamps; }
bool coversLamp(const Lamp& lamp) {
    if (lamp.known == 0) return false;
    for (uint32_t i = 0; i < state.used.count; ++i) {
        const auto& u = state.used.lamps[i];
        float moved = 0, turned = 0;
        for (int k = 0; k < 3; ++k) {
            moved += (lamp.position[k] - u.position[k]) * (lamp.position[k] - u.position[k]);
            turned = std::max(turned, std::abs(lamp.axis[k] - u.axis[k]));
        }
        // The shader allows 5 cm and a little of the cone's edge.
        if (moved <= 16 && turned <= 0.005f && lamp.range <= u.range + 1 && lamp.slope <= u.slope &&
            !std::memcmp(lamp.cone, u.cone, sizeof(lamp.cone))) return true;
    }
    return false;
}

bool planCulling(const Device& d, uint64_t frame, CulledStream (&plan)[streams], uint32_t solidRows, uint32_t cutoutRows,
                 uint32_t cutoutPhase) {
    static const bool wanted = [] { const auto v = std::getenv("SOTR_SHADOW_CULL"); return !v || std::strcmp(v, "0"); }();
    if (!wanted || state.unavailable) return false;
    if (!state.device) {
        state.device = d.device;
        if (!initialize(d)) {
            destroyCulling();
            state.device = d.device;
            state.unavailable = true;
            std::fprintf(stderr, "[SOTR] caster culling unavailable\n");
            return false;
        }
    }
    state.used.count = 0;
    if (state.noted.frame && state.noted.frame + 2 >= frame) state.used = state.noted;
    uint32_t rows[2]{};
    for (uint32_t i = 0; i < streams; ++i) {
        auto& s = plan[i];
        if (!s.count) continue;
        // A turning camera uncovers casters within a few frames. Add room for twice the recent change,
        // and more in large captures, where one more visible mesh can be large too. A held
        // cascade without that room lost casters in one frame out of 200.
        uint64_t most = 0, least = UINT64_MAX;
        bool known = false;
        for (const auto& sent : state.sent) {
            const auto& report = state.mapped[&sent - state.sent];
            if (!sent.frame || sent.frame + history < frame || report.frame != uint32_t(sent.frame) || !sent.counts[i] || sent.lamps != state.used.count) continue;
            // A larger capture can also hold more casters that matter.
            const auto needed = uint64_t(report.survivors[i]) * std::max(s.count, sent.counts[i]) / sent.counts[i];
            most = std::max(most, needed);
            least = std::min(least, needed);
            known = true;
        }
        if (!known) continue; // Count them this frame, build everything.
        const bool cutout = i >= 4;
        const uint32_t size = cutout ? 6 : 3;
        const auto reserved = uint32_t(std::min<uint64_t>(s.count, (most + most / 4 + 2 * (most - least) + std::max(32768u, s.count / (s.held ? 4 : 12)) + 63) & ~63ull));
        // The ray shader finds a texture coordinate by triangle number from the capture's base.
        const uint32_t start = cutout ? cutoutPhase + (rows[1] + 5) / 6 * 6 : rows[0];
        if (uint64_t(start) + uint64_t(reserved) * size > (cutout ? cutoutRows : solidRows)) continue;
        s.reserved = reserved;
        s.target = (cutout ? solidRows : 0) + start;
        rows[cutout] = start - (cutout ? cutoutPhase : 0) + reserved * size;
    }
    return true;
}

void cullCasters(VkCommandBuffer cb, uint64_t frame, const ShadowFrame& sun, const CullTarget& where,
                 const CulledStream (&plan)[streams], uint32_t drawCount) {
    constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr VkAccessFlags read = VK_ACCESS_SHADER_READ_BIT, write = VK_ACCESS_SHADER_WRITE_BIT;
    const uint32_t slot = uint32_t(frame % history);
    // An earlier reading of this slot is stale from here on, whenever the GPU gets to it.
    auto& sent = state.sent[slot];
    if (sent.frame && state.mapped[slot].frame == uint32_t(sent.frame)) {
        for (uint32_t i = 0; i < streams; ++i)
            if (sent.reserved[i] && state.mapped[slot].survivors[i] > sent.reserved[i] && (++state.overflows == 1 || state.overflows % 100 == 0))
                std::fprintf(stderr, "[SOTR] caster copy overflow %lu: stream %u needed %u of %u\n", state.overflows, i,
                             state.mapped[slot].survivors[i], sent.reserved[i]);
        if (++state.frames == 1 || state.frames % 600 == 0) {
            const auto* s = state.mapped[slot].survivors;
            std::fprintf(stderr, "[SOTR] reachable casters solid+cutout: L0 %u+%u of %u+%u, L1 %u+%u of %u+%u, L2 %u+%u of %u+%u, %lu overflows\n",
                         s[0], s[4], sent.counts[0], sent.counts[4], s[1], s[5], sent.counts[1], sent.counts[5], s[2], s[6],
                         sent.counts[2], sent.counts[6], state.overflows);
        }
    }
    sent = {frame, state.used.count};
    barrier(cb, compute | transfer, transfer, write | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdFillBuffer(cb, state.tiles.handle, 0, tileBytes, ~0u);
    vkCmdFillBuffer(cb, state.tiles.handle, countOffset, lampMapOffset + lampMapBytes - countOffset, 0);
    if (state.used.count) {
        barrier(cb, transfer, transfer, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdUpdateBuffer(cb, state.tiles.handle, lampOffset, sizeof(uint32_t), &state.used.count);
        vkCmdUpdateBuffer(cb, state.tiles.handle, lampOffset + 16, state.used.count * sizeof(Lamp), state.used.lamps);
    }
    // Unused room must read as inactive triangles.
    for (uint32_t i = 0; i < streams; ++i)
        if (plan[i].reserved)
            vkCmdFillBuffer(cb, where.buffer, where.culled + plan[i].target * 16ull, plan[i].reserved * (i >= 4 ? 96ull : 48ull), 0x7fc00000u);
    barrier(cb, transfer, compute, VK_ACCESS_TRANSFER_WRITE_BIT, read | write);
    const VkDescriptorBufferInfo buffers[]{{sun.constants[0].buffer, sun.constants[0].offset, 94 * 16},
        {sun.constants[1].buffer, sun.constants[1].offset, 12 * 16}, {},
        {where.buffer, where.capture, where.captureBytes}, {state.tiles.handle, 0, VK_WHOLE_SIZE},
        {where.buffer, where.culled, where.culledBytes}, {where.buffer, where.draws, where.drawBytes}};
    const VkDescriptorImageInfo depth{VK_NULL_HANDLE, sun.depth.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(writes); ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = bindings[i];
        if (i == 2) writes[i].pImageInfo = &depth;
        else writes[i].pBufferInfo = &buffers[i];
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline);
    vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, state.layout, 0, std::size(writes), writes);
    const bool reversed = sun.compare == VK_COMPARE_OP_GREATER || sun.compare == VK_COMPARE_OP_GREATER_OR_EQUAL;
    Pass pass{0, reversed ? 1.0f : -1.0f, sun.tracedLayers};
    pass.drawCount = drawCount;
    pass.complete = sun.completeLayers;
    const auto dispatch = [&](uint32_t x, uint32_t y, uint32_t z) {
        vkCmdPushConstants(cb, state.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pass), &pass);
        vkCmdDispatch(cb, x, y, z);
    };
    dispatch((sun.depth.size.width + 7) / 8, (sun.depth.size.height + 7) / 8, 1);
    for (pass.stage = 1; pass.stage <= int(spreads); ++pass.stage) {
        barrier(cb, compute, compute, write, read | write);
        dispatch(side / 8, side / 8, 3);
    }
    barrier(cb, compute, compute, write, read | write);
    dispatch(blocks / 8, blocks / 8, 3);
    ++pass.stage;
    barrier(cb, compute, compute, write, read | write);
    for (uint32_t i = 0; i < streams; ++i) {
        const auto& s = plan[i];
        if (!s.count) continue;
        pass.cascade = i % 4;
        pass.count = s.count;
        pass.rows = i >= 4 ? 2 : 1;
        pass.source = s.first;
        pass.target = s.target;
        pass.reserved = s.reserved;
        pass.primitive = s.primitive;
        sent.counts[i] = s.count;
        sent.reserved[i] = s.reserved;
        dispatch((s.count + 63) / 64, 1, 1);
    }
    barrier(cb, compute, transfer, write, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy copy{countOffset, slot * sizeof(Report), countBytes};
    vkCmdCopyBuffer(cb, state.tiles.handle, state.reports.handle, 1, &copy);
    barrier(cb, transfer, transfer, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const uint32_t tag = uint32_t(frame);
    vkCmdUpdateBuffer(cb, state.reports.handle, slot * sizeof(Report) + offsetof(Report, frame), sizeof(tag), &tag);
    barrier(cb, transfer, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    if (profileLevel()) profileEffect(cb, "companion: caster culling");
}

void destroyCulling() {
    const auto device = state.device;
    for (auto* b : {&state.tiles, &state.reports}) {
        if (b->handle) vkDestroyBuffer(device, b->handle, nullptr);
        if (b->memory) vkFreeMemory(device, b->memory, nullptr);
    }
    if (state.pipeline) vkDestroyPipeline(device, state.pipeline, nullptr);
    if (state.layout) vkDestroyPipelineLayout(device, state.layout, nullptr);
    if (state.set) vkDestroyDescriptorSetLayout(device, state.set, nullptr);
    state = {};
}
} // namespace sotr
