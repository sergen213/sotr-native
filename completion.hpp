#pragma once
#include "render.hpp"

namespace sotr {
// GPU progress. A point is one submission on a single increasing timeline, a frame is
// everything up to one present. Files that only release things later than their last use
// need frameValue() and completed() from render.hpp.
void openCompletion(VkDevice, bool timeline);
void closeCompletion(); // The device is idle.

// The caller owns the queue for these, as for vkQueueSubmit.
VkResult submitPlain(VkQueue, uint32_t count, const VkSubmitInfo*, VkFence);
// Also makes a new point. With a fence of the game and no timeline there is none.
// Takes the values of other timelines, but no other extension.
VkResult submitPoint(VkQueue, const VkSubmitInfo*, VkFence);
// Whether a point since the last present covers everything submitted for this one.
bool frameCovered();
VkResult submitFramePoint(VkQueue); // Otherwise make one without commands.
uint64_t lastPoint();
VkResult waitPoint(uint64_t);

uint64_t endFrame(); // Returns the number of the frame that just ended.
VkResult waitFrame(uint64_t);
} // namespace sotr
