# How the game's renderer works

Notes on the native Linux build of Shadow of the Tomb Raider, for work on SOTR Native.
Behaviour is described in our own words. Addresses are virtual addresses of `ShadowOfTheTombRaider`, build id `5559bd11cfb1cae534d961a060a60440fbe03328`, which always loads at the same address. **Check the build id before you use any of them.**

**Marks**
- **[O] observed**: seen in the running game (call counts, memory, timing) or in the shaders and commands it gives Vulkan.
- **[I] inferred**: read from the executable's code or concluded from it, not seen running. A reading of code can be wrong.

A mark at the start of a section or table covers everything in it that has no mark of its own.

**Test place** for all numbers: save 202, standing in the village, 3840x2160 output, 2575x1448 internal, RX 7900 XTX. "Stock" means without SOTR Native.

## Short answers

| Question | Answer | |
|---|---|---|
| Does occlusion culling exist? | **Yes, on the CPU, with occluder shapes placed by the level designers.** Nothing uses the depth buffer to drop meshes. | [I], effect [O] |
| How good is it? | **Useful, not complete.** It removes 1381 of 5831 static meshes (24 %) and saves about 0.4 ms of a 5.6 ms stock frame. 31-83 % of the camera draws that remain are still hidden, depending on the scene, but they cost only 0.02-0.49 ms together. | [O] |
| Are shadow cascades cached? | No cascade is skipped or kept, except that the farthest one switches between two sizes, each redrawn every second frame. | [O] switch, [I] no cache |
| Are static and dynamic casters separated? | No. They are separate objects in the engine, but they share the same shadow lists. | [I] |
| How is a caster chosen for a cascade? | Its box is tested against every cascade. It is drawn in all cascades it touches. | [I] |
| Is there a "static" flag in the draw constants? | No. Compare the current and previous World matrix instead. | [O] |
| Where is LOD chosen? | Once per object and frame, from the main camera. All cascades use the same LOD. | [I] |

## Overview

- The engine is Crystal Dynamics' `cdc` engine. Its **D3D12** back end runs on Feral's D3D12-to-Vulkan code. The D3D11 code is in the file but gets no calls. [O]
- One main thread, one render thread, 16 workers. CPU use standing: 68 %, 53 %, 44 % each. 16 more threads use about 15 % each. The GPU is the limit. [O]
- The render thread works one frame behind the main thread. [O]
- One graphics queue, two submits per frame. No async compute. [O]

### One frame

| Step | Where | What happens | |
|---|---|---|---|
| 1 | workers | Transforms of moving objects are rebuilt, only where something changed | [I] |
| 2 | main | Walk through scene cells and portals (27 cells). Cut the view volume at portals and by occluders | [O] |
| 3 | workers | Test octrees and static meshes against the view (40 jobs) and the lights (12 jobs), and moving entities (66 jobs) | [O] |
| 4 | workers | Per object: cascade tests (5800), LOD (5900), new drawables (10500) into one list per pass | [O] |
| 5 | workers | Sort the lists, merge equal meshes into instanced draws (35 jobs) | [O] |
| 6 | render, workers | Cut long lists into pieces of 128 drawables and record each into its own command buffer (77 contexts) | [O] |
| 7 | render | Submit. The GPU order of passes is in `docs/passes.md` | [O] |

## Visibility

- **Scene layout.** Cells joined by portals; each cell has an octree of static meshes. The test place has 15538 static meshes from about 1000 models, in 51 cells with 312 occluders. [O]
- **Portals.** The view volume is clipped at each portal before the next cell is visited. Cells also have a distance limit. [I]
- **Occluders.** A cell can own convex occluder shapes. The enabled ones that matter are cut out of the view volume, and boxes are tested against what is left. The same is done for lights. [I]
- **Size and distance.** Every static mesh has minimum and maximum distances, with a separate maximum for shadows. [I]
- **Result.** Each static mesh gets a small record per frame: one bit "camera sees it" and one bit per light. A mesh that the camera cannot see can still cast a shadow. [O]
- **GPU occlusion queries** exist, but only gameplay code creates them. They do not control drawing. [I]
- **LOD.** One blend weight per LOD group. While a LOD changes, both levels are drawn with dithered opacity. [I]

Occluder test. The enable bits were switched in memory, three times each per session, and gave the same mesh counts every time [O]:

