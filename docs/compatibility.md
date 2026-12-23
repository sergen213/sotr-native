# What each feature needs, and what happens without it

Every feature is detected on its own when the game creates its Vulkan device. A missing requirement turns off that feature only. Nothing here ever stops the game from starting.

| Feature | Needs | Without it |
|---|---|---|
| FSR 3.1.4 | Vulkan 1.2, formatless storage images, 208 bytes of push constants | The game's own TAA and CAS |
| FSR 4.1.2 INT8 and Lite | Vulkan 1.3, FP16 and INT8 arithmetic, integer dot products, 32-wide compute subgroups, extended storage formats, linear compute derivatives, an even output size | FSR 3.1.4 |
| Frame generation | FSR, push descriptors, an 8-bit RGBA or BGRA swapchain that can be copied to, one spare swapchain image | Real frames only |
| AMD Anti-Lag 2 | `VK_AMD_anti_lag` and the known game build | Off |
| Ray-traced shadows | Ray queries, acceleration structures, buffer device addresses, transform feedback, push descriptors | The game's shadow maps |
| Fast geometry capture | Geometry shaders that may write to buffers | Transform feedback (slower on RDNA 3) |
| Foliage and other cutouts in ray-traced shadows | Non-uniform texture indexing, 9 push descriptors, 4 storage buffers per stage | Those casters stay in the game's shadow maps |
| Ray lists (denser ray dispatches) | 13 push descriptors, 7 storage buffers per stage, about 30 bytes of video memory per rendered pixel | Same picture, every ray is traced in place |
| CORTAO | Push descriptors, formatless storage images | The game's BTAO |
| New rows in the game's menus, 512 draws per command buffer | The known game build (checked by build ID) | Settings come from `sotr-native.conf`; the engine keeps its own value |
| Performance diagnostics | GPU timestamps on the graphics queue | A message in the log, nothing is written |

## Combinations

- Frame generation needs an upscaler. Turning the upscaler off turns frame generation off.
- Ray-traced shadows, CORTAO, Anti-Lag 2 and either upscaler can be combined freely.
- Adaptive ray tracing only has an effect while ray-traced shadows are on.
- While FSR runs, the game's TAA is skipped. The first frame without an upscaled image runs it again.
- Integrated GPUs get a smaller ray tracing scene. When it does not fit, the affected shadow cascade uses the game's shadow map.

## Tested hardware

All measurements and pictures in this repository come from a Radeon RX 7900 XTX with RADV (Mesa 26.3.2) on Linux 7.3. Other GPUs, drivers and the Steam Deck use the same capability checks, but were not measured for this version.
