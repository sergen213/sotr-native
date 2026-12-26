#include "../frames.hpp"
#include <cstdio>
#include <vector>

namespace {
VkCommandBuffer buffer(uintptr_t n) { return reinterpret_cast<VkCommandBuffer>(n * 16); }
bool expect(bool ok, const char* what) {
    if (!ok) std::fprintf(stderr, "Frame queue: %s\n", what);
    return ok;
}
} // namespace

// How many images a swapchain needs, and which generated one goes to which flip.
bool choices() {
    using sotr::imageForFlip;
    const float one[]{0.5f}, two[]{1 / 3.f, 2 / 3.f}, three[]{0.25f, 0.5f, 0.75f};
    for (uint32_t i = 0; i < 3; ++i)
        if (!expect(imageForFlip(i, 3, three) == i && imageForFlip(std::min(i, 1u), 2, two) == std::min(i, 1u), "all images, but not in order")) return false;
    return expect(imageForFlip(0, 1, one) == 0 && imageForFlip(0, 1, three) == 1, "a single flip is halfway") &&
           expect(imageForFlip(0, 2, three) == 0 && imageForFlip(1, 2, three) == 2, "two flips take the outer two of three images") &&
           expect(sotr::swapchainImages(2, 3, 0, 1) == 5 && sotr::swapchainImages(5, 3, 0, 1) == 6 && sotr::swapchainImages(2, 3, 4, 1) == 4,
                  "the swapchain for one generated image has changed") &&
           expect(sotr::swapchainImages(3, 2, 0, 3) == 6 && sotr::swapchainImages(2, 4, 8, 3) == 8, "too few images for three generated ones");
}

int main() {
    if (!choices()) return 1;
    sotr::FrameQueue queue;
    using List = std::vector<VkCommandBuffer>;
    // The usual order: record, submit, close, present.
    if (!expect(queue.record(buffer(1)) == 1 && queue.submit(List{buffer(9), buffer(1)}) == 1, "first frame lost")) return 1;
    if (!expect(queue.present() == 0, "shown before its last submission")) return 1;
    queue.close();
    if (!expect(queue.present() == 1 && queue.present() == 0, "a frame must be shown exactly once")) return 1;

    // The next frame is recorded before the last one is presented. It must neither wait nor be shown early.
    queue.record(buffer(2));
    queue.submit(List{buffer(2)});
    queue.close();
    if (!expect(queue.record(buffer(3)) == 3 && !queue.full(), "recording ahead must not wait")) return 1;
    if (!expect(queue.present() == 2, "wrong frame while the next is recorded")) return 1;

    // Even its scene may be submitted before that present.
    queue.submit(List{buffer(3)});
    queue.close();
    queue.record(buffer(4));
    queue.submit(List{buffer(4)});
    if (!expect(queue.present() == 3, "the next scene replaced this frame")) return 1;
    if (!expect(queue.present() == 0, "a present without a new last submission shows nothing new")) return 1;
    queue.close();
    if (!expect(queue.present() == 4, "lost the frame after an early submission")) return 1;

    // A frame that never reaches the screen, and its command buffer that comes back later.
    queue.record(buffer(5));
    queue.record(buffer(5));
    if (!expect(queue.submit(List{buffer(5)}) == 6, "took an old recording of the same buffer")) return 1;
    queue.close();
    if (!expect(queue.present() == 6 && !queue.full(), "a lost frame must not stay in the queue")) return 1;

    for (unsigned i = 0; i < queue.size; ++i) queue.record(buffer(20 + i));
    if (!expect(queue.full(), "more frames than descriptors")) return 1;
    queue.forget();
    if (!expect(!queue.full() && queue.submit(List{buffer(20)}) == 0, "forgotten frames came back")) return 1;
}
