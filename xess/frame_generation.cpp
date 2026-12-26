#include "frame_generation.hpp"
#include "dxgi.hpp"
#include "win32.hpp"

#include <xess_fg/xefg_swapchain_d3d12.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace sotr {
namespace {
// Intel's headers declare the functions for the compiler's own calling convention.
template <class> struct Microsofts;
template <class R, class... A> struct Microsofts<R(A...)> { using type = R(MSABI*)(A...); };

#define FG_CALLS(X) X(xefgSwapChainD3D12CreateContext) X(xefgSwapChainSetLoggingCallback) X(xefgSwapChainSetLatencyReduction) \
    X(xefgSwapChainD3D12InitFromSwapChainDesc) X(xefgSwapChainD3D12GetSwapChainPtr) X(xefgSwapChainSetEnabled) \
    X(xefgSwapChainD3D12TagFrameResource) X(xefgSwapChainTagFrameConstants) X(xefgSwapChainSetPresentId) \
    X(xefgSwapChainGetLastPresentStatus) X(xefgSwapChainDestroy)
struct Library {
#define X(name) Microsofts<decltype(::name)>::type name{};
    FG_CALLS(X)
#undef X
};
constexpr auto escaped = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;

const char* describe(xefg_swapchain_result_t result) {
    switch (result) {
#define X(name) case XEFG_SWAPCHAIN_RESULT_##name: return #name;
    X(WARNING_OLD_DRIVER) X(WARNING_TOO_FEW_FRAMES) X(WARNING_FRAMES_ID_MISMATCH) X(WARNING_MISSING_PRESENT_STATUS) X(WARNING_RESOURCE_SIZES_MISMATCH)
    X(SUCCESS) X(ERROR_UNSUPPORTED_DEVICE) X(ERROR_UNSUPPORTED_DRIVER) X(ERROR_UNINITIALIZED) X(ERROR_INVALID_ARGUMENT) X(ERROR_DEVICE_OUT_OF_MEMORY)
    X(ERROR_DEVICE) X(ERROR_NOT_IMPLEMENTED) X(ERROR_INVALID_CONTEXT) X(ERROR_OPERATION_IN_PROGRESS) X(ERROR_UNSUPPORTED) X(ERROR_CANT_LOAD_LIBRARY)
    X(ERROR_MISMATCH_INPUT_RESOURCES) X(ERROR_INCORRECT_OUTPUT_RESOURCES) X(ERROR_INCORRECT_INPUT_RESOURCES) X(ERROR_LATENCY_REDUCTION_UNSUPPORTED)
    X(ERROR_LATENCY_REDUCTION_FUNCTION_MISSING) X(ERROR_HRESULT_FAILURE) X(ERROR_DXGI_INVALID_CALL) X(ERROR_POINTER_STILL_IN_USE)
    X(ERROR_INVALID_DESCRIPTOR_HEAP) X(ERROR_WRONG_CALL_ORDER) X(ERROR_UNKNOWN)
#undef X
    }
    return "unknown result";
}
MSABI void logMessage(const char* message, xefg_swapchain_logging_level_t, void*) { std::fprintf(stderr, "[sotr-native] XeSS-FG: %s\n", message); }
} // namespace

struct FrameGeneration::Impl {
    static constexpr uint32_t slotCount = 4;
    struct Entry : Slot {
        enum { Free, Filling, Queued, Abandoned, Done } use = Free; // Abandoned: queued, but nobody wants the result.
        D3d12::Picture colorPicture, depthPicture, motionPicture, halfDepthPicture, halfMotionPicture, generatedPicture[mostGenerated];
        Com<ID3D12CommandAllocator> allocator[mostGenerated]; // By the picture that its commands lead to.
        uint64_t busyUntil[2]{}; // On the `fence` of both stages: D3D12 is done with all of it.
        Frame frame;
        Result results[mostGenerated];
    };
    struct Source { // Of a picture for the DLL.
        const D3d12::Picture &color, &depth, &motion;
        float scale; // Of the motion.
    };

