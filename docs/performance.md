# Performance: what was slow, what changed, what it costs

## Results

**XeSS 2x pacing in 0.5.0.** In two 4K market runs per build with XeLL on, the 99th percentile of the interval between GPU completions fell from 13.74 to 11.19 ms compared with the previous test build. The longest interval fell from 37.55 to 15.76 ms. These are GPU measurements during camera movement and walking, not monitor scanout times. The test used XeSS upscaling at 2558x1439, Ultra ray tracing and a 160 Hz Wayland session with VSync off.

**Earlier 0.5.0 development benchmarks, before the final XeSS pacing changes.** Shown FPS with frame generation. Same hardware as below, Linux 7.4, Mesa 26.3.3, 3840x2160 output on a 160 Hz display, FSR 4.1.2 INT8 Balanced (2258x1270 inside), Ray-Traced Shadows and Global Illumination on Ultra, Reflections, Adaptive Ray Tracing, CORTAO, Low Latency on. One run each. At 160 Hz the companion stops at 156 FPS.

| Benchmark scene | 0.4.0, FSR 2x | FSR 2x | FSR 3x | XeSS 2x | XeSS 4x |
|---|---|---|---|---|---|
| Cozumel | 118 | 118 | 149 | 107 | 153 |
| Jungle | 58 | **136** | 156 | 129 | 156 |
| Overlook | 84 | **156** | 156 | 156 | 156 |
| Village | 126 | **139** | 154 | 138 | 156 |
| Market | 121 | 124 | 154 | 122 | 155 |

With 2x half of these images are rendered, with 3x a third and with 4x a quarter.

What the upscalers cost, all at 2258x1270 inside, standing in the village without frame generation:

| Upscaler | GPU time | FPS |
|---|---|---|
| FSR 3.1.4 | 0.80 ms | 137 |
| FSR 4.1.2 Lite | 1.24 ms | 127 |
| XeSS | 1.50 ms | 124 |
| FSR 4.1.2 INT8 | 2.37 ms | 108 |

**Version 0.4.0.** Real rendered FPS, Ray-Traced Shadows on Ultra, same hardware and settings as below, but Linux 7.4 and Mesa 26.3.3. The first two columns are the mean of 2 runs each, in turns; the last one is a single run.

| Benchmark scene | 0.3.0 | 0.4.0 | 0.4.0 with Global Illumination and Reflections on High |
|---|---|---|---|
| Cozumel | 81.4 | 81.7 | 66.5 |
| Jungle | 106.6 | **118.5** | 81.9 |
| Overlook | 165.7 | 165.2 | 130.4 |
| Village | 103.3 | 103.4 | 80.5 |
| Market | 86.7 | 85.7 | 68.4 |

0.3.0 itself was 9 to 12% faster in the tables below, which come from Linux 7.3 and Mesa 26.3.2. On the newer system, some runs are 9% faster than others for the first 100 seconds, even with the same files, so one pair of runs proves nothing.

**Version 0.3.0.** Real rendered FPS, generated frames not counted. "Before" is version 0.2.2, "now" is 0.3.0. Radeon RX 7900 XTX, Ryzen 9 9950X3D, RADV Mesa 26.3.2, 3840x2160 output, FSR 4.1.2 INT8 Quality (2575x1448 inside), CORTAO, Anti-Lag 2, same saves and routes.

**Ray-Traced Shadows on Ultra** (benchmark: mean of 3 runs each, village: 2 runs each)

| Scene | Before | Now | Change | 1% low before | now | Slowest 1% of frames (P99) before | now |
|---|---|---|---|---|---|---|---|
| Village, walking | 72 | **107** | +49% | 41 | 80 | 22.8 ms | 11.9 ms |
| Village, standing | 62 | **93** | +51% | 56 | 84 | 17.8 ms | 11.7 ms |
| Village, moving camera | 67 | **98** | +46% | 51 | 74 | 18.5 ms | 12.7 ms |
| Benchmark: Cozumel at night | 71 | **89** | +25% | 44 | 50 | 22.0 ms | 16.2 ms |
| Benchmark: jungle | 94 | **118** | +26% | 72 | 88 | 13.4 ms | 11.2 ms |
| Benchmark: overlook | 167 | **181** | +8% | 147 | 154 | 6.7 ms | 6.4 ms |
| Benchmark: village | 93 | **116** | +24% | 62 | 83 | 16.0 ms | 11.8 ms |
| Benchmark: market | 63 | **95** | +50% | 53 | 76 | 18.6 ms | 12.9 ms |

