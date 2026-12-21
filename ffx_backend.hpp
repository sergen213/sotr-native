#pragma once
#include <FidelityFX/host/ffx_types.h>

// FSR 4 + FG unregisters twice per real frame (prepare, interpolate). The
// Vulkan backend retires the next view slot at unregister; three frames can be live.
#undef FFX_MAX_QUEUED_FRAMES
#define FFX_MAX_QUEUED_FRAMES (2 * 3 + 1)
