#pragma once
#include "render.hpp"

namespace sotr {
enum class CasterMaterial : uint32_t {
    Opaque, Alpha, Red, InstanceAlpha, ScaledAlpha, SelectAlpha, MaskedAlpha,
    Layered, LayeredDetail, LayeredTerrain, Fade, FadeAlpha, FadeScaledAlpha
};
constexpr bool textured(CasterMaterial material) {
    return material!=CasterMaterial::Opaque && material!=CasterMaterial::Fade;
}
constexpr uint32_t maxDraws = 1024;
struct CutoutMaterial {
    VkDescriptorImageInfo image{}, mask{};
    VkDescriptorBufferInfo constants{};
    float cutoff{};
    CasterMaterial material{};
};
struct Cutout : CutoutMaterial {
    bool visible = true;
    uint32_t instanceCount{};
    // Only populated for mixed batches; never copied into the material table.
    float cutoffs[maxDraws];
};
// Transform feedback keeps primitives in order, which serializes the vertex
// batches of RDNA3 even while inactive. Every draw's output range is known in
// advance, so a geometry shader can store its triangles by index instead.
struct CapturePush {
    VkDeviceAddress address{};
    uint32_t perInstance{}; // Zero leaves the draw uncaptured.
    uint32_t firstInstance{};
    uint32_t whole{}; // Keep triangles far outside the cascade: this capture is for reuse.
};
// A vertex shader whose position is light * (world * p - camera) and nothing
// else. Bindings are packed, so they differ between shaders.
struct RigidShader {
    static constexpr uint32_t none = ~0u;
    struct Slot { uint32_t set = none, binding{}; };
    Slot vertices[3]; // Pulled vertex streams.
    uint32_t world = none, view = none; // Set 0: WorldBuffer and SceneBuffer.
    uint64_t hash{};
    explicit operator bool() const { return world != none; }
};
struct CasterPipeline {
    VkPipeline pipeline{};
    CasterMaterial material{};
    bool strip{}, restart{}, instanced{};
    VkPipelineLayout direct{}; // Set only for the geometry shader path.
    VkPushConstantRange range{};
    RigidShader rigid;
    void push(VkCommandBuffer cb,const CapturePush& capture) const {
        vkCmdPushConstants(cb,direct,range.stageFlags,range.offset,sizeof(capture),&capture);
    }
};

void rememberCasterLayout(VkPipelineLayout, const VkPushConstantRange&);
void forgetCasterLayout(VkPipelineLayout);
void rememberCasterShader(VkShaderModule, const VkShaderModuleCreateInfo&, uint64_t hash);
void forgetCasterShader(VkShaderModule);
void trackCasterPipeline(const Device&, VkPipeline, const VkGraphicsPipelineCreateInfo&);
void forgetCasterPipeline(VkPipeline);
CasterPipeline casterPipeline(VkPipeline);
void destroyCasters();

uint64_t casterFrame();
void advanceCasterFrame();
bool beginCasters(const Device&, VkCommandBuffer, VkImage atlas, uint32_t layer, bool clear, VkSubpassContents);
void skipCaster(VkCommandBuffer);
struct FeedbackStream {
    VkDeviceSize next{}, limit{};
    VkBuffer counter{};
    VkDeviceSize counterOffset{};
    void end(VkCommandBuffer cb) {
        if(counter)vkCmdEndTransformFeedbackEXT(cb,0,1,&counter,&counterOffset);
        else if(limit)vkCmdEndTransformFeedbackEXT(cb,0,0,nullptr,nullptr);
        counter={};
        limit=0;
    }
};
struct RigidDraw;
bool beginStream(VkCommandBuffer, FeedbackStream&, const CasterPipeline&, uint64_t triangles, uint32_t instances,
                 uint32_t firstInstance, const Cutout* cutout, bool restart, const RigidDraw*);
// Whether cached meshes represent the draw. Some also need a capture: to compare
// with, or for instances that move.
enum class Reuse { None, Placed, PlacedAndCaptured };
Reuse drawCached(VkCommandBuffer, const RigidDraw&);
void endCasters(VkCommandBuffer);
bool buildScene(const Device&, VkCommandBuffer, uint64_t frame, uint32_t cascades, ShadowFrame&);
bool buildReceivers(const Device&, VkCommandBuffer, uint64_t frame, ShadowFrame&);
void destroyScene();
}
