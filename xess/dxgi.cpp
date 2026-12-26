#include "dxgi.hpp"
#include "internal.hpp"

#include <atomic>
#include <cstring>

// What vkd3d-proton's headers only name.
struct DXGI_RATIONAL { UINT Numerator, Denominator; };
struct DXGI_MODE_DESC {
    UINT Width, Height;
    DXGI_RATIONAL RefreshRate;
    DXGI_FORMAT Format;
    UINT ScanlineOrdering, Scaling;
};
struct DXGI_SWAP_CHAIN_DESC {
    DXGI_MODE_DESC BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    DXGI_USAGE BufferUsage;
    UINT BufferCount;
    HWND OutputWindow;
    BOOL Windowed;
    DXGI_SWAP_EFFECT SwapEffect;
    UINT Flags;
};
struct DXGI_OUTPUT_DESC {
    WCHAR DeviceName[32];
    RECT DesktopCoordinates;
    BOOL AttachedToDesktop;
    DXGI_MODE_ROTATION Rotation;
    void* Monitor;
};
struct DXGI_ADAPTER_DESC1 : DXGI_ADAPTER_DESC { UINT Flags; };
static_assert(sizeof(DXGI_SWAP_CHAIN_DESC) == 72 && sizeof(DXGI_ADAPTER_DESC1) == 312 && sizeof(DXGI_OUTPUT_DESC) == 96);

struct IDXGIAdapter1 : IDXGIAdapter {
    virtual HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1*) = 0;
};
struct IDXGIOutput : IDXGIObject {
    virtual HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT, UINT flags, UINT* count, DXGI_MODE_DESC*) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC*, DXGI_MODE_DESC*, IUnknown*) = 0;
    virtual HRESULT STDMETHODCALLTYPE WaitForVBlank() = 0;
    virtual HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown*, BOOL) = 0;
    virtual void STDMETHODCALLTYPE ReleaseOwnership() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetGammaControl(const void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGammaControl(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDisplaySurface(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) = 0;
};
struct IDXGISwapChain4 : IDXGISwapChain3 {
    virtual HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT size, void*) = 0;
};
__CRT_UUID_DECL(IDXGIAdapter1, 0x29038f61, 0x3839, 0x4626, 0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05)
__CRT_UUID_DECL(IDXGIOutput, 0xae02eedb, 0xc735, 0x4690, 0x8d, 0x52, 0x5a, 0x8d, 0xc2, 0x02, 0x13, 0xaa)
__CRT_UUID_DECL(IDXGISwapChain4, 0x3d585d5a, 0xbd4a, 0x489e, 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb)