| Stock, standing | Occluders on | Occluders off |
|---|---|---|
| Frame time (two sessions) | 5.13-5.17 ms | 5.56-5.58 ms |
| Static meshes visible to the camera | 4450 | 5831 |
| Static meshes cast into sun shadows | 4371 | 4449 |
| ... of those, not visible to the camera | 1378 | 541 |

## Sun shadows

Seven 1024x1024 slices. Game units are about centimetres.

| Slice | Radius | Drawn | |
|---|---|---|---|
| 0 | 300 | every frame | [O] |
| 1 | 900 | every frame | [O] |
| 2 | 2700 | every frame | [O] |
| 3 | 8100 | every second frame | [O] |
| 5 | 62500 | the other frames | [O] |
| 4 | fitted around characters | every frame | [O] |

- Slice 0 is the nearest. Inside the engine the order is reversed: mask bit 8 is slice 0, bit 1 is slice 3 or 5. [I]
- Every captured frame has slice 3 or slice 5, never both. The older one stays valid with its own matrix (`SceneBuffer` rows 55-58). [O] frames, [I] matrix
- A caster is left out of a cascade when its box covers 100 texels² or less there. [I] rule, [O] value 100
- A mode that skips larger cascades for casters fully inside a smaller one exists but is off. Turning it on changed nothing measurable. [O]
- Lamps get tiles in a separate atlas (12288x8192). No reuse of older tiles was found. [O] atlas, [I] no reuse

## Per-draw constants

Feral's SPIR-V keeps D3D slot numbers in names: `cb_vsN` is slot `bN`. Vulkan bindings are packed, so binding and slot differ. Set 0 is the vertex stage, set 1 the pixel stage. [O]

| Slot | Content | |
|---|---|---|
| b0 rows 0-3, 4-7 | view-projection of this frame, of the last frame | [O] |
| b0 rows 8+8i to 11+8i | **World matrix of instance i**: `x*row8 + y*row9 + z*row10 + row11` | [O] |
| b0 rows 12+8i to 15+8i | World of the last frame, equal when the object did not move | [O] |
| b1 | bone matrices, world space already included. Skinned shaders never read World from b0 | [O] |
| b2 (`SceneBuffer`) | row 21 time, row 63 camera position, row 91 wind, row 93 flags and last cascade | [O] |
| b4, b6 | material values; 9 rows per instance. Wind shaders use both | [O] |
| b8 | place of extra per-instance vertex data | [I] |
| b12 | last frame's bone matrices | [O] |

The position multiplied by rows 0-3 is World position minus b2 row 63. A few shaders use b2 rows 4-7 instead. [O]

**What moves a vertex** (657 vertex shaders, sorted by what reaches `gl_Position`) [O]: 180 rigid, 102 wind, 310 skinned, 43 skinned with wind, 22 other. Terrain, trees and bushes appear to be ordinary static meshes [I]; the separate grass job ran 0 times [O].

**For a geometry cache**
- Rigid shader, same vertex range, index range, cull mode and World means the same world-space triangles. [I]
- Key by single instance. The engine regroups instances every frame, separately per pass and cascade. [O]
- Vertex and index buffers are made while a level part loads. None were created while standing. A range may be reused after a level part unloads. [O], reuse [I]

## Render lists

| Pass id | Use | Sort | |
|---|---|---|---|
| 11 | geometry pass 1: depth, normals, motion | material | [O] |
| 1 | geometry pass 2: materials and lighting | material, then near to far | [O] |
| 4 | all shadow maps | material | [O] |
| 6, 8, 2 | transparent, water, particles | far to near | [O] table, [I] use |
| 14 | user interface | none | [O] table, [I] use |

The table with all 31 passes is in the render device at +0x25270, 32 bytes each. Passes 1, 2, 4, 8, 10, 12, 13 and 14 merge equal meshes into instanced draws, at most 255 at once. [I]

A pipeline is looked up for every draw (9500 per frame). About 31000 Vulkan pipelines are created per session, 200-300 of them during a 10 s walk. [O]

## What the engine already does well

- Portals, octrees, distance limits and placed occluders before any draw. [I], occluder gain [O]
- Small casters are dropped per cascade. The two farthest shadow ranges share one slot per frame. [O]
- Pass 1 writes depth; pass 2 only shades visible pixels. [O]
- About a third of all draws are instanced. [O]
- Transforms are rebuilt only when they change. [I]
- Command recording uses all workers. On one thread the frame takes 11 ms longer. [O]

