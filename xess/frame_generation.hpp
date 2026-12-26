#pragma once
#include "../render.hpp"

#include <memory>
#include <span>
#include <string>

struct _xell_context_handle_t;

namespace sotr {
class D3d12;

// Intel XeSS Frame Generation as a plain interpolator: two rendered pictures in, the one between them out.
// Showing them, and when, stays with the caller. Everything that can block runs on a thread of its own.
// Intel's DLL supports one at a time and on other GPUs only makes the picture in the middle. For three pictures a
// second copy of the same file, with a Xell of its own, takes that one for a rendered one and makes those at 1/4 and
// 3/4. Also on Intel's GPUs: the DLL could make them alone there, but nobody here has one to see how it hands them over.
//
// For each rendered frame: acquire() a slot, fill its pictures, signal its value on inputs(), submit(), result(),
// and release() once nothing reads `generated` any more. Pictures and values are used in the order of acquire().
class FrameGeneration {
public:
    enum class State { Starting, Ready, Failed };
    // The pictures are the game's. All commands have to leave them in, and may expect them in, `layout`.
    struct Slot {
        Image color;         // Without the HUD, as shown on the display. R8G8B8A8_UNORM, output size, also a storage image.
        Image depth, motion; // R32_SFLOAT and R16G16_SFLOAT, render size.
        Image halfDepth, halfMotion; // As depth and motion, from class Halfway. Only for three pictures.
        Image generated[mostGenerated]; // R8G8B8A8_UNORM, output size, one for each of times(). For copies and sampling.
        uint64_t value;      // Signal this on inputs() once the first three are complete. A dropped frame need not.
    };
    struct Frame {
        uint32_t number;      // The one that XeLL got: one more than the last submit() or skip().
        float view[16], projection[16]; // Row-major, without jitter.
        float jitterX, jitterY;         // In pixels, -0.5 to 0.5.
        float motionScaleX, motionScaleY; // To pixels of the render size, from this frame to the one before.
        bool cut;           // The frame before shows something else.
    };
    struct Result {
        enum { Pending, None, Ready } state;
        // Ready: `generated` is complete once outputs() reaches this. The signal and all it depends on are submitted,
        // so the game's queue may wait for it.
        uint64_t value;
        const char* reason; // None: why.
    };

    // Returns at once; state() tells how it went. Without D3D12, a DLL or support by the GPU that is Failed with a
    // reason(), and everything below stays harmless: acquire() gives nothing. `latency` belongs to a Xell on the same D3d12, which has to be
    // switched on before the first submit() and to outlive this. `folder` holds libxess_fg.dll. With `second`, which
    // belongs to another such Xell, there are three pictures instead of one.
    // The size, render size and depth direction are fixed: for others make a new one, which takes some 30 ms.
    FrameGeneration(D3d12*, _xell_context_handle_t* latency, const char* folder, VkExtent2D output, VkExtent2D render, bool reversedDepth, uint32_t hertz, _xell_context_handle_t* second = nullptr);
    // The game's GPU work on the slots has to be done, and no other call may still run. When the thread hangs in the
    // DLL or the driver, everything it uses stays allocated for good: call finish() first and then keep the D3d12
    // and the Xell alive as well.
    ~FrameGeneration();
    bool finish(uint64_t nanoseconds = 2'000'000'000); // Ends the thread. False: it hangs. Nothing else works after it.
    FrameGeneration(const FrameGeneration&) = delete;
    FrameGeneration& operator=(const FrameGeneration&) = delete;

    State state() const;
    const char* reason() const; // After Failed.
    static std::span<const char* const> deviceExtensions(); // For the game's device, besides timeline semaphores.
    // Timeline semaphores of the game's device.
    VkSemaphore inputs() const;
    VkSemaphore outputs() const;

    // None of these block. Any thread, at the same time, as long as submit() and skip() keep the order of the frames.
    Slot* acquire(); // Null: all in use.
    void submit(Slot*, const Frame&); // After the queue submission that signals `value`.
    void skip(uint32_t number); // For a frame without a slot, as XeLL needs every number. Costs the next one its result.
    // The GPU no longer reads `generated`. Also gives back a slot that was never submitted, whether its value was
    // signalled or not. Its pictures may then still be written: let the next commands wait for those writes. One that
    // is still Pending comes back into use when the thread is through with it.
    void release(Slot*);
    // On from the start. Off, for menus and loading screens: frames only keep XeLL's count, and nothing is generated.
    // Holds from the next submit() or skip() on that the thread gets to.
    void enable(bool);
    // When its pictures are, between the rendered one before (0) and the slot's (1), rising. The same for every slot.
    std::span<const float> times() const;
    // Waits up to this long for more than Pending. `picture` counts as times() does.
    Result result(Slot*, uint64_t nanoseconds = 0, uint32_t picture = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace sotr
