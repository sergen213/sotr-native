#include "frame_generation.hpp"
#include "dxgi.hpp"
#include "win32.hpp"

#include <xess_fg/xefg_swapchain_d3d12.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace sotr {
namespace {
// Intel's headers declare the functions for the compiler's own calling convention.
template <class> struct Microsofts;
template <class R, class... A> struct Microsofts<R(A...)> { using type = R(MSABI*)(A...); };

#define FG_CALLS(X) X(xefgSwapChainD3D12CreateContext) X(xefgSwapChainSetLoggingCallback) X(xefgSwapChainSetLatencyReduction) \
    X(xefgSwapChainD3D12InitFromSwapChainDesc) X(xefgSwapChainD3D12GetSwapChainPtr) X(xefgSwapChainSetEnabled) \
    X(xefgSwapChainD3D12TagFrameResource) X(xefgSwapChainTagFrameConstants) X(xefgSwapChainSetPresentId) \
    X(xefgSwapChainGetLastPresentStatus) X(xefgSwapChainGetProperties) X(xefgSwapChainDestroy)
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

struct FrameGeneration::Impl final : Screen {
    static constexpr uint32_t slotCount = 4;
    struct Entry : Slot {
        enum { Free, Filling, Queued, Abandoned, Done } use = Free; // Abandoned: queued, but nobody wants the result.
        D3d12::Picture colorPicture, depthPicture, motionPicture, generatedPicture;
        Com<ID3D12CommandAllocator> allocator;
        uint64_t busyUntil = 0; // On `fence`: D3D12 is done with all of it.
        Frame frame;
        Result result;
    };
    D3d12* dx; // May be null, start() finds out.
    _xell_context_handle_t* latency;
    std::string folder;
    VkExtent2D output, render;
    bool reversedDepth;
    uint32_t hertz, copy;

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
    D3d12::Timeline input, finished;

    // Only the thread below uses these. It is the one that calls Present, so what the DLL presents from it is the
    // generated picture. The rendered one follows from a thread of the DLL and goes to `discard`.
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
    Entry* current = nullptr;
    std::thread::id own;
    bool enabled = false, lost = false;
    std::atomic<bool> wanted = true;
    uint32_t supported = 0; // Written before Ready.
    uint32_t lastPictures = 0; // The number of the last frame that had some.
    uint64_t lastFence = 0, lastFinished = 0;
    std::thread thread;

    Impl(D3d12* d3d, _xell_context_handle_t* xell, const char* from, VkExtent2D out, VkExtent2D in, bool reversed, uint32_t rate, uint32_t which)
        : dx(d3d), latency(xell), folder(from), output(out), render(in), reversedDepth(reversed), hertz(rate), copy(which),
          // A lambda of this class would show in the names that the layer exports.
          thread(+[](void* self) { static_cast<Impl*>(self)->run(); }, static_cast<void*>(this)) {}
    ~Impl() {
        thread.join();
        if (!dx) return;
        for (auto& e : entries)
            for (auto picture : {&e.colorPicture, &e.depthPicture, &e.motionPicture, &e.generatedPicture}) dx->destroy(*picture);
        dx->destroy(input), dx->destroy(finished);
    }

    // ---- Screen: what the DLL takes for the display.
    uint32_t target() override { return std::this_thread::get_id() == own && current ? uint32_t(current - entries) : slotCount; }
    ID3D12Resource* buffer(uint32_t i) override { return i < slotCount ? entries[i].generatedPicture.resource.get() : i == slotCount ? discard.get() : nullptr; }
    void present(ID3D12CommandQueue* from, UINT, UINT) override {
        {
            std::lock_guard one(presenting);
            from->Signal(presented.get(), ++lastPresented);
        }
        if (target() == slotCount) return;
        if (dx->signal(from, finished, lastFinished + 1)) current->result.value = ++lastFinished;
        else lost = true;
    }

    // ---- The thread.
    template <class... A, class... B> xefg_swapchain_result_t call(xefg_swapchain_result_t(MSABI* function)(A...), B... args) {
        return host::call(escaped, function, args...);
    }
    bool failed(std::string reason) {
        std::lock_guard hold(lock);
        if (why.empty()) why = std::move(reason); // The first one counts, and callers may hold on to it.
        return false;
    }
    bool failed(const char* what, xefg_swapchain_result_t result) { return failed(std::string(what) + ": " + describe(result)); }
    bool fine(const char* what, xefg_swapchain_result_t result) { return result >= 0 || failed(what, result); } // Above zero: a warning.
#define FG_TRY(name, ...) fine(#name, call(fg.name, __VA_ARGS__))

