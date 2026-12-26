#pragma once
#include "../render.hpp"

#include <memory>
#include <string>

struct _xell_context_handle_t;

namespace sotr {
class D3d12;

// Intel XeSS Frame Generation as a plain interpolator: two rendered pictures in, the one between them out.
// Showing them, and when, stays with the caller. Everything that can block runs on a thread of its own.
//
// For each rendered frame: acquire() a slot, copy into its pictures and signal its value on inputs(), submit(),
// then result() and finally release().
class FrameGeneration {
public:
    enum class State { Starting, Ready, Failed };
    // The pictures are the game's. All commands have to leave them in, and may expect them in, `layout`.
    struct Slot {
        Image color;         // Without the HUD, as shown on the display. R8G8B8A8_UNORM, output size.
        Image depth, motion; // R32_SFLOAT and R16G16_SFLOAT, render size.
        Image generated;     // R8G8B8A8_UNORM, output size.
        uint64_t value;      // Signal this on inputs() once the first three are complete.
    };
    struct Frame {
        uint32_t number;      // The one that XeLL got. After a gap nothing is generated.
        float view[16], projection[16]; // Row-major, without jitter.
        float jitterX, jitterY;         // In pixels, -0.5 to 0.5.
        float motionScaleX, motionScaleY; // To pixels of the render size, from this frame to the one before.
        float milliseconds; // Since the frame before.
        bool cut;           // The frame before shows something else.
    };
    struct Result {
        enum { Pending, None, Ready } state;
        uint64_t value;     // Ready: `generated` is complete once outputs() reaches this.
        const char* reason; // None: why.
    };

    // Returns at once; state() tells how it went. `latency` belongs to a Xell on the same D3d12, which has to be
    // switched on before the first submit() and to outlive this. `folder` holds libxess_fg.dll.
    FrameGeneration(D3d12&, _xell_context_handle_t* latency, const char* folder, VkExtent2D output, VkExtent2D render, bool reversedDepth, uint32_t hertz);
    ~FrameGeneration(); // The game's GPU work on the slots has to be done.
    FrameGeneration(const FrameGeneration&) = delete;
    FrameGeneration& operator=(const FrameGeneration&) = delete;

    State state() const;
    const char* reason() const; // After Failed.
    // Timeline semaphores of the game's device.
    VkSemaphore inputs() const;
    VkSemaphore outputs() const;

    // None of these block, any thread.
    Slot* acquire(); // Null: all in use.
    void submit(Slot*, const Frame&); // After the queue submission that signals `value`.
    void release(Slot*); // The GPU no longer reads `generated`. Also gives back a slot that was never submitted.
    // Waits up to this long for more than Pending.
    Result result(Slot*, uint64_t nanoseconds = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace sotr
