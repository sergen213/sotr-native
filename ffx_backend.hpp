#pragma once
#include <FidelityFX/host/ffx_types.h>

// FSR 4 + FG unregisters up to three times per real frame (prepare, two images). The
// Vulkan backend retires the next view slot at unregister; three frames can be live.
#undef FFX_MAX_QUEUED_FRAMES
#define FFX_MAX_QUEUED_FRAMES (3 * 3 + 1)
