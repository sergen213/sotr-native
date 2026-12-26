#include "intel.hpp"
#include "menu.hpp"
#include "xess/d3d12.hpp"
#include "xess/latency.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <memory>
#include <thread>
#include <unistd.h>

namespace sotr {
namespace {
std::string find(const char* file) {
    Dl_info self{};
    if (!dladdr(reinterpret_cast<void*>(&stopIntel), &self)) return {};
    std::string base(self.dli_fname);
    base.resize(base.rfind('/') + 1);
    for (auto* place : {"sotr-native/xess/", "XeSS_SDK_3.0.2/bin/"})
        if (!access((base + place + file).c_str(), R_OK)) return base + place;
    return {};
}
const std::string& library() {
    static const auto path = [] {
        const std::string name = "libvkd3d-proton-d3d12core.so", folder = find(name.c_str());
        return folder.empty() ? folder : folder + name;
    }();
    return path;
}

struct Session { // Released from the bottom up.
    std::unique_ptr<D3d12> d3d12;
    Xell xell;
    std::unique_ptr<FrameGeneration> frames;
    VkExtent2D output{}, render{};
    std::atomic<bool> ready{};
    std::jthread starter; // Making a D3D12 device takes too long for a frame.

    std::string start(const Device& device, uint32_t hertz, std::stop_token stop) {
        const auto& folder = intelFolder();
        std::string why;
        d3d12 = D3d12::create(device, library().c_str(), why);
        if (!d3d12) return why;
        if (!Xell::load(folder.c_str())) return "libxell.dll cannot be loaded";
        if (const int r = xell.create(d3d12->device()); r < 0) return Xell::reason(r);
        frames = std::make_unique<FrameGeneration>(d3d12.get(), xell.context(), folder.c_str(), output, render, false, hertz);
        while (frames->state() == FrameGeneration::State::Starting && !stop.stop_requested())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (frames->state() == FrameGeneration::State::Failed) return frames->reason();
        if (const int r = xell.setMode(true, 0); r < 0) return Xell::reason(r);
        return {};
    }
};
std::unique_ptr<Session> session;
} // namespace

const std::string& intelFolder() {
    static const auto folder = find("libxess.dll");
    return folder;
}
bool intelGenerationInstalled() {
    return !library().empty() && !access((intelFolder() + "libxess_fg.dll").c_str(), R_OK) && !access((intelFolder() + "libxell.dll").c_str(), R_OK);
}

void startIntel(const Device& device, VkExtent2D output, VkExtent2D render, uint32_t hertz) {
    const auto same = [](VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; };
    if (session && same(session->output, output) && same(session->render, render)) return;
    stopIntel();
    session = std::make_unique<Session>();
    session->output = output;
    session->render = render;
    session->starter = std::jthread([device, hertz, s = session.get()](std::stop_token stop) {
        const auto begin = std::chrono::steady_clock::now();
        const auto why = s->start(device, hertz, stop);
        if (stop.stop_requested()) return;
        if (why.empty()) {
            const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - begin;
            std::fprintf(stderr, "[SOTR] XeSS frame generation with XeLL %s: ready after %.0f ms\n", Xell::version(), took.count());
            useXell(&s->xell);
            s->ready = true;
        } else {
            std::fprintf(stderr, "[SOTR] XeSS frame generation is not available: %s\n", why.c_str());
            withdraw(Generation, XessGenerator);
        }
    });
}
FrameGeneration* intelFrames() { return session && session->ready ? session->frames.get() : nullptr; }
void stopIntel() {
    if (!session) return;
    session->starter = {};
    useXell(nullptr);
    // A thread that hangs in the DLL or the driver keeps what it uses.
    if (session->frames && !session->frames->finish()) (void)session.release();
    session.reset();
}
} // namespace sotr