**Other settings** (one run each)

| Benchmark scene | High before | High now | Off before | Off now | Feral renderer alone |
|---|---|---|---|---|---|
| Cozumel | 82 | 94 | 146 | 154 | 230 |
| Jungle | 121 | 132 | 160 | 167 | 270 |
| Overlook | 192 | 205 | 211 | 225 | 448 |
| Village | 129 | 143 | 154 | 168 | 257 |
| Market | 80 | 104 | 144 | 155 | 226 |

"Feral renderer alone" is the game without this layer: TAA and CAS at the same render size, no FSR 4, no ray tracing, no CORTAO. The difference to it is 2.0 to 2.3 ms per frame, and FSR 4 alone takes 2.3 ms.

| Village, Ultra, frame generation on | Real FPS before | now | Shown FPS now |
|---|---|---|---|
| Walking | 61 | 83 | 166 |
| Standing | 54 | 78 | 155 |

- **Places outside the benchmark** (single runs, before and now): Paititi crowd 49 and 67, Cozumel streets 64 to 70 and 79 to 89, tombs 94 to 123 and 106 to 136, ambush in the jungle 125 and 150, photographer mode 67 and 68.
- **120 real FPS at 4K** is reached at the overlook with Ultra, nearly in the jungle (118) and the benchmark village (116), and not in crowded places (89 to 107). With ray tracing off every scene is above 140.
- **Video memory:** 1.4 GB less in the market.
- **Standing in the village** stays at 92.3 FPS even when single passes get faster: frames near 10.83 ms lock onto a clock of the graphics card. This hides up to 3%.

The raw numbers are in [performance.json](performance.json).

## Global illumination and reflections

Both are off by default and then cost nothing: with and without this code, the benchmark runs at the same speed within 1%. This is what they add to a frame, on and off alternating in one session, FSR 4.1.2 INT8 Quality, Ray-Traced Shadows on Ultra, RADV Mesa 26.3.3:

| Global Illumination | Reflections | Cozumel | Jungle | Overlook | Village | Market |
|---|---|---|---|---|---|---|
| Medium | On | 2.6 ms | 3.3 ms | 1.6 ms | 2.5 ms | 2.7 ms |
| High | Off | 2.6 ms | 3.0 ms | 1.4 ms | 2.3 ms | 2.5 ms |
| High | On | 3.1 ms | 3.6 ms | 1.7 ms | 2.7 ms | 2.9 ms |
| Ultra | On | 3.5 ms | 5.7 ms | 1.9 ms | 3.2 ms | 3.7 ms |

Medium is the mean of 8 runs, the other rows are one run each: ±0.6 ms in Cozumel, ±0.3 ms or less elsewhere. A game that ran at 100 FPS runs at 77 if they add 3 ms. A third to two thirds of the time goes into rays, most of all between leaves. The rest is about the same at every level: smoothing 0.8 to 1.0 ms, placing several thousand objects in the level 0.2 to 0.5 ms.

## Input delay

From the moment the game reads the input until the rendered image goes to the display. Mouse and display come on top. Same settings as above with Global Illumination on Ultra and FSR 4.1.2 INT8 Balanced, standing still, one session per row, both columns in turns of 10 seconds.

**The display is the limit** (village, 160 Hz). With any frame generation the companion lets the game read its input later instead of letting finished frames wait in line. This does not depend on Low Latency, which was off here, except for FSR 3x with Anti-Lag 2:

| Frame generation | Before | Now | Shown FPS before | now |
|---|---|---|---|---|
| FSR 2x | 44.3 ms | **23.6 ms** | 156.1 | 156.1 |
| FSR 3x | 69.9 ms | **37.0 ms** | 156.1 | 156.1 |
| XeSS 2x | 50.8 ms | **31.2 ms** | 155.1 | 155.0 |
| XeSS 4x | 101.9 ms | **56.6 ms** | 156.1 | 156.1 |

The images stay evenly spaced: 95% come no more than 0.3 ms later than usual.

**The graphics card is the limit** (lagoon). Here Low Latency decides. A long gap is an image that comes more than 6 ms later than usual:

| Frame generation | Low Latency | Delay | Shown FPS | Long gaps per minute |
|---|---|---|---|---|
| XeSS 2x | Off | 52.2 ms | **129.7** | **12** |
| XeSS 2x | Intel XeLL | **45.7 ms** | 121.6 | 87 |
| XeSS 4x, 240 Hz | Off | 90.8 ms | **172.2** | **0** |
| XeSS 4x, 240 Hz | Intel XeLL | **74.2 ms** | 169.2 | 2 |