    bool start() {
        auto module = host::load((folder + "/libxess_fg.dll").c_str(), copy);
        if (!module) return failed("libxess_fg.dll cannot be loaded from " + folder);
#define X(name) if (!(fg.name = reinterpret_cast<decltype(fg.name)>(host::symbol(module, #name)))) return failed("libxess_fg.dll has no " #name);
        FG_CALLS(X)
#undef X
        if (!dx || !latency) return failed("There is no D3D12 or no XeLL to work with");
        const auto device = dx->device();
        D3D12_COMMAND_QUEUE_DESC direct{};
        D3D12_HEAP_PROPERTIES local{};
        local.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = output.width;
        desc.Height = output.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(device->CreateCommandQueue(&direct, IID_OUT(queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(fence))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(presented))) ||
            FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_OUT(discard))))
            return failed("Out of GPU memory");
        for (auto& e : entries) {
            if (FAILED(device->CreateCommandAllocator(direct.Type, IID_OUT(e.allocator))) ||
                !dx->share(e.colorPicture, VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, output, VK_IMAGE_USAGE_STORAGE_BIT) ||
                !dx->share(e.depthPicture, VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT, render, VK_IMAGE_USAGE_STORAGE_BIT) ||
                !dx->share(e.motionPicture, VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, render, VK_IMAGE_USAGE_STORAGE_BIT) ||
                !dx->share(e.generatedPicture, VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, output, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
                return failed("The two Vulkan devices cannot share pictures");
            e.color = e.colorPicture.image;
            e.depth = e.depthPicture.image;
            e.motion = e.motionPicture.image;
            e.generated[0] = e.generatedPicture.image;
        }
        if (!dx->share(input) || !dx->share(finished)) return failed("The two Vulkan devices cannot share semaphores");
        if (FAILED(device->CreateCommandList(0, direct.Type, entries[0].allocator.get(), nullptr, IID_OUT(list))) || FAILED(list->Close()))
            return failed("D3D12 cannot record commands");

        if (!FG_TRY(xefgSwapChainD3D12CreateContext, device, &context)) return false;
        call(fg.xefgSwapChainSetLoggingCallback, context, host::tracing() ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR,
             reinterpret_cast<xefg_swapchain_app_log_callback_t>(logMessage), nullptr);
        if (!FG_TRY(xefgSwapChainSetLatencyReduction, context, latency)) return false;
        host::setWindow({output.width, output.height, hertz});
        DXGI_SWAP_CHAIN_DESC1 chain{};
        chain.Width = output.width;
        chain.Height = output.height;
        chain.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        chain.SampleDesc.Count = 1;
        chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        chain.BufferCount = slotCount + 1;
        chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        chain.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        const auto window = reinterpret_cast<HWND>(1);
        const auto factory = makeFactory(this);
        xefg_swapchain_d3d12_init_params_t options{};
        options.initFlags = reversedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
        options.maxInterpolatedFrames = 1;
        xefg_swapchain_properties_t properties{};
        if (!FG_TRY(xefgSwapChainD3D12InitFromSwapChainDesc, context, window, &chain, nullptr, queue.get(), factory.get(), &options) ||
            !FG_TRY(xefgSwapChainD3D12GetSwapChainPtr, context, __uuidof(IDXGISwapChain3), swapchain.raw()) ||
            !FG_TRY(xefgSwapChainGetProperties, context, &properties)) return false;
        supported = properties.maxSupportedInterpolations;
        return true;
    }

    void barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {resource, 0, from, to};
        list->ResourceBarrier(1, &b);
    }
    bool tag(uint32_t frame, xefg_swapchain_resource_type_t type, const D3d12::Picture& picture) {
        xefg_swapchain_d3d12_resource_data_t data{};
        data.type = type;
        data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        data.resourceSize = {picture.image.size.width, picture.image.size.height};
        data.pResource = picture.resource.get();
        data.incomingState = D3D12_RESOURCE_STATE_COMMON;
        return FG_TRY(xefgSwapChainD3D12TagFrameResource, context, nullptr, frame, &data);
    }
    bool show(uint32_t number) {
        if (!FG_TRY(xefgSwapChainSetPresentId, context, number)) return false;
        HRESULT result = E_FAIL;
        auto present = [&] { result = swapchain->Present(0, 0x200); }; // DXGI_PRESENT_ALLOW_TEARING
        const bool returned = host::guarded([](void* p) { (*static_cast<decltype(present)*>(p))(); }, &present);
        return (returned && SUCCEEDED(result)) || failed("XeSS-FG cannot present");
    }
    // The DLL gets the picture without the HUD as its back buffer, so nothing in it knows of a HUD.
    bool generate(Entry& e) {
        const auto& frame = e.frame;
        Com<ID3D12Resource> back;
        if (!dx->wait(queue.get(), input, e.value) || FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_OUT(back))) ||
            FAILED(e.allocator->Reset()) || FAILED(list->Reset(e.allocator.get(), nullptr))) return failed("D3D12 has lost the GPU");
        barrier(back.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(back.get(), e.colorPicture.resource.get());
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
        constants.motionVectorScaleX = frame.motionScaleX;
        constants.motionVectorScaleY = frame.motionScaleY;
        constants.resetHistory = frame.cut || frame.number != lastPictures + 1;
        // The DLL holds back its present of the rendered picture for up to half of the frame time it is told, and our
        // next Present waits for that one: 20 ms with frames of 100 and 20 ms in turn. Showing pictures in time is not
        // its job here, so it gets 1 ms. Far less, or zero, and it goes by its own measurements again.
        constants.frameRenderTime = 1;
        if (!tag(frame.number, XEFG_SWAPCHAIN_RES_DEPTH, e.depthPicture) || !tag(frame.number, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, e.motionPicture) ||
            !FG_TRY(xefgSwapChainTagFrameConstants, context, frame.number, &constants)) return false;
        lastPictures = frame.number;

        e.result = {};
        current = &e;
        const bool returned = show(frame.number);
        current = nullptr;
        if (!returned || lost) return lost ? failed("D3D12 has lost the GPU") : false;
        queue->Signal(fence.get(), e.busyUntil = ++lastFence);

        xefg_swapchain_present_status_t status{};
        if (!FG_TRY(xefgSwapChainGetLastPresentStatus, context, &status)) return false;
        // With a single picture, the thread presented the rendered one itself.
        if (status.framesPresented > 1 && status.frameGenResult >= 0) e.result.state = Result::Ready;
        else e.result = {Result::None, 0, describe(status.frameGenResult)};
        return true;
    }
    void stop() {
        // Without an event these wait right here.
        if (fence && lastFence) fence->SetEventOnCompletion(lastFence, nullptr);
        swapchain.reset();
        if (context) FG_TRY(xefgSwapChainDestroy, context); // Also ends the thread that presents rendered pictures.
        if (presented && lastPresented) presented->SetEventOnCompletion(lastPresented, nullptr);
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
            if (working) {
                hold.unlock();
                if (const bool on = wanted; on != enabled) {
                    working = FG_TRY(xefgSwapChainSetEnabled, context, on);
                    enabled = on;
                    lastPictures = 0;
                }
                if (job.entry && !enabled) job.entry->result = {Result::None, 0, "switched off"};
                working = working && (job.entry && enabled ? generate(*job.entry) : show(job.number));
                if (!working) state = State::Failed;
                hold.lock();
            }
            if (!job.entry) continue;
            if (!working) job.entry->result = {Result::None, 0, why.c_str()};
            job.entry->use = job.entry->use == Entry::Abandoned ? Entry::Free : Entry::Done;
            changed.notify_all();
        }
        stop();
        {
            std::lock_guard hold(lock);
            ended = true;
        }
        changed.notify_all();
    }
};

