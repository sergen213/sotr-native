#pragma once
#include "../render.hpp"
#include "host.hpp"

// vkd3d-proton's headers: Microsoft's types, methods with Microsoft's calling convention.
#define NOMINMAX
#include <vkd3d_windows.h>
#include <vkd3d_d3d12.h>
#include <vkd3d_dxgi1_5.h>

#include <memory>
#include <string>
#include <utility>

struct ID3D12DXVKInteropDevice;
struct ID3D12DeviceExt1;

namespace sotr {
// Owns one reference.
template <class T> class Com {
    T* pointer{};
public:
    Com() = default;
    explicit Com(T* owned) : pointer(owned) {}
    Com(Com&& other) noexcept : pointer(std::exchange(other.pointer, nullptr)) {}
    Com& operator=(Com&& other) noexcept { return std::swap(pointer, other.pointer), *this; }
    ~Com() { reset(); }
    void reset() {
        if (auto old = std::exchange(pointer, nullptr)) old->Release();
    }
    T* get() const { return pointer; }
    T* operator->() const { return pointer; }
    explicit operator bool() const { return pointer; }
    // For functions that return an object through the last two arguments.
    T** put() { return reset(), &pointer; }
    void** raw() { return reinterpret_cast<void**>(put()); }
};
#define IID_OUT(com) __uuidof(*(com).get()), (com).raw()

// D3D12 for Windows DLLs, on the GPU and driver that the game uses: vkd3d-proton as a native library, on a
// Vulkan device of its own that starts at the driver, below every layer and overlay. The DLLs' imports from
// d3d12.dll and dxgi.dll are provided with it. One at a time.
class D3d12 {
public:
    // `library` is the path of libvkd3d-proton-d3d12core.so. Null with the reason in `why`.
    // `aside`: also what D3D12 calls a direct queue runs on the GPU's compute queues, beside the game's graphics.
    // That is all XeSS needs, but nothing can draw or clear a render target then.
    static std::unique_ptr<D3d12> create(const Device& game, const char* library, std::string& why, bool aside = true);
    ~D3d12();
    D3d12(const D3d12&) = delete;
    D3d12& operator=(const D3d12&) = delete;
    ID3D12Device* device() const { return d3d.get(); }

    // One picture that both devices see. Between uses it is in `image.layout`, which is also D3D12's COMMON state.
    struct Picture {
        Image image; // The game's.
        Com<ID3D12Resource> resource;
        VkImage twin{};
        VkDeviceMemory memory{}, twinMemory{};
    };
    // Both can copy and sample it. `more` is what else it is used for on either side.
    bool share(Picture&, VkFormat, DXGI_FORMAT, VkExtent2D, VkImageUsageFlags more = 0);
    void destroy(Picture&); // The GPU has to be done with it on both sides.

    // A timeline semaphore that both devices see.
    struct Timeline {
        VkSemaphore game{}, twin{};
    };
    bool share(Timeline&);
    void destroy(Timeline&);
    // What the queue got so far comes before it, and what it gets later comes after it. Whatever signals the
    // value has to be submitted before wait(), or the driver may hold up the thread.
    bool wait(ID3D12CommandQueue*, const Timeline&, uint64_t value);
    bool signal(ID3D12CommandQueue*, const Timeline&, uint64_t value);

private:
    D3d12() = default;
    bool submit(ID3D12CommandQueue*, const VkSubmitInfo&);
    struct Calls;
    std::unique_ptr<Calls> ours, games;
    Com<ID3D12Device> d3d;
    Com<ID3D12DXVKInteropDevice> interop;
    Com<ID3D12DeviceExt1> extended;
    VkPhysicalDeviceMemoryProperties memoryTypes{};
};
} // namespace sotr
