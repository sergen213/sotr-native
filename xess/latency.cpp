#include "latency.hpp"
#include "win32.hpp"

#include <xell/xell.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/prctl.h>
#include <thread>

// xell_d3d12.h wants Windows' d3d12.h for this one function.
extern "C" xell_result_t xellD3D12CreateContext(ID3D12Device*, xell_context_handle_t*);

namespace sotr {
namespace {
static_assert(sizeof(Xell::Report) == sizeof(xell_frame_report_t) && offsetof(Xell::Report, presentEnd) == offsetof(xell_frame_report_t, m_present_end_ts));
static_assert(int(Xell::Marker::PresentEnd) == XELL_PRESENT_END && int(Xell::Marker::InputSample) == XELL_INPUT_SAMPLE);

// Intel's header describes the functions, the DLL has them with Microsoft's calling convention.
template <class R, class... A> auto windows(R (*)(A...)) -> R(MSABI*)(A...);
#define FUNCTIONS(X) \
    X(xellGetVersion) X(xellD3D12CreateContext) X(xellDestroyContext) X(xellSetLoggingCallback) X(xellSetSleepMode) \
    X(xellGetSleepMode) X(xellSleep) X(xellAddMarkerData) X(xellGetFramesReports)
struct {
#define X(name) decltype(windows(&::name)) name;
    FUNCTIONS(X)
#undef X
    char version[24];
} dll;
template <class F, class... A> int call(F function, A... args) { return host::call(XELL_RESULT_ERROR_UNKNOWN, function, args...); }

// XeLL waits by asking for the time until it has come, which would keep a core busy for most of each frame.
// Its clock therefore naps once a sleep() has asked more often than it does when there is nothing to wait for.
thread_local unsigned asked; // 0 outside sleep().
MSABI int64_t performanceCounter() {
    if (asked && ++asked > 64) std::this_thread::sleep_for(std::chrono::microseconds(20));
    int64_t ticks;
    static const auto counter = reinterpret_cast<int32_t(MSABI*)(int64_t*)>(host::standIn("QueryPerformanceCounter"));
    counter(&ticks);
    return ticks;
}

// Of the DLL's own threads too.
MSABI void log(const char* message, xell_logging_level_t level) {
    std::fprintf(stderr, "[SOTR] XeLL %s: %s\n", level >= XELL_LOGGING_LEVEL_WARNING ? "warns" : "says", message);
}
} // namespace

bool Xell::load(const char* folder) {
    static const bool loaded = [&] {
        static const host::Export clock{"_Query_perf_counter", reinterpret_cast<void*>(performanceCounter)};
        host::provide({&clock, 1});
        auto* module = host::load((std::string(folder) + "/libxell.dll").c_str());
        if (!module) return false;
        bool complete = true;
#define X(name) complete &= (dll.name = reinterpret_cast<decltype(dll.name)>(host::symbol(module, #name))) != nullptr;
        FUNCTIONS(X)
#undef X
        xell_version_t version{};
        if (!complete || call(dll.xellGetVersion, &version) < 0) {
            std::fprintf(stderr, "[SOTR] XeLL: %s/libxell.dll is not a version that we know\n", folder);
            return false;
        }
        std::snprintf(dll.version, sizeof(dll.version), "%u.%u.%u", version.major, version.minor, version.patch);
        return true;
    }();
    return loaded;
}

const char* Xell::version() { return dll.version; }

const char* Xell::reason(int result) {
    switch (result) {
    case XELL_RESULT_SUCCESS: return "ok";
    case XELL_RESULT_ERROR_UNSUPPORTED_DEVICE: return "the GPU is not supported";
    case XELL_RESULT_ERROR_UNSUPPORTED_DRIVER: return "the driver is not supported";
    case XELL_RESULT_ERROR_UNINITIALIZED: return "not initialized";
    case XELL_RESULT_ERROR_INVALID_ARGUMENT: return "invalid argument";
    case XELL_RESULT_ERROR_DEVICE: return "Direct3D 12 failed";
    case XELL_RESULT_ERROR_NOT_IMPLEMENTED: return "not implemented";
    case XELL_RESULT_ERROR_INVALID_CONTEXT: return "no context";
    case XELL_RESULT_ERROR_UNSUPPORTED: return "not supported in this configuration";
    default: return "an unknown failure";
    }
}

int Xell::create(ID3D12Device* device) {
    if (handle) return XELL_RESULT_SUCCESS;
    if (!*dll.version) return XELL_RESULT_ERROR_UNINITIALIZED; // load() did not succeed.
    const int result = call(dll.xellD3D12CreateContext, device, &handle);
    if (result < 0 || !handle) {
        handle = nullptr;
        return result < 0 ? result : XELL_RESULT_ERROR_UNKNOWN;
    }
    static const auto level = [] {
        const char* trace = std::getenv("SOTR_TRACE");
        return trace && !std::strcmp(trace, "1") ? XELL_LOGGING_LEVEL_DEBUG : XELL_LOGGING_LEVEL_WARNING;
    }();
    call(dll.xellSetLoggingCallback, handle, level, reinterpret_cast<xell_app_log_callback_t>(log));
    return result;
}

void Xell::destroy() {
    if (handle) call(dll.xellDestroyContext, handle);
    handle = nullptr;
}

int Xell::setMode(bool lowLatency, uint32_t minimumIntervalUs) {
    xell_sleep_params_t params{};
    params.minimumIntervalUs = minimumIntervalUs;
    params.bLowLatencyMode = lowLatency;
    return handle ? call(dll.xellSetSleepMode, handle, &params) : XELL_RESULT_ERROR_INVALID_CONTEXT;
}

int Xell::mode(bool& lowLatency, uint32_t& minimumIntervalUs) const {
    xell_sleep_params_t params{};
    const int result = handle ? call(dll.xellGetSleepMode, handle, &params) : XELL_RESULT_ERROR_INVALID_CONTEXT;
    lowLatency = params.bLowLatencyMode, minimumIntervalUs = params.minimumIntervalUs;
    return result;
}

int Xell::sleep(uint32_t frame) {
    if (!handle) return XELL_RESULT_ERROR_INVALID_CONTEXT;
    asked = 1;
    const int slack = prctl(PR_GET_TIMERSLACK);
    prctl(PR_SET_TIMERSLACK, 1); // XeLL adds a late end to every frame: with Linux' usual 50 us, 60 fps become 59.6.
    const int result = call(dll.xellSleep, handle, frame);
    prctl(PR_SET_TIMERSLACK, slack);
    asked = 0;
    return result;
}

int Xell::mark(uint32_t frame, Marker marker) {
    return handle ? call(dll.xellAddMarkerData, handle, frame, xell_latency_marker_type_t(marker)) : XELL_RESULT_ERROR_INVALID_CONTEXT;
}

int Xell::reports(Report (&out)[reportCount]) const {
    return handle ? call(dll.xellGetFramesReports, handle, reinterpret_cast<xell_frame_report_t*>(out)) : XELL_RESULT_ERROR_INVALID_CONTEXT;
}
} // namespace sotr
