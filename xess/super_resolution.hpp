#pragma once
#include "../render.hpp"
#include <atomic>
#include <span>
#include <thread>

struct _xess_context_handle_t;

namespace sotr {
// Intel XeSS Super Resolution, from Intel's own libxess.dll. Results are Intel's codes: 0 is fine,
// above 0 a warning, below 0 a failure. Any thread may call, but only one at a time.
class Xess {
    _xess_context_handle_t* context{};
    VkExtent2D render{}, output{};
    enum { Closed, Building, Uploading, Ready, Failed } state{};
    std::thread uploader;
    std::atomic<bool> uploaded{};
    int uploadResult{};
    int upload();

public:
    // From the smallest input to the largest.
    enum class Quality { UltraPerformance = 100, Performance, Balanced, Quality, UltraQuality, UltraQualityPlus, NativeAA };
    struct Needs { // Belongs to the DLL and stays valid.
        uint32_t apiVersion{};
        std::span<const char* const> instanceExtensions, deviceExtensions;
        const void* features{}; // A pNext chain of VkPhysicalDevice...Features with only the required ones set.
    };
    struct Sizes {
        VkExtent2D best{}, smallest{}, largest{};
    };

    // Loads the DLL from this folder once. False without it, after printing why.
    static bool load(const char* folder);
    static const char* version(); // Of the loaded DLL.
    // What to enable for this physical device, before the device exists. Negative: it does not qualify.
    static int needs(const Device&, Needs&);

    Xess() = default;
    ~Xess(); // When the GPU is idle.
    Xess(const Xess&) = delete;
    Xess& operator=(const Xess&) = delete;

    // Cheap, and enough for sizes().
    int open(const Device&);
    // The input that a setting wants for an output.
    int sizes(VkExtent2D output, Quality, Sizes&) const;
    // Once per object: another size needs a new one. Starts building pipelines in the background. The output image is R8G8B8A8_UNORM or, at the size of the input, B10G11R11.
    int create(const Device&, VkExtent2D render, VkExtent2D output);
    // Ask every frame until it is not 0: 1 is ready for dispatch(), negative has failed. Never waits.
    // Until then ask nothing else: a thread of ours uploads the network once the pipelines are built,
    // with one submission to the graphics queue.
    int ready();
    // Depth, motion and jitter are those of FSR. The output is in GENERAL, the inputs there or readable, and stay so.
    int dispatch(VkCommandBuffer, const TemporalFrame&, const Image& color, const Image& depth, const Image& motion,
                 const Image& output, bool reset);
};
} // namespace sotr