namespace sotr {
namespace {
DXGI_ADAPTER_DESC1 theAdapter;

// Every method that XeSS does not call answers "not implemented".
#define NOT_HERE(method, ...) HRESULT STDMETHODCALLTYPE method(__VA_ARGS__) override { return E_NOTIMPL; }

// Reference counting, and QueryInterface for exactly the listed interfaces.
template <class Base, class... Known> class Object : public Base {
    std::atomic<ULONG> references = 1;
public:
    virtual ~Object() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID wanted, void** out) override {
        if (!out) return E_POINTER;
        const auto is = [&](const GUID& id) { return IsEqualGUID(wanted, id); };
        if (!(is(__uuidof(IUnknown)) || is(__uuidof(IDXGIObject)) || is(__uuidof(Base)) || (is(__uuidof(Known)) || ...))) return *out = nullptr, E_NOINTERFACE;
        AddRef();
        return *out = static_cast<Base*>(this), S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references;
        if (!left) delete this;
        return left;
    }
    NOT_HERE(SetPrivateData, REFGUID, UINT, const void*)
    NOT_HERE(GetPrivateDataInterface, REFGUID, const IUnknown*) // SetPrivateDataInterface, misnamed in vkd3d-proton.
    NOT_HERE(GetPrivateData, REFGUID, UINT*, void*)
    NOT_HERE(GetParent, REFIID, void**)
};

class Output final : public Object<IDXGIOutput> {
    DXGI_MODE_DESC mode;
public:
    explicit Output(const DXGI_SWAP_CHAIN_DESC1& size) : mode{size.Width, size.Height, {60, 1}, size.Format, 0, 0} {}
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC* out) override {
        *out = {{'\\', '\\', '.', '\\', 'D', 'I', 'S', 'P', 'L', 'A', 'Y', '1'}, {0, 0, LONG(mode.Width), LONG(mode.Height)}, TRUE,
                DXGI_MODE_ROTATION_IDENTITY, reinterpret_cast<void*>(1)};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT, UINT, UINT* count, DXGI_MODE_DESC* out) override {
        if (out && *count) *out = mode;
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE WaitForVBlank() override { return S_OK; }
    void STDMETHODCALLTYPE ReleaseOwnership() override {}
    NOT_HERE(FindClosestMatchingMode, const DXGI_MODE_DESC*, DXGI_MODE_DESC*, IUnknown*)
    NOT_HERE(TakeOwnership, IUnknown*, BOOL)
    NOT_HERE(GetGammaControlCapabilities, void*)
    NOT_HERE(SetGammaControl, const void*)
    NOT_HERE(GetGammaControl, void*)
    NOT_HERE(SetDisplaySurface, void*)
    NOT_HERE(GetDisplaySurfaceData, void*)
    NOT_HERE(GetFrameStatistics, DXGI_FRAME_STATISTICS*)
};

class Adapter final : public Object<IDXGIAdapter1, IDXGIAdapter> {
public:
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC* out) override { return *out = theAdapter, S_OK; }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1* out) override { return *out = theAdapter, S_OK; }
    HRESULT STDMETHODCALLTYPE EnumOutputs(UINT, IDXGIOutput** out) override { return *out = nullptr, DXGI_ERROR_NOT_FOUND; }
    NOT_HERE(CheckInterfaceSupport, REFGUID, void*)
};

class SwapChain final : public Object<IDXGISwapChain4, IDXGISwapChain3, IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain, IDXGIDeviceSubObject> {
    Screen& screen;
    ID3D12CommandQueue* queue;
    DXGI_SWAP_CHAIN_DESC1 desc;
    HWND window;
    std::atomic<UINT> presents = 0;
    UINT latency = 1;
    void* idle = nullptr; // An event that is always set: nobody has to wait for a display.
public:
    SwapChain(Screen& to, ID3D12CommandQueue* from, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& like) : screen(to), queue(from), desc(like), window(hwnd) {
        queue->AddRef();
        for (auto& entry : host::win32Exports())
            if (!std::strcmp(entry.name, "CreateEventA")) idle = reinterpret_cast<void*(MSABI*)(void*, BOOL, BOOL, const char*)>(entry.address)(nullptr, TRUE, TRUE, nullptr);
    }
    ~SwapChain() { queue->Release(); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID wanted, void** out) override { return queue->GetDevice(wanted, out); }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return screen.target(); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID wanted, void** out) override {
        auto buffer = screen.buffer(index);
        return buffer ? buffer->QueryInterface(wanted, out) : E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override {
        if (flags & 1) return S_OK; // DXGI_PRESENT_TEST
        presents++;
        return screen.present(queue, interval, flags), S_OK;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS*) override { return Present(interval, flags); }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* out) override { return *out = desc, S_OK; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* out) override {
        *out = {{desc.Width, desc.Height, {0, 1}, desc.Format, 0, 0}, desc.SampleDesc, desc.BufferUsage, desc.BufferCount, window, TRUE, desc.SwapEffect, desc.Flags};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* out) override { return *out = window, S_OK; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* full, IDXGIOutput** output) override {
        if (full) *full = FALSE;
        if (output) *output = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** out) override { return *out = new Output(desc), S_OK; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* out) override { return *out = presents, S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT frames) override { return latency = frames, S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* out) override { return *out = latency, S_OK; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return idle; } // The caller closes it.
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override { return *width = desc.Width, *height = desc.Height, S_OK; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT* support) override { return *support = 1, S_OK; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    NOT_HERE(SetFullscreenState, BOOL, IDXGIOutput*)
    NOT_HERE(ResizeBuffers, UINT, UINT, UINT, DXGI_FORMAT, UINT) // A new size gets a new generator.
    NOT_HERE(ResizeBuffers1, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*)
    NOT_HERE(ResizeTarget, const DXGI_MODE_DESC*)
    NOT_HERE(GetFrameStatistics, DXGI_FRAME_STATISTICS*)
    NOT_HERE(GetFullscreenDesc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*)
    NOT_HERE(GetCoreWindow, REFIID, void**)
    NOT_HERE(GetRestrictToOutput, IDXGIOutput**)
    NOT_HERE(SetBackgroundColor, const DXGI_RGBA*)
    NOT_HERE(GetBackgroundColor, DXGI_RGBA*)
    NOT_HERE(SetRotation, DXGI_MODE_ROTATION)
    NOT_HERE(GetRotation, DXGI_MODE_ROTATION*)
    NOT_HERE(SetSourceSize, UINT, UINT)
    NOT_HERE(SetMatrixTransform, const DXGI_MATRIX_3X2_F*)
    NOT_HERE(GetMatrixTransform, DXGI_MATRIX_3X2_F*)
    NOT_HERE(SetHDRMetaData, DXGI_HDR_METADATA_TYPE, UINT, void*)
};

