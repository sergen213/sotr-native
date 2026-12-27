# The game's Vulkan frame

What Feral's renderer submits, in GPU order, and what each part costs. Hashes are the 64-bit FNV hashes that `createShaderModule` in `layer.cpp` computes.

Costs come from one captured frame: standing in a village, 2575x1448 internal, 3840x2160 output, RX 7900 XTX, RADV Mesa 26.3.2, FSR 4.1.2 INT8, RT Ultra, before the two savings described below. The whole frame took 15.1 ms in passes and 0.2 ms between them. Names marked * are read from inputs and outputs, not from game symbols.

| Pass | Shader | Target | Draws, triangles | ms |
|---|---|---|---|---|
| Skinning and hair simulation* | c6734e6179517e7e, a9e2dc610353f7b6 | buffers | compute | 0.19 |
| Blur pyramid of last frame's colour* | 69690b8c5ac0ca9d | RG11B10F, half size | compute | 0.04 |
| Fog volume set-up, lights per 32x32 tile* | 2adc590f8e045b7b, b8c943bc32f6f7e1 | 160x90x64, buffer | compute | 0.10 |
| **Geometry pass 1**: depth, normals, motion | many | RGBA8, RGBA16UI, D32S8 | 3224, 4.5 M | 0.71 |
| Half and quarter depth, decals into stencil* | 28a63a0eae77b357 | D32S8 | 33 | 0.04 |
| Light probe volumes* | a47a24a92c2d2d7a | 41x23x64, three | 79 | 0.07 |
| Motion of pixels moved only by the camera (`depthPass`) | 85bf2f4f060340a4 | RGBA16UI | compute | 0.03 |
| Ambient occlusion (`btao` 3c67a6bb86b03a92, or CORTAO) | | R8, quarter size | compute | 0.08 |
| Local light shadow atlas, only with lamps | casters | D16 12288x8192 | 0 here, up to 874, 3.3 M | 0 |
| **Sun shadow slices** | casters | D16 1024x1024, 7 layers | 1676, 2.9 M | 0.57 |
| Small shadow copy for fog and particles* | de2cdee777969989 | R32UI 256x256, 4 layers | compute | 0.02 |
| **Sun shadow mask** (`sun`) | a70a04b00438d141 and 3 more | R8 | 4 | 0.40 |
| Companion: BLAS 3.89, sun rays 2.94, filter 0.31, rest 0.09 | | | | 7.23 |
| Particle lighting* | 5b3dc259dd35b235 | RG11B10F 1024x1024, 3 layers | compute | 0.06 |
| Fog volume lighting* | 04628499d3a33ca1 | 160x90x64 | compute | 0.07 |
| Water caustics* | e29da1530607cf79 | R8 512x512 | 1, 0.13 M | 0.03 |
| **Geometry pass 2**: materials and lighting | many | RG11B10F, RGBA8, RGB10A2 | 2951, 4.5 M | 1.49 |
| Reflections* | 6789c3dcd89152ef, 596edcdfb268cd5e, ff819522f2a201f0 | half size | 71 | 0.25 |
| Apply reflections, occlusion and fog (`viewPass`) | 5246472903b08b15, 742ff8bb186eb2c7 | RG11B10F | compute | 0.25 |
| Hair* | 645b9ef3cc0d7611, 2f13e0743845f457 | full and half size | 8 | 0.20 |
| Depth copies, half-size colour* | e8451152e36e6d4e | | 13 | 0.08 |
| Glass, water, particles* | many | RG11B10F | 145 | 0.10 |
| Colour mips, refraction* | 083c0efc2596b329 | RG11B10F | 76 | 0.08 |
| Exposure, lens flare, bloom* | 31f75a02f8d58d7e, 76fafdba3153d1af | half size and below | 19 | 0.11 |
| Depth of field* | 03f9ccf36cb5ff70 | half size | 5 | 0.08 |
| Colour grading* | b0297c77b06e5c88 | RG11B10F | compute | 0.03 |
| TAA (`taa`) | f6f3af0eff144315 | RG11B10F, R32UI | compute | 0.12 |
| Companion: FSR 4 | | RGBA8 3840x2160 | compute | 2.40 |
| TAA resolve (`resolve`), copy for later use | b698848aa5f62af5 | RG11B10F | 2 | 0.05 |
| Upscale (`scale`), replaced by a copy of the FSR image | 2b9901f511de669c | RGBA8 3840x2160 | copy | 0.08 |
| HUD composite, copy to the swapchain | fad4bd8cd61168d5 | RGBA8 3840x2160 | 1 | 0.09 |

Everything runs on one graphics queue: one submission of about 82 command buffers, 128 draws in each geometry buffer, then one for the last copy.

## Facts worth knowing

