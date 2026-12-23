# Performance: what was slow, what changed, what it costs

RESULTS

## Changes, one by one

Each number is the GPU time of a whole frame with the change on, compared with the same session with it off, unless noted. Ultra means Ray-Traced Shadows on Ultra at 4K output, FSR 4 INT8 Quality.

| Change | What was slow | What it does now | Effect | Picture |
|---|---|---|---|---|
| **Leave out shadow casters nothing can see** (`culling.cpp`, `caster_cull.comp`) | Every frame, acceleration structures were built for 2 to 2.5 million triangles around the camera, also behind it and under the ground | The depth buffer marks where visible surfaces lie as seen from the sun and from each lamp. Triangles that cannot shadow any of them are dropped before the build | standing village -2.9 ms, moving camera -2.9 ms, market -3.5 ms, village -1.2 ms, night market -1.0 ms | Same visibility. A different structure can change which hit is found first, which moves soft shadow edges by a hair |
| **Ray lists** (`shadow_extra.comp`, `shadow_gather.comp`, `local_disk.comp`, `local_gather.comp`) | Only some pixels of a group need extra rays, and one slow ray held up its whole group | Extra, overlap and lamp rays are collected first and then traced side by side | jungle -1.6 ms, night market -1.3 ms, standing village -0.9 ms | Bit-identical masks |
| **Adaptive ray tracing** (menu, off by default) | Extra rays also went to pixels whose neighbours already agreed | Extra rays only where light and shadow meet; fewer lamp rays where contacts are short | jungle another -1.0 ms, market -0.3 ms | Error against 128 rays per pixel rises by up to 1.5% for the sun; a lamp in the jungle changes by about 1 in 255 |
| **512 draws per command buffer** (`engine.cpp`) | The game cut each frame into about 80 command buffers, and the GPU restarted for each one | Feral's own hidden setting is raised from 128 to 512 | -0.33 ms Ultra, -0.30 ms in the stock renderer; when the CPU is the limit 168 to 176 FPS | Same draws |
| **No TAA under FSR** (`layer.cpp`) | The game's anti-aliasing ran although FSR replaces it | Skipped once an upscaled frame has reached the screen, runs again when FSR has no result | -0.16 ms | Nothing reads its result |
| **Shorter sun filter** (`sun_mask.cpp`) | The game filtered a second shadow cascade and then mixed it in with weight zero on 87 to 99% of the screen | The weight is tested first | -0.10 ms | Bit-identical in 689 compared frames |
| **Descriptor tracking without locks** (`tracking.hpp`) | 16 recording threads fought over the same locks at every pool reset | Records live as long as the pool, in a lock-free table | Layer CPU time 54 to 11 ms per frame over all threads; when the CPU is the limit 167 to 205 FPS | None |
| **Anti-Lag spike** (`latency.cpp`) | The simulation sometimes missed a 40 microsecond gap to read the mouse and waited a whole extra frame | The lock opens for 0.2 ms when the simulation is waiting | Longest frame there 28 to 18 ms | None |
| **Shadow pipelines compile in the background** (`shadows.cpp`) | The first lamp of a new kind compiled shaders while the frame waited | A worker compiles every variant; the game's own shadows show until it is done | Removes a 50 ms frame | Native shadows for a moment after loading |

## How to measure it yourself

1. Turn on **Graphics → Performance Diagnostics**, or start with `SOTR_PROFILE=1` (`2` also times barriers, `3` also counts vertices and pixels).
2. Play. Files named `profile-*.csv` (one line per frame) and `profile-*.jsonl` (one summary every two seconds) appear in `~/.local/state/sotr-native`.
3. Run `tools/profile.py FILE.jsonl --from 48 --to 65` for a table of GPU time per pass, or add `--compare OTHER.jsonl`.

Generated frames are always counted apart from rendered frames. While diagnostics are off, each hook costs one memory read.

`SOTR_AB=90` together with `SOTR_PROFILE=1` flips `abOff()` every 90 frames. Guard a new feature with it to compare both variants in one session, with the same camera, temperature and clock. `tools/profile.py FILE.jsonl --ab` prints the result.

REJECTED
