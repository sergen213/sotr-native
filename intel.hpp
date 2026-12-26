#pragma once
#include "render.hpp"
#include "xess/frame_generation.hpp"

#include <string>

namespace sotr {
// XeSS frame generation, 2x or 4x, with what it does not run without: a D3D12 device and Intel's latency limiter.
// They are made and released together. All calls under the layer's lock for effects.

// The folder with Intel's DLLs next to this library: as the installer or as the SDK has them. Empty without them.
const std::string& intelFolder();
bool intelGenerationInstalled(); // Also the D3D12 library.
// Takes up to a tenth of a second, and no time when this one already runs at these sizes. A failure withdraws the choice.
void startIntel(const Device&, unsigned generator, VkExtent2D output, VkExtent2D render, uint32_t hertz);
FrameGeneration* intelFrames(); // Null when it does not run.
void stopIntel(); // The GPU has finished with its pictures.
} // namespace sotr
