// The game's Vulkan device fills pictures, D3D12 swaps their halves into the buffers of our swap chain, and the game
// reads the right pixels back. All of it on the GPU's time, for a thousand frames, and then once more from the start.
// Skipped without a GPU or without vkd3d-proton.
#include "../d3d12.hpp"
#include "../dxgi.hpp"
#include "../tools/headless.hpp"
#include "../../sync.hpp"

#include <algorithm>
#include <chrono>
#include <unistd.h>
#include <vector>
#undef NDEBUG
#include <cassert>

using namespace sotr;
#define DX(call) do { if (HRESULT r_ = call; FAILED(r_)) { std::printf("%d: %s = %08x\n", __LINE__, #call, unsigned(r_)); std::exit(1); } } while (0)

namespace {
constexpr VkExtent2D size{256, 144};
constexpr uint32_t frames = 1000, inFlight = 3, area = size.width * size.height;
constexpr uint32_t pattern(uint32_t i) { return i * 2654435761u | 0xff000000; }
// In frame `i` the game's picture is the pattern from its i-th entry on.
constexpr uint32_t expected(uint32_t i, uint32_t x, uint32_t y) { return pattern(i + y * size.width + (x + size.width / 2) % size.width); }

struct Display final : Screen {
    D3d12& dx;
    D3d12::Picture buffers[inFlight]{};
    D3d12::Timeline shown{};
    uint64_t count = 0;
    explicit Display(D3d12& d) : dx(d) {}
    uint32_t target() override { return uint32_t(count % inFlight); }
    ID3D12Resource* buffer(uint32_t i) override { return i < inFlight ? buffers[i].resource.get() : nullptr; }
    void present(ID3D12CommandQueue* queue, UINT interval, UINT flags) override {
        assert(interval == 1 && flags == 0x200);
        assert(dx.signal(queue, shown, ++count));
    }
};

bool run(const Headless& game, const char* library, bool aside) {
    std::string why;
    auto dx = D3d12::create(game.gpu, library, why, aside);
    if (!dx) return std::printf("skipped: %s\n", why.c_str()), std::exit(77), false;
    const auto device = dx->device();
    Display display(*dx);
    D3d12::Picture drawn[inFlight]{};
    D3d12::Timeline rendered{};
    if (!dx->share(rendered) || !dx->share(display.shown)) return std::printf("skipped: this driver cannot share semaphores\n"), std::exit(77), false;

    D3D12_COMMAND_QUEUE_DESC direct{};
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> allocators[inFlight];
    Com<ID3D12GraphicsCommandList> list;
    DX(device->CreateCommandQueue(&direct, IID_OUT(queue)));
    VkFence done[inFlight];
    VkCommandBuffer fill[inFlight], fetch[inFlight];
    Headless::Buffer read[inFlight], source = game.buffer((area + frames) * 4);
    for (uint32_t i = 0; i < area + frames; i++) reinterpret_cast<uint32_t*>(source.data)[i] = pattern(i);
    for (uint32_t k = 0; k < inFlight; k++) {
        DX(device->CreateCommandAllocator(direct.Type, IID_OUT(allocators[k])));
        assert(dx->share(drawn[k], VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, size));
        assert(dx->share(display.buffers[k], VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, size, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        VkFenceCreateInfo signalled{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        VK_TRY(vkCreateFence(game.gpu.device, &signalled, nullptr, &done[k]));
        fill[k] = game.commands(), fetch[k] = game.commands(), read[k] = game.buffer(area * 4);
    }
    DX(device->CreateCommandList(0, direct.Type, allocators[0].get(), nullptr, IID_OUT(list)));
    DX(list->Close());

    // The way the DLLs come to a swap chain.
    Com<IDXGIFactory4> factory;
    Com<IDXGIAdapter> adapter;
    Com<IDXGISwapChain1> first;
    Com<IDXGISwapChain3> chain;
    LUID luid;
    device->GetAdapterLuid(&luid);
    DX(sotr::CreateDXGIFactory1(IID_OUT(factory)));
    DX(factory->EnumAdapterByLuid(luid, IID_OUT(adapter)));
    DXGI_ADAPTER_DESC gpu;
    DX(adapter->GetDesc(&gpu));
    VkPhysicalDeviceProperties real;
    vkGetPhysicalDeviceProperties(game.gpu.physical, &real);
    assert(gpu.VendorId == real.vendorID && gpu.DeviceId == real.deviceID && !std::memcmp(&gpu.AdapterLuid, &luid, sizeof luid));
    DXGI_SWAP_CHAIN_DESC1 desc{}, got;
    desc.Width = size.width;
    desc.Height = size.height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferCount = inFlight;
    factory = makeFactory(&display);
    DX(factory->CreateSwapChainForHwnd(queue.get(), reinterpret_cast<HWND>(1), &desc, nullptr, nullptr, first.put()));
    DX(first->QueryInterface(IID_OUT(chain)));
    DX(chain->GetDesc1(&got));
    assert(!std::memcmp(&desc, &got, sizeof desc));
    first.reset();

    using Clock = std::chrono::steady_clock;
    const auto milliseconds = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const auto begin = Clock::now();
    double slowest = 0;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < frames + inFlight; i++) {
        const uint32_t k = i % inFlight;
        const auto start = Clock::now();
        // Everything of the frame that used these last is over with this one: filling, D3D12 and reading back.
        if (vkWaitForFences(game.gpu.device, 1, &done[k], VK_TRUE, 2'000'000'000)) return std::printf("frame %u stalls\n", i - inFlight), std::exit(1), false;
        if (i >= inFlight)
            for (uint32_t y = 0; y < size.height; y++)
                for (uint32_t x = 0; x < size.width; x++) wrong += reinterpret_cast<uint32_t*>(read[k].data)[y * size.width + x] != expected(i - inFlight, x, y);
        if (i >= frames) continue;
        VK_TRY(vkResetFences(game.gpu.device, 1, &done[k]));
        const auto& picture = drawn[k].image;
        game.submit(fill[k], [&](VkCommandBuffer cb) {
            auto b = imageBarrier(picture.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, untouched, transferWrite);
            barrier(cb, {}, {&b, 1});
            VkBufferImageCopy region{i * 4, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {size.width, size.height, 1}};
            vkCmdCopyBufferToImage(cb, source.buffer, picture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            b = imageBarrier(picture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, picture.layout, transferWrite, untouched);
            b.srcQueueFamilyIndex = game.family;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            barrier(cb, {}, {&b, 1});
        }, rendered.game, i + 1);

        assert(dx->wait(queue.get(), rendered, i + 1));
        const uint32_t index = chain->GetCurrentBackBufferIndex();
        assert(index == k);
        Com<ID3D12Resource> back;
        DX(chain->GetBuffer(index, IID_OUT(back)));
        DX(allocators[k]->Reset());
        DX(list->Reset(allocators[k].get(), nullptr));
        const auto change = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {back.get(), 0, from, to};
            list->ResourceBarrier(1, &b);
        };
        change(D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        for (uint32_t left : {0u, size.width / 2}) {
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = back.get();
            from.pResource = drawn[k].resource.get();
            to.Type = from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX half{left, 0, 0, left + size.width / 2, size.height, 1};
            list->CopyTextureRegion(&to, size.width / 2 - left, 0, 0, &from, &half);
        }
        change(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        DX(list->Close());
        ID3D12CommandList* lists[]{list.get()};
        queue->ExecuteCommandLists(1, lists);
        DX(chain->Present1(1, 0x200, nullptr));

        const auto& shown = display.buffers[index].image;
        game.submit(fetch[k], [&](VkCommandBuffer cb) {
            auto b = imageBarrier(shown.image, shown.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, untouched, transferRead);
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            b.dstQueueFamilyIndex = game.family;
            barrier(cb, {}, {&b, 1});
            VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {size.width, size.height, 1}};
            vkCmdCopyImageToBuffer(cb, shown.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read[k].buffer, 1, &region);
            // Back to where D3D12 expects it.
            b = imageBarrier(shown.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shown.layout, transferRead, untouched);
            b.srcQueueFamilyIndex = game.family;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            barrier(cb, {}, {&b, 1});
        }, {}, 0, display.shown.game, display.count, done[k]);
        slowest = std::max(slowest, milliseconds(Clock::now() - start));
    }
    std::printf("%s queue: %u frames in %.0f ms, slowest %.1f ms, %u wrong pixels\n", aside ? "compute" : "direct", frames, milliseconds(Clock::now() - begin), slowest, wrong);

    // The fences above cover all GPU work.
    chain.reset(), list.reset(), queue.reset();
    for (uint32_t k = 0; k < inFlight; k++) {
        allocators[k].reset();
        dx->destroy(drawn[k]), dx->destroy(display.buffers[k]);
        vkDestroyFence(game.gpu.device, done[k], nullptr);
        game.destroy(read[k]);
    }
    dx->destroy(rendered), dx->destroy(display.shown);
    game.destroy(source);
    return !wrong;
}
} // namespace

int main(int argc, char** argv) {
    Headless game;
    if (argc < 2 || access(argv[1], R_OK) || !game.create()) return 77;
    const bool good = run(game, argv[1], true) && run(game, argv[1], false);
    game.destroy();
    return good ? 0 : 1;
}
