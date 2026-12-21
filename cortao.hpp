#pragma once
#include "render.hpp"

namespace sotr {
// Hold the effects lock for both calls; destroy only after device idle.
// The AO depth and mask are quarter-size; material normals are at render resolution.
bool cortao(const Device&, VkCommandBuffer, const Image& depth, const Image& normals,
            const Image& mask, VkDescriptorBufferInfo camera);
void destroyCortao();
}
