#pragma once
#include <cstdint>

struct ID3D12Device;
struct _xell_context_handle_t;

namespace sotr {
// Intel Xe Low Latency, from Intel's own libxell.dll. Results are Intel's codes: 0 is fine, below 0 a failure.
// A frame has one number, counting up. sleep(), the markers and XeSS Frame Generation must all get the same one.
class Xell {
    _xell_context_handle_t* handle{};

public:
    // The first six are required for every frame, each after its sleep().
    enum class Marker { SimulationStart, SimulationEnd, SubmitStart, SubmitEnd, PresentStart, PresentEnd, InputSample };
    struct Report { // Nanoseconds of host's QueryPerformanceCounter, 0 when the marker is missing.
        uint32_t frame;
        uint64_t simulationStart, simulationEnd, submitStart, submitEnd, presentStart, presentEnd, reserved[5];
    };
    static constexpr int reportCount = 64;

    // Loads the DLL from this folder once. False without it, after printing why.
    static bool load(const char* folder);
    static const char* version(); // Of the loaded DLL.
    static const char* reason(int result);

    Xell() = default;
    ~Xell() { destroy(); }
    Xell(const Xell&) = delete;
    Xell& operator=(const Xell&) = delete;

    // Works on any GPU. Without XeSS Frame Generation, GPUs that are not Intel's just get no shorter latency.
    int create(ID3D12Device*);
    // When the GPU is idle and after XeSS Frame Generation has gone.
    void destroy();
    _xell_context_handle_t* context() const { return handle; } // For xefgSwapChainSetLatencyReduction.

    // When the GPU is idle. The shortest time between two frames in microseconds is a frame limit, 0 for none.
    int setMode(bool lowLatency, uint32_t minimumIntervalUs);
    int mode(bool& lowLatency, uint32_t& minimumIntervalUs) const;

    // Before the game samples its input, once per frame. Waits.
    int sleep(uint32_t frame);
    // From any thread.
    int mark(uint32_t frame, Marker);
    int reports(Report (&)[reportCount]) const;
};
} // namespace sotr