    // One copy of the DLL with a swap chain and a queue of its own. It makes the picture between the last two that it got.
    // Only the thread below uses it. That is the one that calls Present, so what the DLL presents from it is the
    // generated picture. The rendered one follows from a thread of the DLL and goes to `discard`.
    struct Stage final : Screen {
        Impl& all;
        const uint32_t copy; // As in host::load().
        std::vector<std::pair<Entry*, uint32_t>> buffers; // Its generated pictures. The number behind the last one is that of `discard`.
        Library fg;
        xefg_swapchain_handle_t context{};
        Com<ID3D12CommandQueue> queue;
        Com<ID3D12GraphicsCommandList> list;
        Com<ID3D12Fence> fence;
        Com<ID3D12Resource> discard;
        // How far the DLL's own queue has got, which still copies a rendered picture when the generated one is long out.
        std::mutex presenting;
        Com<ID3D12Fence> presented;
        uint64_t lastPresented = 0;
        Com<IDXGISwapChain3> swapchain; // The DLL's, in front of ours.
        uint32_t current = ~0u; // In `buffers`, while make() presents.
        bool lost = false;
        uint64_t lastFence = 0;
        D3d12::Timeline* finished{};
        uint64_t lastFinished = 0; // Its value when the last generated picture is complete.

        Stage(Impl& owner, uint32_t number) : all(owner), copy(number) {}

        // ---- Screen: what the DLL takes for the display.
        uint32_t target() override { return std::this_thread::get_id() == all.own ? std::min(current, uint32_t(buffers.size())) : uint32_t(buffers.size()); }
        ID3D12Resource* buffer(uint32_t i) override {
            return i < buffers.size() ? buffers[i].first->generatedPicture[buffers[i].second].resource.get() : i == buffers.size() ? discard.get() : nullptr;
        }
        void present(ID3D12CommandQueue* from, UINT, UINT) override {
            {
                std::lock_guard one(presenting);
                from->Signal(presented.get(), ++lastPresented);
            }
            if (target() == buffers.size()) return;
            if (all.dx->signal(from, *finished, lastFinished + 1)) ++lastFinished;
            else lost = true;
        }

        template <class... A, class... B> xefg_swapchain_result_t call(xefg_swapchain_result_t(MSABI* function)(A...), B... args) {
            return host::call(escaped, function, args...);
        }
        bool fine(const char* what, xefg_swapchain_result_t result) { // Above zero: a warning.
            return result >= 0 || all.failed(std::string(what) + ": " + describe(result));
        }
#define FG_TRY(name, ...) fine(#name, call(fg.name, __VA_ARGS__))