FrameGeneration::FrameGeneration(D3d12* dx, _xell_context_handle_t* latency, const char* folder, VkExtent2D output, VkExtent2D render, bool reversedDepth, uint32_t hertz, uint32_t copy)
    : impl(std::make_unique<Impl>(dx, latency, folder, output, render, reversedDepth, hertz, copy)) {}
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
uint32_t FrameGeneration::supported() const { return impl->state == State::Ready ? impl->supported : 0; }
void FrameGeneration::enable(bool on) { impl->wanted = on; }
VkSemaphore FrameGeneration::inputs() const { return impl->input.game; }
VkSemaphore FrameGeneration::outputs() const { return impl->finished.game; }

FrameGeneration::Slot* FrameGeneration::acquire() {
    if (impl->state != State::Ready) return nullptr;
    std::lock_guard hold(impl->lock);
    for (auto& e : impl->entries)
        if (e.use == Impl::Entry::Free && impl->fence->GetCompletedValue() >= e.busyUntil) {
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
        e.result = {};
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
    static constexpr float middle[]{0.5f};
    return middle;
}
FrameGeneration::Result FrameGeneration::result(Slot* slot, uint64_t nanoseconds, uint32_t) {
    auto& e = static_cast<Impl::Entry&>(*slot);
    std::unique_lock hold(impl->lock);
    impl->changed.wait_for(hold, std::chrono::nanoseconds(nanoseconds), [&] { return e.use == Impl::Entry::Done; });
    return e.use == Impl::Entry::Done ? e.result : Result{};
}
void FrameGeneration::release(Slot* slot) {
    std::lock_guard hold(impl->lock);
    auto& use = static_cast<Impl::Entry*>(slot)->use;
    use = use == Impl::Entry::Queued ? Impl::Entry::Abandoned : Impl::Entry::Free;
}
} // namespace sotr