## Deficiencies, ranked by what they cost

| # | Problem | Evidence | Status |
|---|---|---|---|
| 1 | **The same casters are drawn again in every cascade and every frame.** | [O] About 2380 shadow draws and 3.4 M triangles per frame, 0.73 ms. With RT Ultra the same triangles are rebuilt into acceleration structures: 4.0 ms. World is the same in each cascade [I] | Geometry cache |
| 2 | **Command buffers are too small**: 128 draws each | [O] With 512: stock 5.15 to 4.85 ms, RT Ultra 16.22 to 15.98 ms, benchmark scenes 0.03-0.22 ms faster. 2048 is slower | One integer, see below |
| 3 | **1378 of 4371 static sun casters are hidden from the camera.** Some still throw visible shadows, so they cannot simply be dropped | [O] | Needs a test against visible surfaces |
| 4 | **Passes that SOTR Native replaces still run** | [O] Game TAA 0.12 ms, sun mask 0.45 ms. The mask is still the fallback where rays do not cover | TAA can be skipped |
| 5 | **Hidden camera draws**: 31-83 % of them | [O] At most 0.02-0.49 ms, the exactly removable part under 0.1 ms | Not worth it |
| 6 | **All triangles go through the vertex stage twice**, in pass 1 and pass 2 (4.2 M each) | [O] 0.67 ms and 1.24 ms for the whole passes; the vertex share was not measured | Open |
| 7 | **Pipelines are created during play** | [O] 200-300 in 10 s. A link to visible stutter is [I] | Open |
| 8 | **Drawables and sorting are rebuilt from nothing every frame** | [O] 10500 drawables, 9500 pipeline lookups. No frame time today, because the GPU is the limit | Matters only if the CPU becomes the limit |

GPU times in rows 1, 4 and 6 come from a session with SOTR Native, RT Ultra and FSR 4.

**Tried without gain** [O]
- Near-to-far order in geometry pass 1: 0.00 ms standing, -0.05 to +0.02 ms in the benchmark. For shadows too: 0.17 ms slower, because fewer meshes merge.
- Shadow texel limit 400 instead of 100: 0.02 ms, noise.

## Settings

Feral reads 48 hidden switches from the preference key `Setup`. Each is a global with a fixed address. [I]

| Switch | Address | Default | Changed at run time | |
|---|---|---|---|---|
| `DrawcallCountPerContext` | `0x4833dbc`, int | 0 = 128 | 512: faster, see above | [O] |
| `OnePassHistogram` | `0x4833dd7` | 0 | 1: 0.14 ms slower | [O] |
| `UseExistingRenderContext` | `0x4833df3` | 0 | 1: 1.3 ms slower | [O] |
| `DisableJobifiedDeferredContexts` | `0x4833df7` | 0 | 1: 11 ms slower | [O] |
| `MergePostProcessing`, `SkipHairDepthBufferCopy`, `SkipDecoupledParticleLightingAtlasClear` | `0x4833ddd`, `0x4833de1`, `0x4833e03` | 0 | 1: under 0.05 ms, noise | [O] |
| `SkipNxBackbufferCopy` | `0x457a98d` | 1 | **0 ended the session** | [O] |
| `LowestLODScale`, `LowestLODBias` | `0x457a95c`, `0x457a954`, float | 1.6, 800 | not tested, would change the picture | [O] values |

| Preference | Effect in this build | |
|---|---|---|
| `AsyncCompute` | None. The only check always returns "off" | [I]; one run without a difference [O] |
| `CheckerBoard` | None found. No code that reads it was found | [I]; two runs without a difference [O] |
| `HighPrecisionRT` | Scene colour as R11G11B10 float (1) or RGBA8 (0). Not faster when off | [I] format, [O] one run |

## Functions and offsets

"Calls" is per frame, standing. A number means the function was counted in the running game [O]. The described role is from reading the code [I] unless the call count, its arguments or a memory test confirm it.