These XeLL measurements predate the final pacing changes. In the release, XeSS 2x spaces input samples using the measured time for a generated and a rendered image together, then lets XeLL make its adjustment.

**Without frame generation**, AMD Anti-Lag 2 off and on, 14 changes in two sessions, village: 36.2 to 15.7 ms from reading the input to the finished frame, at 108.9 and 109.3 FPS.

## Changes, one by one

Each number is the GPU time of a whole frame with the change on, compared with the same session with it off, unless noted. Ultra means Ray-Traced Shadows on Ultra at 4K output, FSR 4 INT8 Quality.

| Change | What was slow | What it does now | Effect | Picture |
|---|---|---|---|---|
| **Leave out shadow casters nothing can see** (`culling.cpp`, `caster_cull.comp`) | Every frame, acceleration structures were built for 2 to 2.5 million triangles around the camera, also behind it and under the ground | The depth buffer marks where visible surfaces lie as seen from the sun and from each lamp. Triangles that cannot shadow any of them are dropped before the build | standing village -3.4 ms, moving camera -3.4 ms, market -3.2 ms, walking -2.8 ms, benchmark village -1.3 ms, night market -1.1 ms, jungle and overlook 0 | 0 of 3,499 compared benchmark frames differ. About once per run the reserved space is too small, and the game's own shadow map fills in for one frame |
| **Ray lists** (`shadow_extra.comp`, `shadow_gather.comp`, `local_disk.comp`, `local_gather.comp`) | Only some pixels of a group need extra rays, and one slow ray held up its whole group | Extra, overlap and lamp rays are collected first and then traced side by side. Tiles where most pixels want rays skip the list, which matters at a full 4K render size | jungle -1.6 ms, night market -1.3 ms, standing village -0.9 ms | Bit-identical masks |
| **Adaptive ray tracing** (menu, off by default) | Extra rays also went to pixels whose neighbours already agreed | Extra rays only where light and shadow meet; fewer lamp rays where contacts are short; no shadow history | jungle another -0.7 ms, market -0.3 ms, village -0.1 ms | Error against 128 rays per pixel rises by up to 2.5% for the sun; a lamp in the jungle changes by about 1 in 255 |
| **Lamps skip characters and plants** (`moving_mask.comp`, 0.4.0) | Where the sun is not traced in the same step, lamp rays only have the camera's depth. It knows just the front of things, so hair and noses drew wrong shadows on faces, and plants took many rays | Whatever moves on its own keeps the game's own lamp shadows. One bit per pixel tells it apart | jungle -1.0 ms, 107 to 118 FPS; the other benchmark scenes the same within about 1% | No more hard shadows of hair and nose on faces; plants look the same |
| **Frame generation in a command buffer of its own** (`present.cpp`, `cadence.hpp`, 0.5.0) | The end of the scene, the upscaler and frame generation were one block, longer than the time between two flips. No flip can interrupt a block, so the graphics card waited for the display, its clock fell, and the frame rate stayed at half until the next menu | The next scene is cut in front of each flip by the measured GPU time of its command buffers | Benchmark jungle 58 to 136 shown FPS, overlook 84 to 156 | None |
| **Fewer descriptors for FSR** (`fsr3.patch`, 0.5.0) | The SDK reserved room for 512 descriptors of each kind in every set, and its passes use 12 at most | Room for 16 | 836 MB less video memory for FSR 3.1.4 with frame generation | None |
| **512 draws per command buffer** (`engine.cpp`) | The game cut each frame into about 80 command buffers, and the GPU restarted for each one | Feral's own hidden setting is raised from 128 to 512 | -0.33 ms Ultra, -0.30 ms in the stock renderer; when the CPU is the limit 168 to 176 FPS | Same draws |
| **No TAA under FSR** (`layer.cpp`) | The game's anti-aliasing ran although FSR replaces it | Skipped once an upscaled frame has reached the screen, runs again when FSR has no result | -0.16 ms | Nothing reads its result |
| **Shorter sun filter** (`sun_mask.cpp`) | The game filtered a second shadow cascade and then mixed it in with weight zero on 87 to 99% of the screen | The weight is tested first | -0.10 ms | Bit-identical in 689 compared frames |
| **Descriptor tracking without locks** (`tracking.hpp`) | 16 recording threads fought over the same locks at every pool reset | Records live as long as the pool, in a lock-free table | Layer CPU time 54 to 11 ms per frame over all threads; when the CPU is the limit 167 to 205 FPS | None |
| **Anti-Lag spike** (`latency.cpp`) | The simulation sometimes missed a 40 microsecond gap to read the mouse and waited a whole extra frame | The lock opens for 0.2 ms when the simulation is waiting. Gone since: Anti-Lag 2 now waits in the main loop and takes no lock there | Longest frame there 28 to 18 ms | None |
| **Shadow pipelines compile in the background** (`shadows.cpp`) | The first lamp of a new kind compiled shaders while the frame waited | A worker compiles every variant; the game's own shadows show until it is done | Removes a 50 ms frame | Native shadows for a moment after loading |
| **Shorter ray shaders** (`shadow_trace.comp`, `shadow_refine.comp`, `local_trace.comp`) | The first sun ray and the lamp rays needed so many registers that the GPU could run only 10 to 12 of 16 possible groups at once | Tracing and planning are separate passes; all ray shaders now run 16 groups | sun rays -15% (1.14 to 0.96 ms), lamps -0.03 ms | Bit-identical masks |
| **Shadow filter that measures its noise** (`shadow_filter.comp`) | The old filter always kept up to 82% of the last frame, so leaves and moving shadows trailed | Old shadows count only as far as noise explains the difference; narrow edges get a narrow blur | 0 | Error against 128 rays per pixel -32%, flicker -31%, shimmer on still shadows -49% on Ultra; High -4% on average |
| **FSR 4 border passes run beside the network** (`fsr4up.patch`) | Eleven small passes each waited for the big pass before them | They touch other memory, so they overlap at exactly 1080p, 4K and 8K | -0.06 ms | None |
| **Room for the companion on small cards** (`residency.cpp`) | The game fills the video memory up to its budget and cannot know what the companion needs next. On 6 GB, FSR and the shadow scene ended up in system memory for the whole session | The budget the game reads leaves that share out | Simulated 6 GB card: 9 to 111 FPS (1% low 7 to 82). 8 and 24 GB: no change | None; one longer frame (69 to 157 ms) at a scene change of the benchmark on 6 GB |
| **Shared memory for ray tracing** (`memory.cpp`, `scene.cpp`, `shadows.cpp`) | The shadow scene reserved 3.2 GB for the worst case: two capture areas, scratch memory and ray lists of their own | One capture area, one scratch area that the builds, the ray lists and the filter use one after another, and small per-frame areas the processor writes into. Blocks grow and shrink on a background thread | 24 GB card: 1.4 GB less video memory at 4K (process in the market: 9.2 to 7.9 GB), same FPS. 8 GB: about as much as before | None. In the most crowded scenes the nearest shadow layers still have a limit, as before; beyond it the game's own shadow map fills in |
| **No disk sleep during play** (`disk.cpp`, desktop cards only) | An SSD that falls into deep sleep needs 33 ms for the next read, and the game waits for some reads | One 4 KB read per second keeps it awake | 0 instead of 2 to 3 such waits per run | None |
| **One timeline semaphore** (`completion.cpp`) | Three separate fence rings and one or two empty submits per frame | One counter tells everybody which frame the GPU has finished | 0 FPS, fewer submits, simpler code | None |
| **Precise barriers** (`sync.hpp`) | Broad "wait for everything" barriers | Every companion barrier names what it waits for, through synchronization2 where available | 0: the driver already did the same | None |

