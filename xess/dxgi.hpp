#pragma once
#include "d3d12.hpp"

namespace sotr {
// DXGI as far as XeSS uses it. There is no window and no display: whoever presents hands a picture to a Screen.
class Screen {
public:
    // The buffer that the calling thread's next picture belongs in, and its number.
    virtual uint32_t target() = 0;
    virtual ID3D12Resource* buffer(uint32_t) = 0;
    // The queue has got all commands that fill target(). The rest is what the caller asked of the display.
    virtual void present(ID3D12CommandQueue*, UINT interval, UINT flags) = 0;
protected:
    ~Screen() = default;
};

void describeAdapter(const DXGI_ADAPTER_DESC&); // The only one there is.
// Its swap chains draw to the Screen, which has to outlive them.
Com<IDXGIFactory4> makeFactory(Screen* = nullptr);
MSABI HRESULT CreateDXGIFactory1(const IID&, void** factory);
} // namespace sotr