class Factory final : public Object<IDXGIFactory4, IDXGIFactory3, IDXGIFactory2, IDXGIFactory1, IDXGIFactory> {
    Screen* screen;
public:
    explicit Factory(Screen* to) : screen(to) {}
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID, REFIID wanted, void** out) override { return Com(new Adapter)->QueryInterface(wanted, out); }
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT index, IDXGIAdapter1** out) override {
        return *out = index ? nullptr : new Adapter, index ? DXGI_ERROR_NOT_FOUND : S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT index, IDXGIAdapter** out) override { return EnumAdapters1(index, reinterpret_cast<IDXGIAdapter1**>(out)); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* from, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                                     IDXGIOutput*, IDXGISwapChain1** out) override {
        Com<ID3D12CommandQueue> queue;
        if (!screen || FAILED(from->QueryInterface(IID_OUT(queue)))) return E_INVALIDARG;
        return *out = new SwapChain(*screen, queue.get(), window, *desc), S_OK;
    }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return TRUE; }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return FALSE; }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND, UINT) override { return S_OK; }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD) override {}
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD) override {}
    NOT_HERE(EnumWarpAdapter, REFIID, void**)
    NOT_HERE(GetWindowAssociation, HWND*)
    NOT_HERE(CreateSwapChain, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**)
    NOT_HERE(CreateSoftwareAdapter, HMODULE, IDXGIAdapter**)
    NOT_HERE(CreateSwapChainForCoreWindow, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**)
    NOT_HERE(CreateSwapChainForComposition, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**)
    NOT_HERE(GetSharedResourceAdapterLuid, HANDLE, LUID*)
    NOT_HERE(RegisterStereoStatusWindow, HWND, UINT, DWORD*)
    NOT_HERE(RegisterStereoStatusEvent, HANDLE, DWORD*)
    NOT_HERE(RegisterOcclusionStatusWindow, HWND, UINT, DWORD*)
    NOT_HERE(RegisterOcclusionStatusEvent, HANDLE, DWORD*)
};
} // namespace

void describeAdapter(const DXGI_ADAPTER_DESC& desc) { static_cast<DXGI_ADAPTER_DESC&>(theAdapter) = desc; }
Com<IDXGIFactory4> makeFactory(Screen* screen) { return Com<IDXGIFactory4>(new Factory(screen)); }
MSABI HRESULT CreateDXGIFactory1(const IID& wanted, void** out) { return makeFactory()->QueryInterface(wanted, out); }
} // namespace sotr
