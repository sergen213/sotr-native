#pragma once
#include "render.hpp"

namespace sotr {
// SOTR_VISIBILITY=<folder> records what every draw contributed to the picture.
// Without it nothing is installed and the game's commands keep their own path.
bool visibilityWanted();
void installVisibility(const Device&);
PFN_vkVoidFunction visibilityProc(const char*);
// Implemented by the layer, which already tracks descriptors and mappings.
VkDescriptorBufferInfo boundBuffer(VkDescriptorSet, unsigned binding, uint32_t count, const uint32_t* offsets);
Image boundImage(VkDescriptorSet, unsigned binding);
uint32_t dynamicOffsets(VkDescriptorSet);
uint64_t boundTextures(VkDescriptorSet);
}