## How to measure it yourself

1. Turn on **Graphics → Performance Diagnostics**, or start with `SOTR_PROFILE=1` (`2` also times barriers, `3` also counts vertices and pixels).
2. Play. Files named `profile-*.csv` (one line per frame) and `profile-*.jsonl` (one summary every two seconds) appear in `~/.local/state/sotr-native`.
3. Run `tools/profile.py FILE.jsonl --from 48 --to 65` for a table of GPU time per pass, or add `--compare OTHER.jsonl`.

Generated frames are always counted apart from rendered frames. While diagnostics are off, each hook costs one memory read.

`SOTR_AB=90` together with `SOTR_PROFILE=1` flips `abOff()` every 90 frames. Guard a new feature with it to compare both variants in one session, with the same camera, temperature and clock. `tools/profile.py FILE.jsonl --ab` prints the result.

## Built or measured, and left out

Everything here was tried on the same scenes. "At most" means a measured upper limit: even a perfect version could not save more.

**Shadows and ray tracing**

| Idea | Result |
|---|---|
| Keep the structures of static meshes on the GPU | Worked, but once unseen casters are left out it makes the market 0.38 ms slower and needs 523 MB |
| Move the structures of animated meshes instead of rebuilding them | Exact picture; -0.24 ms in the village, -0.15 ms in the market, nothing elsewhere; 275 MB and 640 lines |
| Simplified casters (LOD) | 0 to -0.03 ms, and 0.12 to 0.24% of the pixels change |
| One structure shared by all shadow cascades | Builds up to 0.27 ms faster, rays up to 2 ms slower |
| Structures built for fast rays | Builds 4 to 12 ms, rays 3.3 to 1.4 ms |
| Rays in groups of 64 | 4 to 15% slower than 32 |
| Fewer rays where the last frames agree, checkerboard rays, rotating rays | 0 to 0.45 ms, with 10 to 15% more error or flicker |
| Shadow history that follows moving objects | Shimmer on them 1.275 to 1.272: nothing gained |
| More rays for moving or newly visible surfaces | +0.01 ms, 0.7% less error |
| Fewer rays for surfaces that stand still | -0.025 ms, 6% more error |

