# What each feature needs, and what happens without it

Every feature is detected on its own when the game creates its Vulkan device. A missing requirement turns off that feature only. Nothing here ever stops the game from starting.

| Feature | Needs | Without it |
|---|---|---|
| FSR 3.1.4 | Vulkan 1.2, formatless storage images, 208 bytes of push constants | The game's own TAA and CAS |
| FSR 4.1.2 INT8 and Lite | Vulkan 1.3, FP16 and INT8 arithmetic, integer dot products, 32-wide compute subgroups, extended storage formats, linear compute derivatives, an even output size | FSR 3.1.4 |
| XeSS | Everything FSR 3.1.4 needs, Vulkan 1.3, INT8 arithmetic, scalar block layout, `VK_EXT_mutable_descriptor_type`, Intel's `libxess.dll` in `bin/sotr-native/xess/` | FSR 3.1.4 |
| FSR frame generation, 2x and 3x | An upscaler, push descriptors, an 8-bit RGBA or BGRA swapchain that can be copied to, one spare swapchain image. With only one, 3x shows one generated image less | Real frames only |
| XeSS frame generation, 2x and 4x | Everything FSR frame generation needs, timeline semaphores, the known game build, Intel's `libxess_fg.dll` and `libxell.dll`, and Direct3D 12 from `libvkd3d-proton-d3d12core.so` next to them | FSR 2x |
| AMD Anti-Lag 2 | `VK_AMD_anti_lag` and the known game build | Off |
| Intel XeLL | Comes with XeSS frame generation | AMD Anti-Lag 2 |
| Ray-traced shadows | Ray queries, acceleration structures, buffer device addresses, transform feedback, push descriptors | The game's shadow maps |
| Ray-traced global illumination and reflections | Everything ray-traced shadows need, `VK_KHR_ray_tracing_position_fetch`, 26 push descriptors, 25 storage buffers per stage, the known game build | The game's light probes and screen space reflections |
| Fast geometry capture | Geometry shaders that may write to buffers | Transform feedback (slower on RDNA 3) |
| Foliage and other cutouts in ray-traced shadows | Non-uniform texture indexing, 9 push descriptors, 4 storage buffers per stage | Those casters stay in the game's shadow maps |
| Ray lists (denser ray dispatches) | 13 push descriptors, 8 storage buffers per stage, about 30 bytes of video memory per rendered pixel | Same picture, every ray is traced in place |
| CORTAO | Push descriptors, formatless storage images | The game's BTAO |
| One timeline semaphore for finished frames | Vulkan 1.2 timeline semaphores | Fences, one more submit per frame |
| Precise barriers | `VK_KHR_synchronization2` or Vulkan 1.3 | The older barrier call, same picture |
| Room for the companion on small cards | `VK_EXT_memory_budget`, a graphics card with its own memory | The game fills the memory as before |
| New rows in the game's menus, 512 draws per command buffer | The known game build (checked by build ID) | Settings come from `sotr-native.conf`; the engine keeps its own value |
| Performance diagnostics | GPU timestamps on the graphics queue | A message in the log, nothing is written |

## Combinations

- Frame generation needs an upscaler. Turning the upscaler off turns frame generation off.
- Every upscaler works with every frame generation: FSR 4.1.2 with XeSS 4x as well as XeSS with FSR 3x.
- Low Latency means Intel XeLL with XeSS frame generation, and Anti-Lag 2 with anything else. Intel requires XeLL, so it stays on when you choose Off, but then it never makes the game wait.
- With any frame generation, the companion holds the game back while the display cannot show more images, also with Low Latency off. That costs no images and nearly halves the delay.
- There is no XeSS 3x: on cards that are not Intel's, its library only makes the image in the middle. XeSS 4x uses it twice, once for the middle and once for the images on both sides of it.
- Ray-traced shadows, CORTAO, Anti-Lag 2 and every upscaler can be combined freely.
- Adaptive ray tracing only has an effect while ray-traced shadows are on.
- Global illumination and reflections work on their own, with or without each other and ray-traced shadows. Once on, they keep their video memory until the game closes: 570 MB for the level on a 24 GB card, 190 MB on one with 4 GB, and 49 bytes per rendered pixel.
- Leave global illumination and reflections off on an integrated GPU that shares 8 GB or less. The game has already filled that memory, and nothing can make room: Cozumel fell from 75 to 20 FPS in a simulation at 4K. A graphics card with 6 or 8 GB of its own is fine.
- While FSR runs, the game's TAA is skipped. The first frame without an upscaled image runs it again.
- Integrated GPUs get a smaller ray tracing scene. When it does not fit, the affected shadow cascade uses the game's shadow map.

## Tested hardware

All measurements and pictures come from a Radeon RX 7900 XTX with RADV (Mesa 26.3.2 and 26.3.3) on Linux 7.3 and 7.4. No other GPU, driver or Steam Deck was measured. That includes XeSS: nobody has tried it on an Intel or NVIDIA card yet.

Missing features were simulated on that card with a small Vulkan layer that hides them. The game started and the picture was correct in all 17 cases. Real FPS, standing in the village, Ultra, frame generation on where it was available:

| Hidden | What happens | FPS |
|---|---|---|
| Nothing | Everything on | 77 |
| Ray queries, or transform feedback | The game's own shadows | 89, 88 |
| Geometry shader buffer writes | Slower capture | 66 |
| Push descriptors | No ray tracing, no frame generation | 143 |
| FP16, INT8, or both | FSR 3.1.4 | 90 |
| Vulkan 1.3 | FSR 3.1.4 | 90 |
| Timeline semaphores | Fences | 78 |
| synchronization2 | Older barriers | 78 |
| Storage buffers above 128 MiB | Only the nearest shadows are ray traced | 85 |
| More than 12 or 8 push descriptors | Rays are traced in place | 76, 72 |
| Card with its own memory, 8 or 4 GB shared | Smaller ray tracing scene | 84, 55 |
| Anti-Lag | Off | 77 |

Global illumination and reflections were on Ultra in eleven such cases. They went away without position fetch, with fewer than 26 push descriptors or 25 storage buffers, and wherever ray-traced shadows went away. Everything else stayed on, and the picture was correct.

XeSS with XeSS 4x was selected in six more cases. Without INT8 arithmetic, scalar block layout or mutable descriptors, FSR 3.1.4 took over from XeSS, and XeSS 4x went on. Without timeline semaphores or memory that can be shared between Vulkan and Direct3D 12, FSR 2x took over from XeSS 4x, and XeSS went on. Without Intel's files FSR took over from both. The settings kept the player's choice.

The 6 and 8 GB cards in the measurements were simulated as well: the Linux kernel enforced the limit on the same card.

## Switches for troubleshooting

Put them in front of the launch option, for example `SOTR_SHADOW_CULL=0 ./bin/sotr-native/run %command%`.

| Switch | Effect |
|---|---|
| `SOTR_SHADOW_CULL=0` | Build every shadow caster, also those nothing can see. Slower |
| `SOTR_SHADOW_HOLD=0` | Do not reuse the farthest shadow cascade on frames where the game does not draw it |
| `SOTR_GI=0` | Do not offer global illumination and reflections, and leave the game's buffers as they were |
| `SOTR_XESS=0` | Do not load any of Intel's files, and do not offer XeSS |
| `SOTR_TIMELINE=0` | Fences instead of the timeline semaphore |
| `SOTR_SYNC2=0` | The older barrier call |
| `SOTR_DISK_AWAKE=0` | Let the SSD sleep while you play |
| `SOTR_PROFILE=1` to `3` | Diagnostics without the menu, see [performance.md](performance.md) |
