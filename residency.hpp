#pragma once
#include "render.hpp"

namespace sotr {
// Count what the companion allocates from here on, also inside the upscaler libraries.
// Safe from any thread. Call once volk and the device's loader are set; both are replaced.
void trackMemory(Device&, bool priorities);
// The game asks for its memory budget every frame and stays inside it. It cannot know what we are
// about to allocate, so leave that out of the answer. Otherwise a level fills a small card first, our
// buffers push it over the edge, and the driver parks them in system memory for the whole session.
void memoryProperties2(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2*);
} // namespace sotr
