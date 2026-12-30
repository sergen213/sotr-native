#pragma once
#include "render.hpp"

namespace sotr {
enum class CasterMaterial : uint32_t {
    Opaque, Alpha, Red, InstanceAlpha, ScaledAlpha, SelectAlpha, MaskedAlpha,
    Layered, LayeredDetail, LayeredTerrain, Fade, FadeAlpha, FadeScaledAlpha,
    // Its holes cannot be computed. Where a ray meets it, the pixel keeps the game's own shadow. Leaving such a
    // draw out instead would switch every shadow of its cascade each time it comes or goes.
    Unknown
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
};
struct CasterPipeline {
    VkPipeline pipeline{};
    CasterMaterial material{};
    bool strip{}, restart{}, instanced{};
    VkPipelineLayout direct{}; // Set only for the geometry shader path.
    VkPushConstantRange range{};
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

// What the ray lists of a light can use: their arguments, and up to 32 bytes per pixel.
constexpr VkDeviceSize rayListBytes(VkExtent2D size) { return 2048+32*VkDeviceSize(size.width)*size.height; }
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
bool beginStream(VkCommandBuffer, FeedbackStream&, const CasterPipeline&, uint64_t triangles, uint32_t instances,
                 uint32_t firstInstance, const Cutout* cutout, bool restart);
void endCasters(VkCommandBuffer);
bool buildScene(const Device&, VkCommandBuffer, uint64_t frame, uint32_t cascades, ShadowFrame&);
bool buildReceivers(const Device&, VkCommandBuffer, uint64_t frame, ShadowFrame&);
void destroyScene();
}