**Global illumination and reflections**

| Idea | Result |
|---|---|
| Look for characters along each ray in the picture, because they are not in the traced level | +0.3 to 1.1 ms. They cover so little of the sky that one hardly sees it, and the game's ambient occlusion already darkens the ground below them |
| Rays in groups of 32 | 9% faster in the jungle, nothing elsewhere |
| Add the meshes that only the sun and lamps draw, into their shadow maps | Nothing changes in the close-ups that need it: nobody draws the room behind the camera there |
| Boost the guess for walls that were never on the screen as well | The light still changes about as much when the player first looks around, and sunny places get too bright |
| Trace reflections on water | Its shader already searches the picture and then uses a cube map. Rays would only add places that were never on the screen, and nothing knows their color |

**The game's own renderer**

| Idea | Result |
|---|---|
| Hide camera draws behind the depth buffer | At most 0.02 to 0.49 ms. The part that never hides a visible object: under 0.1 ms. The engine already culls with portals, an octree and occluders |
| Merge draws on the GPU | At most 0.15 ms per geometry pass, and it needs rewritten shaders |
| Variable rate shading | 2x2 forced on the whole main pass: 0.07 to 0.17 ms. A version that keeps the picture would save less |
| Skin characters once for both camera passes | At most 0.03 ms |
| FSR 4 on a second GPU queue | Hides 0.5 of its 2.4 ms, but needs a split frame and adds delay |
| Narrower barriers in the game's frame | At most 0.02 ms of 0.16 ms |
| Skip repeated state calls | +0.2% FPS (+-0.6) when the CPU is the limit |
| The 0.3 ms GPU gap between submits | Not ours: other programs' work runs there. Without them the gap is 0.013 ms |

**Frame generation**

Real and generated images already alternate evenly: with FSR 4, Ultra and a 160 Hz limit both gaps are 6.72 ms (median, 73.9 real and 147.7 shown FPS).

| Idea | Result |
|---|---|
| A worker sends every piece of the next scene | 77.6 and 76.9 to 77.9 and 77.0 real FPS: no gain |
| Show the real image as soon as it is ready | 93 to 101 real FPS with ray tracing off, but gaps of 5.3 and 4.6 ms instead of 5.4 and 5.4 |
| Cut the frame exactly around the ray tracing work | 71.1 and 70.4 to 70.3 and 69.6 real FPS |
| Write the generated image straight to the screen image | The copy costs only 0.05 ms |
| Hold the game back while the graphics card is the limit too, in place of Intel XeLL | XeSS 2x: 34 instead of 40 ms, but about 50 long gaps a minute in play, and once it got stuck at 43 instead of 62 real FPS |
| Leave out XeLL's wait for everybody | XeSS 2x in play: 19 and 30 instead of 45 and 77 long gaps a minute, but 6 to 14 ms more delay. That is what Low Latency Off does now |

**Memory**

| Idea | Result |
|---|---|
| Trace every caster of the crowded night market | 7% slower there, no visible difference in 4K crops |
| Ray lists for every lamp, so that lamps overlap | At most 0.15 ms, 114 MB per lamp |
| Share FSR 4's work memory too | 79 MB, but FSR would restart at every change |

**CPU**

| Idea | Result |
|---|---|
| Pin the game to the large-cache cores | 25% less CPU time, 0 to 1% more FPS |
| Put the game's upload memory into video memory | +0.6% FPS, costs 320 MB |