- Pass 1 tests `GREATER_OR_EQUAL` (reversed depth) and writes depth. Pass 2 tests `EQUAL`, writes no depth, discards nothing and does not blend. It shades each pixel once, and costs 0.45 ms with all its pixels cut away.
- 956 of 973 unique index ranges appear in both passes. About a third of the triangles in pass 1 use alpha test.
- Meshes pull their vertices from storage buffers, with offsets in push constants. The game issues no indirect draws.
- Sun slice 0 is the nearest. Slices 3 and 5 take turns, 4 holds characters. Some areas draw no sun slices at all.
- Two more local light masks exist besides `spot`: fe4f892440def9da (same bindings, softer edge) and 158009e00db42f4f (normals at binding 4, later bindings shifted by one).
- Pass 1 sets stencil bit 16 on what brings its own motion: skinned meshes, and rigid ones that can move. `depthPass` fills in the rest. Later passes keep the stencil writable, so `moving_mask.comp` copies the bit right behind `depthPass`.
- Lamp rays that only have the camera's depth to trace leave out receivers with that bit. The depth knows only the front of a face, and hair and nose would cast hard shadows on it.
- Every colour target of both geometry passes is compressed (DCC) and every depth target has HTILE. No layout transition in the frame decompresses them on RDNA 3. Storage usage does not disable DCC there, except on R32 formats.

## Traced light

With global illumination or reflections on, the companion runs a changed copy of `viewPass` instead of the original (`probe_light.cpp`). Everything the original reads is still bound, so the new passes in front of it use the game's depth, normals, materials, light probes and exposure directly.

1. **The level** (`world.cpp`). Geometry pass 1 draws everything the camera sees. Each rigid mesh gets one ray tracing structure, built once from the game's own vertex and index buffers. The GPU reads where its instances stand from the game's constants. Things that leave the picture stay in a table until they are far away, or the picture shows that they are gone. Ground that the game tessellates goes in as its flat triangles. The visible surface lies a little higher or lower, so rays that start below them pass.
2. **Rays** (`light_trace.comp`, `light_mirror.comp`). One ray per pixel at half size. Where it ends, it takes the light from the last picture, or from a table of small cubes that remembers what was seen before. If neither knows the place, a part of the probe light stays.
3. **Smoothing** (`light_history.comp`, `light_blur.comp`, `light_resolve.comp`). Average over up to 40 frames, blur along the surface, then bring it to full size.
4. **Light** (the changed `viewPass`). The probe light is multiplied by the share that is not blocked, and the bounced light is added, three times as strong as in nature and up to fourteen times in the dark, where the game's contrast would swallow it. A gain keeps a level from getting darker on average.
5. **Memory** (`light_store.comp`). What every surface sends out, for the rays of the next frame. This stays as strong as in nature. With the boost, strongly colored walls would light themselves more in every frame.

The rays know a room only as far as the camera has seen it. After a jump into a new place, half of them end behind the camera, and the light gets its full strength once the player has looked around. Close-ups in cutscenes change the least.

Characters are not in the traced level. They receive the light, but only the game's ambient occlusion darkens the ground below them. Water has its own shaders and keeps its reflections.

## What the companion leaves out

- **Second cascade in the sun filter.** The game filters the next cascade for nearly every pixel, then mixes it in with a weight that is zero on 87-99 % of the screen. `sun_mask.cpp` adds a test for that weight. The result is bit-identical.
- **TAA and its resolve while an upscaler runs.** Only the resolve reads the TAA result, and only the next upscale and a copy read the resolve. Both are skipped once an upscaled frame has reached the screen; a frame without one runs them again.

| GPU ms, on and off alternating in one session | off | on | change |
|---|---|---|---|
| RT Ultra, whole frame | 16.26 | 16.10 | -0.16 ± 0.11 |
| RT off, whole frame | 8.12 | 7.85 | -0.27 ± 0.02 |
| Sun mask | 0.46 | 0.36 | -0.10 |
| TAA and resolve | 0.16 | 0 | -0.16 |

## Where the companion waits

| Wait | When | Why it stays |
|---|---|---|
| `vkDeviceWaitIdle` in `resetTemporal` | Resize, change of upscaler, swapchain or device teardown | Frees images that the GPU may still use |
| Fence in `onTaa` | Third frame back | Descriptor sets are reused after three frames; normally signalled long before |
| `framePresented`, at most 100 ms | Three upscaled frames are recorded and none of them was presented yet | The upscalers keep descriptors for three frames; on timeout the frame uses the game's own TAA |
| Waits on `changed` and the copy fence in `present.cpp` | Frame generation only | Order of generated and real frames; without a pending pair they return at once |
| Top of the main loop, before the game reads its input (`latency.cpp`) | Frame generation or low latency on | The wait is the feature: `Hold` while the display is the limit, which happens with frame generation, otherwise Anti-Lag 2 or XeLL when the player chose them |
| Caster workers in `buildScene`, two times 6 ms and 0.35 ms | RT only | Shadow geometry is recorded on other threads; on timeout the frame uses the game's shadow maps. About 2.7 ms of CPU time in the village, hidden while the GPU is the limit |
| `idle` in `latency.cpp` | Low latency turned off, changed or removed | Lets a call into the driver or XeLL finish before its device goes away |
