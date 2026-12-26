#pragma once
#include "host.hpp"

namespace sotr {
// The one function that XeSS wants from d3d12.dll even on Vulkan: D3D12CreateRootSignatureDeserializer.
// It learns the bindings of its passes from it. For host::provide().
std::span<const host::Export> rootSignatureExports();
} // namespace sotr
