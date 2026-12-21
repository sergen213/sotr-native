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
struct CasterPipeline {
    VkPipeline pipeline{};
    CasterMaterial material{};
    bool strip{}, restart{};
};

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
bool beginStream(VkCommandBuffer, FeedbackStream&, uint64_t triangles, const Cutout* cutout, bool restart);
void endCasters(VkCommandBuffer);
bool buildScene(const Device&, VkCommandBuffer, uint64_t frame, uint32_t cascades, ShadowFrame&);
bool buildReceivers(const Device&, VkCommandBuffer, uint64_t frame, ShadowFrame&);
void destroyScene();
}
