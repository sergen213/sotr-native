// D3D12 and the game's Vulkan device hand each other a picture. Skipped without a GPU or without vkd3d-proton.
#include "../d3d12.hpp"
#include "../tools/headless.hpp"
#include "../../sync.hpp"

#include <unistd.h>
#undef NDEBUG
#include <cassert>

using namespace sotr;
#define DX(call) do { if (HRESULT r_ = call; FAILED(r_)) { std::printf("%d: %s = %08x\n", __LINE__, #call, unsigned(r_)); return 1; } } while (0)

int main(int argc, char** argv) {
    Headless game;
    if (argc < 2 || access(argv[1], R_OK) || !game.create()) return 77;
    std::string why;
    auto dx = D3d12::create(game.gpu, argv[1], why, false); // This one clears a render target.
    if (!dx) return std::printf("skipped: %s\n", why.c_str()), 77;
    auto device = dx->device();

    D3D12_COMMAND_QUEUE_DESC direct{};
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> allocator;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12DescriptorHeap> heap;
    DX(device->CreateCommandQueue(&direct, IID_OUT(queue)));
    DX(device->CreateCommandAllocator(direct.Type, IID_OUT(allocator)));
    DX(device->CreateCommandList(0, direct.Type, allocator.get(), nullptr, IID_OUT(list)));
    D3D12_DESCRIPTOR_HEAP_DESC one{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    DX(device->CreateDescriptorHeap(&one, IID_OUT(heap)));

    constexpr VkExtent2D size{640, 360};
    D3d12::Picture there{}, back{};
    D3d12::Timeline asked{}, answered{};
    assert(dx->share(there, VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, size));
    assert(dx->share(back, VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, size, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
    assert(dx->share(asked) && dx->share(answered));

    const auto cb = game.commands();
    game.submit(cb, [&](VkCommandBuffer cb) {
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        auto b = imageBarrier(there.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, untouched, transferWrite);
        barrier(cb, {}, {&b, 1});
        const VkClearColorValue red{{1, 0, 0, 1}};
        vkCmdClearColorImage(cb, there.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &all);
        b = imageBarrier(there.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, there.image.layout, transferWrite, untouched);
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        b.srcQueueFamilyIndex = game.family;
        barrier(cb, {}, {&b, 1});
    }, asked.game, 1);

    // The game fills `there`. D3D12 waits for that on the GPU, copies it to `back` and clears a corner.
    assert(dx->wait(queue.get(), asked, 1));
    const auto barrier12 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {r, 0, from, to};
        list->ResourceBarrier(1, &b);
    };
    list->CopyResource(back.resource.get(), there.resource.get());
    barrier12(back.resource.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE target;
    heap->GetCPUDescriptorHandleForHeapStart(&target);
    device->CreateRenderTargetView(back.resource.get(), nullptr, target);
    const float green[]{0, 1, 0, 1};
    const D3D12_RECT corner{0, 0, 16, 16};
    list->ClearRenderTargetView(target, green, 1, &corner);
    barrier12(back.resource.get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    DX(list->Close());
    ID3D12CommandList* lists[]{list.get()};
    queue->ExecuteCommandLists(1, lists);
    assert(dx->signal(queue.get(), answered, 1));

    assert(game.wait(answered.game, 1));

    auto read = game.buffer(size.width * size.height * 4);
    const auto cb2 = game.commands();
    game.submit(cb2, [&](VkCommandBuffer cb) {
        auto b = imageBarrier(back.image.image, back.image.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, untouched, transferRead);
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        b.dstQueueFamilyIndex = game.family;
        barrier(cb, {}, {&b, 1});
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {size.width, size.height, 1};
        vkCmdCopyImageToBuffer(cb, back.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.buffer, 1, &region);
    });
    VK_TRY(vkQueueWaitIdle(game.queue));
    const auto pixel = [&](uint32_t x, uint32_t y) { return reinterpret_cast<uint32_t*>(read.data)[y * size.width + x]; };
    std::printf("corner %08x, rest %08x, layouts %d %d\n", pixel(5, 5), pixel(600, 300), there.image.layout, back.image.layout);
    const bool good = pixel(0, 0) == 0xff00ff00 && pixel(15, 15) == 0xff00ff00 && pixel(16, 16) == 0xff0000ff && pixel(639, 359) == 0xff0000ff;

    list.reset(), allocator.reset(), heap.reset(), queue.reset();
    dx->destroy(there), dx->destroy(back), dx->destroy(asked), dx->destroy(answered);
    game.destroy(read);
    dx.reset();
    game.destroy();
    return good ? 0 : 1;
}
