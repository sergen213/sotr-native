#include "intel.hpp"
#include "menu.hpp"
#include "xess/d3d12.hpp"
#include "xess/latency.hpp"

#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <memory>
#include <thread>
#include <unistd.h>

namespace sotr {
namespace {
using Clock = std::chrono::steady_clock;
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
    Xell xell, second; // The second one only belongs to the second copy of the DLL: the game sleeps and counts by the first.
    std::unique_ptr<FrameGeneration> frames;
    unsigned generator{};
    VkExtent2D output{}, render{};
    bool ready{};

    // Empty when it runs, otherwise the reason.
    std::string start(const Device& device, uint32_t hertz) {
        using State = FrameGeneration::State;
        const auto& folder = intelFolder();
        std::string why;
        d3d12 = D3d12::create(device, library().c_str(), why);
        if (!d3d12) return why;
        if (!Xell::load(folder.c_str())) return "libxell.dll cannot be loaded";
        for (auto* one : {&xell, &second})
            if (const int r = one == &xell || generator == XessFour ? one->create(d3d12->device()) : 0; r < 0) return Xell::reason(r);
        frames = std::make_unique<FrameGeneration>(d3d12.get(), xell.context(), folder.c_str(), output, render, false, hertz, second.context());
        const auto limit = Clock::now() + std::chrono::seconds(10);
        while (frames->state() == State::Starting && Clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (frames->state() != State::Ready) return frames->state() == State::Failed ? frames->reason() : "it did not start within 10 seconds";
        for (auto* one : {&xell, &second})
            if (const int r = one->context() ? one->setMode(true, 0) : 0; r < 0) return Xell::reason(r);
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

void startIntel(const Device& device, unsigned generator, VkExtent2D output, VkExtent2D render, uint32_t hertz) {
    const auto same = [](VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; };
    if (session && session->generator == generator && same(session->output, output) && same(session->render, render)) return;
    stopIntel();
    session = std::make_unique<Session>();
    session->generator = generator;
    session->output = output;
    session->render = render;
    const auto begin = Clock::now();
    std::string why;
    {
        const QuietQueue quiet(device.device);
        why = session->start(device, hertz);
    }
    if (why.empty()) {
        const std::chrono::duration<double, std::milli> took = Clock::now() - begin;
        std::fprintf(stderr, "[SOTR] XeSS frame generation %s with XeLL %s: ready after %.0f ms\n", generator == XessFour ? "4x" : "2x", Xell::version(), took.count());
        useXell(&session->xell);
        session->ready = true;
    } else {
        std::fprintf(stderr, "[SOTR] XeSS frame generation is not available: %s\n", why.c_str());
        withdraw(Generation, generator);
    }
}
FrameGeneration* intelFrames() { return session && session->ready ? session->frames.get() : nullptr; }
void stopIntel() {
    if (!session) return;
    useXell(nullptr);
    // A thread that hangs in the DLL or the driver keeps what it uses.
    if (session->frames && !session->frames->finish()) (void)session.release();
    session.reset();
}
} // namespace sotr