| Address | Role | Calls |
|---|---|---|
| `0x1129980` | builds the list of passes | 1 |
| `0x7e04f0` | fills `SceneBuffer` | 3 |
| `0x166ff10` | starts the visibility jobs of one cell | 27 |
| `0x1671b50` | portal walk | 27 |
| `0x165bd60` | cuts occluders out of a cell's volume | 61 |
| `0x16d1170` / `0x16d1850` | static mesh tests: camera / lights | 40 / 12 |
| `0x16cf250` | moving entity tests | 66 |
| `0x1656740` / `0x16563c0` | cascade mask: static / moving | 5134 / 664 |
| `0x16d3080` | draws visible static meshes | 15 |
| `0x7875c0` | turns a model instance into drawables | 6500 |
| `0x7b5b60` | LOD weights | 5857 |
| `0x7d39d0` / `0x7d4af0` | add to camera lists / shadow lists | 8716 / not counted |
| `0x7d0490` | merges into instanced draws | not counted |
| `0x7cb090`, `0x7ccb80`, `0x7cce20`, `0x7ca190` | draw: pass 1, pass 2, shadow, instanced | 3357, 1888, 1739, 3212 |
| `0x79f910` / `0x7b6710` | cascade sizes / draws the slices | 8 / 1 |
| `0x7b35b0` / `0x7b3500` | cuts a list into pieces / gets a command context | 8 / 77 |
| `0x89d520` | pipeline lookup | 9522 |
| `0x1e9f7c0` | queue submit | 2 |

| Object | Offsets | |
|---|---|---|
| Render device, pointer at `0x5278f60` | +0x1fcb0 main frame number, +0x1fcb4 render frame number, +0x2b454 nested cascades, +0x2b464 texel limit | [O] |
| Scene, pointer at `0x6472400` | +0x138 / +0x140 cell groups, +0x510 view data; its first pointer is the visibility records (24 bytes each) | [O] |
| Cell | +0x78 octree, +0x158 occluders | [O] |
| Octree node, 0x1b0 bytes | +0x178 children, +0x188 / +0x190 meshes, +0x19c / +0x1a0 totals for camera / shadows | [O] |
| Occluder | +0x34 bit 0 enabled | [O] |
| Static mesh | +0x5c light mask, +0x70 model instance, +0x90 flags | [O] instance, [I] rest |
| Drawable | +0x20 mesh part, +0x38 model instance, +0x50 matrices, +0x68 buffers | [I] |
| Sun light map | +0x608 + 0x28*n caster list of cascade n, +0x88c cascade count | [O] |
| Shadow settings of the sun | +0x684 count, +0x688 base radius, +0x68c ratio, +0x690 far radius | [O] |

## What could be hooked safely

Rules for all of them: compare the build id **and** the bytes or slot below first, and do nothing if one differs. Change code only before the game starts its threads. Restore values on unload.

| What | Check first | Thread | Risk |
|---|---|---|---|
| **Write `0x4833dbc`** (draws per command buffer) | value is 0; getter `0x5dd6f0` is `8b 05 c6 66 25 04 c3` | read on the render thread, any thread may write the aligned int | **Low.** Changed hundreds of times while playing |
| Read frame numbers, cascade settings, visibility records | device pointer not 0 and its first word is `0x3931e48` | any; the data changes during the frame | Low for numbers. Records are freed memory after the frame, so check them |
| Sun slices, `0x7b6710` | `41 57 be 01 00 00 00` | render | Medium. Counting worked; skipping work here was not tried |
| Sun mask, slot at `0x3921a38` | holds `0x7fbc20` | render [I] | Medium. Slot not tried |
| Draw static meshes, slot at `0x3a57498` | holds `0x16d3080` | 16 workers at once | Medium. Your code must be thread-safe |
| Cascade mask, `0x1656740` | `31 c0 48 83 7e 30 00` | 16 workers | High. Clearing a bit removes a shadow and also changes the original shadow maps |
| Occluder cut, `0x165bd60` | `41 57 41 56 41 55` | main | High. A wrong volume removes visible objects |
| Pipeline lookup, `0x89d520` | `41 57 41 56 49 89 d6` | render and workers | High. 9500 calls per frame, so every added step costs |

Entry hooks that only count calls were tested on all functions in this table that are listed by code address, except the getter. They ran a full session without a crash or a measurable change in frame time. [O]

Do not write `0x457a98d` while the game runs: the session ended when it was tried. [O]

## Not known

- How much of the vertex work in pass 2 is avoidable.
- How cloth vertices reach the shader.
- Whether the sun mask reads slices 3 and 5 in the same frame.
- Whether a lamp's shadow tile is ever kept for a second frame.
- Everything here comes from one build. Most counts come from one place in the game.