        bool load() {
            auto module = host::load((all.folder + "/libxess_fg.dll").c_str(), copy);
            if (!module) return all.failed("libxess_fg.dll cannot be loaded from " + all.folder);
#define X(name) if (!(fg.name = reinterpret_cast<decltype(fg.name)>(host::symbol(module, #name)))) return all.failed("libxess_fg.dll has no " #name);
            FG_CALLS(X)
#undef X
            return true;
        }
        // After the pictures have been made.
        bool start(_xell_context_handle_t* latency) {
            const auto device = all.dx->device();
            D3D12_COMMAND_QUEUE_DESC direct{};
            D3D12_HEAP_PROPERTIES local{};
            local.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = all.output.width;
            desc.Height = all.output.height;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(device->CreateCommandQueue(&direct, IID_OUT(queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(fence))) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(presented))) ||
                FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_OUT(discard))))
                return all.failed("Out of GPU memory");
            for (auto& [entry, picture] : buffers)
                if (FAILED(device->CreateCommandAllocator(direct.Type, IID_OUT(entry->allocator[picture])))) return all.failed("Out of GPU memory");
            if (FAILED(device->CreateCommandList(0, direct.Type, buffers[0].first->allocator[buffers[0].second].get(), nullptr, IID_OUT(list))) || FAILED(list->Close()))
                return all.failed("D3D12 cannot record commands");

            if (!FG_TRY(xefgSwapChainD3D12CreateContext, device, &context)) return false;
            call(fg.xefgSwapChainSetLoggingCallback, context, host::tracing() ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR,
                 reinterpret_cast<xefg_swapchain_app_log_callback_t>(logMessage), nullptr);
            if (!FG_TRY(xefgSwapChainSetLatencyReduction, context, latency)) return false;
            DXGI_SWAP_CHAIN_DESC1 chain{};
            chain.Width = all.output.width;
            chain.Height = all.output.height;
            chain.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            chain.SampleDesc.Count = 1;
            chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            chain.BufferCount = UINT(buffers.size()) + 1;
            chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            chain.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            const auto window = reinterpret_cast<HWND>(1);
            const auto factory = makeFactory(this);
            xefg_swapchain_d3d12_init_params_t options{};
            options.initFlags = all.reversedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
            options.maxInterpolatedFrames = 1;
            return FG_TRY(xefgSwapChainD3D12InitFromSwapChainDesc, context, window, &chain, nullptr, queue.get(), factory.get(), &options) &&
                   FG_TRY(xefgSwapChainD3D12GetSwapChainPtr, context, __uuidof(IDXGISwapChain3), swapchain.raw());
        }
        bool enable(bool on) { return FG_TRY(xefgSwapChainSetEnabled, context, on); }

        void barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {resource, 0, from, to};
            list->ResourceBarrier(1, &b);
        }
        bool tag(uint32_t number, xefg_swapchain_resource_type_t type, const D3d12::Picture& picture) {
            xefg_swapchain_d3d12_resource_data_t data{};
            data.type = type;
            data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            data.resourceSize = {picture.image.size.width, picture.image.size.height};
            data.pResource = picture.resource.get();
            data.incomingState = D3D12_RESOURCE_STATE_COMMON;
            return FG_TRY(xefgSwapChainD3D12TagFrameResource, context, nullptr, number, &data);
        }
        bool show(uint32_t number) {
            if (!FG_TRY(xefgSwapChainSetPresentId, context, number)) return false;
            HRESULT result = E_FAIL;
            auto present = [&] { result = swapchain->Present(0, 0x200); }; // DXGI_PRESENT_ALLOW_TEARING
            const bool returned = host::guarded([](void* p) { (*static_cast<decltype(present)*>(p))(); }, &present);
            return (returned && SUCCEEDED(result)) || all.failed("XeSS-FG cannot present");
        }
        // Gives the DLL the next picture and takes the one between it and the last, unless `alone`. The queue waits for
        // the source already. The DLL gets a picture without the HUD as its back buffer, so nothing in it knows of a HUD.
        bool make(Entry& e, uint32_t picture, uint32_t number, const Source& source, bool alone) {
            const auto& frame = e.frame;
            const auto& allocator = e.allocator[picture];
            Com<ID3D12Resource> back;
            if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_OUT(back))) || FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.get(), nullptr))) return all.failed("D3D12 has lost the GPU");
            barrier(back.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(back.get(), source.color.resource.get());
            barrier(back.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
            list->Close();
            ID3D12CommandList* lists[]{list.get()};
            queue->ExecuteCommandLists(1, lists);
            back.reset();

            xefg_swapchain_frame_constant_data_t constants{};
            std::memcpy(constants.viewMatrix, frame.view, sizeof frame.view);
            std::memcpy(constants.projectionMatrix, frame.projection, sizeof frame.projection);
            constants.jitterOffsetX = frame.jitterX;
            constants.jitterOffsetY = frame.jitterY;
            constants.motionVectorScaleX = frame.motionScaleX * source.scale;
            constants.motionVectorScaleY = frame.motionScaleY * source.scale;
            constants.resetHistory = alone;
            // The DLL holds back its present of the rendered picture for up to half of the frame time it is told, and our
            // next Present waits for that one: 20 ms with frames of 100 and 20 ms in turn. Showing pictures in time is not
            // its job here, so it gets 1 ms. Far less, or zero, and it goes by its own measurements again.
            constants.frameRenderTime = 1;
            if (!tag(number, XEFG_SWAPCHAIN_RES_DEPTH, source.depth) || !tag(number, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, source.motion) ||
                !FG_TRY(xefgSwapChainTagFrameConstants, context, number, &constants)) return false;

            current = uint32_t(std::ranges::find(buffers, std::pair{&e, picture}) - buffers.begin());
            const bool returned = show(number);
            current = ~0u;
            if (!returned || lost) return lost ? all.failed("D3D12 has lost the GPU") : false;
            queue->Signal(fence.get(), e.busyUntil[copy] = ++lastFence);

            xefg_swapchain_present_status_t status{};
            if (!FG_TRY(xefgSwapChainGetLastPresentStatus, context, &status)) return false;
            // With a single picture, the thread presented the rendered one itself.
            if (status.framesPresented > 1 && status.frameGenResult >= 0) e.results[picture] = {Result::Ready, lastFinished, nullptr};
            else e.results[picture] = {Result::None, 0, describe(status.frameGenResult)};
            return true;
        }
        void stop() {
            // Without an event these wait right here.
            if (fence && lastFence) fence->SetEventOnCompletion(lastFence, nullptr);
            swapchain.reset();
            if (context) FG_TRY(xefgSwapChainDestroy, context); // Also ends the thread that presents rendered pictures.
            if (presented && lastPresented) presented->SetEventOnCompletion(lastPresented, nullptr);
        }
#undef FG_TRY
    };

    D3d12* dx; // May be null, start() finds out.
    _xell_context_handle_t *latency, *second;
    std::string folder;
    VkExtent2D output, render;
    bool reversedDepth;
    uint32_t hertz;

    mutable std::mutex lock;
    std::condition_variable changed;
    struct Job {
        Entry* entry; // Null: just a number to present.
        uint32_t number;
    };
    std::deque<Job> queued;
    bool stopping = false, ended = false;
    std::atomic<State> state = State::Starting;
    std::string why;
    Entry entries[slotCount];
    uint64_t lastInput = 0;
    D3d12::Timeline input, finished, between; // The last one is for the second stage: the picture in the middle.

    // Only the thread below uses these.
    Stage stages[2]{{*this, 0}, {*this, 1}};
    std::thread::id own;
    bool enabled = false;
    std::atomic<bool> wanted = true;
    uint32_t lastPictures = 0; // The number of the last frame that had some.
    uint32_t secondNumber = 0;
    std::thread thread;

    Impl(D3d12* d3d, _xell_context_handle_t* xell, _xell_context_handle_t* another, const char* from, VkExtent2D out, VkExtent2D in, bool reversed, uint32_t rate)
        : dx(d3d), latency(xell), second(another), folder(from), output(out), render(in), reversedDepth(reversed), hertz(rate),
          // A lambda of this class would show in the names that the layer exports.
          thread(+[](void* self) { static_cast<Impl*>(self)->run(); }, static_cast<void*>(this)) {}
    ~Impl() {
        thread.join();
        if (!dx) return;
        for (auto& e : entries) {
            for (auto picture : {&e.colorPicture, &e.depthPicture, &e.motionPicture, &e.halfDepthPicture, &e.halfMotionPicture}) dx->destroy(*picture);
            for (auto& picture : e.generatedPicture) dx->destroy(picture);
        }
        for (auto timeline : {&input, &finished, &between}) dx->destroy(*timeline);
    }
    uint32_t pictures() const { return second ? 3 : 1; }

    // ---- The thread.
    bool failed(std::string reason) {
        std::lock_guard hold(lock);
        if (why.empty()) why = std::move(reason); // The first one counts, and callers may hold on to it.
        return false;
    }

    bool start() {
        if (!stages[0].load() || (second && !stages[1].load())) return false;
        if (!dx || !latency) return failed("There is no D3D12 or no XeLL to work with");
        const uint32_t middle = pictures() / 2;
        for (auto& e : entries) {
            if (!dx->share(e.colorPicture, VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, output, VK_IMAGE_USAGE_STORAGE_BIT) ||
                !dx->share(e.depthPicture, VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT, render) ||
                !dx->share(e.motionPicture, VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, render) ||
                (second && (!dx->share(e.halfDepthPicture, VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT, render, VK_IMAGE_USAGE_STORAGE_BIT) ||
                            !dx->share(e.halfMotionPicture, VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, render, VK_IMAGE_USAGE_STORAGE_BIT))))
                return failed("The two Vulkan devices cannot share pictures");
            e.color = e.colorPicture.image;
            e.depth = e.depthPicture.image;
            e.motion = e.motionPicture.image;
            e.halfDepth = e.halfDepthPicture.image;
            e.halfMotion = e.halfMotionPicture.image;
            for (uint32_t i = 0; i < pictures(); i++) {
                if (!dx->share(e.generatedPicture[i], VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, output, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
                    return failed("The two Vulkan devices cannot share pictures");
                e.generated[i] = e.generatedPicture[i].image;
                stages[i != middle].buffers.emplace_back(&e, i);
            }
        }
        if (!dx->share(input) || !dx->share(finished) || (second && !dx->share(between))) return failed("The two Vulkan devices cannot share semaphores");
        stages[0].finished = second ? &between : &finished;
        stages[1].finished = &finished;
        host::setWindow({output.width, output.height, hertz});
        return stages[0].start(latency) && (!second || stages[1].start(second));
    }
    bool generate(Entry& e) {
        const bool follows = !e.frame.cut && e.frame.number == lastPictures + 1;
        const Source rendered{e.colorPicture, e.depthPicture, e.motionPicture, 1};
        lastPictures = e.frame.number;
        if (!dx->wait(stages[0].queue.get(), input, e.value)) return failed("D3D12 has lost the GPU");
        const uint32_t middle = pictures() / 2;
        if (!stages[0].make(e, middle, e.frame.number, rendered, !follows)) return false;
        if (!second) return true;

        auto& later = stages[1];
        auto& half = e.results[middle];
        const bool made = half.state == Result::Ready;
        if (!dx->wait(later.queue.get(), input, e.value)) return failed("D3D12 has lost the GPU");
        if (made) {
            const Source generated{e.generatedPicture[middle], e.halfDepthPicture, e.halfMotionPicture, 0.5f};
            if (!dx->wait(later.queue.get(), between, half.value)) return failed("D3D12 has lost the GPU");
            if (!later.make(e, 0, ++secondNumber, generated, false)) return false;
            half.value = later.lastFinished; // On outputs(), and when D3D12 has read it.
        } else e.results[0] = half;
        return later.make(e, 2, ++secondNumber, {e.colorPicture, e.depthPicture, e.motionPicture, 0.5f}, !made);
    }
    void run() {
        host::enterThread();
        own = std::this_thread::get_id();
        bool working = start();
        state = working ? State::Ready : State::Failed;
        for (std::unique_lock hold(lock);;) {
            changed.wait(hold, [&] { return stopping || !queued.empty(); });
            if (stopping) break;
            const auto job = queued.front();
            queued.pop_front();
            const auto none = [&](const char* reason) { for (auto& result : job.entry->results) result = {Result::None, 0, reason}; };
            if (working) {
                hold.unlock();
                if (const bool on = wanted; on != enabled) {
                    working = stages[0].enable(on) && (!second || stages[1].enable(on));
                    enabled = on;
                    lastPictures = 0;
                }
                if (job.entry && !enabled) none("switched off");
                working = working && (job.entry && enabled ? generate(*job.entry) : stages[0].show(job.number));
                if (!working) state = State::Failed;
                hold.lock();
            }
            if (!job.entry) continue;
            if (!working) none(why.c_str());
            job.entry->use = job.entry->use == Entry::Abandoned ? Entry::Free : Entry::Done;
            changed.notify_all();
        }
        for (auto stage : {&stages[1], &stages[0]}) stage->stop();
        {
            std::lock_guard hold(lock);
            ended = true;
        }
        changed.notify_all();
    }
};

FrameGeneration::FrameGeneration(D3d12* dx, _xell_context_handle_t* latency, const char* folder, VkExtent2D output, VkExtent2D render, bool reversedDepth, uint32_t hertz, _xell_context_handle_t* second)
    : impl(std::make_unique<Impl>(dx, latency, second, folder, output, render, reversedDepth, hertz)) {}
FrameGeneration::~FrameGeneration() {
    if (!finish()) static_cast<void>(impl.release()); // The thread may still come back to it.
}
bool FrameGeneration::finish(uint64_t nanoseconds) {
    std::unique_lock hold(impl->lock);
    impl->stopping = true;
    impl->changed.notify_all();
    return impl->changed.wait_for(hold, std::chrono::nanoseconds(nanoseconds), [&] { return impl->ended; });
}
FrameGeneration::State FrameGeneration::state() const { return impl->state; }
const char* FrameGeneration::reason() const {
    std::lock_guard hold(impl->lock);
    return impl->why.c_str();
}
std::span<const char* const> FrameGeneration::deviceExtensions() {
    static const char* const names[]{VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    return names;
}
void FrameGeneration::enable(bool on) { impl->wanted = on; }
VkSemaphore FrameGeneration::inputs() const { return impl->input.game; }
VkSemaphore FrameGeneration::outputs() const { return impl->finished.game; }

FrameGeneration::Slot* FrameGeneration::acquire() {
    if (impl->state != State::Ready) return nullptr;
    std::lock_guard hold(impl->lock);
    for (auto& e : impl->entries)
        if (e.use == Impl::Entry::Free && std::ranges::all_of(impl->stages, [&](auto& s) { return !s.fence || s.fence->GetCompletedValue() >= e.busyUntil[s.copy]; })) {
            e.use = Impl::Entry::Filling;
            e.value = ++impl->lastInput;
            return &e;
        }
    return nullptr;
}
void FrameGeneration::submit(Slot* slot, const Frame& frame) {
    auto& e = static_cast<Impl::Entry&>(*slot);
    {
        std::lock_guard hold(impl->lock);
        e.frame = frame;
        std::ranges::fill(e.results, Result{});
        e.use = Impl::Entry::Queued;
        impl->queued.push_back({&e, frame.number});
    }
    impl->changed.notify_all();
}
void FrameGeneration::skip(uint32_t number) {
    {
        std::lock_guard hold(impl->lock);
        impl->queued.push_back({nullptr, number});
    }
    impl->changed.notify_all();
}
std::span<const float> FrameGeneration::times() const {
    static constexpr float one[]{0.5f}, three[]{0.25f, 0.5f, 0.75f};
    return impl->second ? std::span<const float>(three) : one;
}
FrameGeneration::Result FrameGeneration::result(Slot* slot, uint64_t nanoseconds, uint32_t picture) {
    auto& e = static_cast<Impl::Entry&>(*slot);
    std::unique_lock hold(impl->lock);
    impl->changed.wait_for(hold, std::chrono::nanoseconds(nanoseconds), [&] { return e.use == Impl::Entry::Done; });
    return e.use == Impl::Entry::Done ? e.results[picture] : Result{};
}
void FrameGeneration::release(Slot* slot) {
    std::lock_guard hold(impl->lock);
    auto& use = static_cast<Impl::Entry*>(slot)->use;
    use = use == Impl::Entry::Queued ? Impl::Entry::Abandoned : Impl::Entry::Free;
}
} // namespace sotr
