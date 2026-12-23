# Visibility: what can be left out

Measured on an RX 7900 XTX with RADV Mesa 26.3.2, 2575x1448 internal, 3840x2160 output.

## Decision

| Idea | Result | Status |
|---|---|---|
| Hide camera draws behind the depth buffer | at most 0.02-0.49 ms, the exact part under 0.1 ms | not built |
| Merge draws (multi-draw, instancing) | at most about 0.15 ms per geometry pass | not built |
| Shade at a lower rate (VRS) | at most 0.07-0.17 ms with 2x2 on all of pass 2 | not built |
| Leave out shadow casters no visible surface can see | 3.4 ms less GPU time standing in save 202, 3.2 ms in the market | built, `culling.cpp` |

## Camera draws

The game draws its geometry twice: pass 1 writes depth, normals and motion, pass 2 shades with an `EQUAL` depth test.
"Hidden" means that a draw passes zero samples in pass 2.

| Scene | Hidden draws | Hidden triangles | Both passes | Ceiling |
|---|---|---|---|---|
| Save 202, walking | 83% | 69% | 1.24 ms | 0.40 ms |
| Save 202, standing | 55% | 34% | 2.16 ms | 0.34 ms |
| Cozumel | 53% | 32% | 1.09 ms | 0.13 ms |
| Jungle | 47% | 30% | 1.22 ms | 0.09 ms |
| Overlook | 31% | 24% | 0.38 ms | 0.02 ms |
| Village | 45% | 29% | 1.54 ms | 0.19 ms |
| Market | 77% | 49% | 1.67 ms | 0.49 ms |

- A test of each draw's box against a depth pyramid of the same frame had no false result in 176 frames. It finds only
  12-43% of the hidden triangles, because the engine puts several instances into one draw.
- The previous frame's depth or query results hide visible draws: errors of 1-11 pixels in five of seven scenes.
- "Zero samples in pass 1" does not prove zero samples in pass 2. Pass 1 discards transparent texels, pass 2 does not.
- A predicate on every pass 2 draw costs up to 0.03 ms, an occlusion query on every pass 1 draw up to 0.03 ms.
- Really skipping the draws that were hidden a moment before confirms the size of the ceiling. The experiment slows the
  game's recording threads, which inflates pass times where many draws are recorded.

The engine already culls on the CPU: cells and portals, an octree, distance ranges and convex occluders placed by hand
(`engine.md`). It does no depth-based culling, and its GPU occlusion queries serve gameplay only.

## Merging draws

| Pass 2, per frame | Draws | Runs with the same mesh and material | Runs with the same material |
|---|---|---|---|
| Save 202, standing | 3030 | 1210 | 897 |
| Market | 2215 | 1060 | 747 |
| Village | 2394 | 889 | 666 |
| Cozumel | 946 | 505 | 354 |
| Jungle | 634 | 318 | 218 |

In a separate benchmark, 2700 draws with three descriptor binds each cost 0.10-0.18 ms more GPU time than one indirect
call when a draw has 100-500 triangles, and nothing more at 1500 triangles. Recording them takes 0.14 ms of one thread
in the driver. The game's draws average about 1500 triangles. Every shader reads its constants from a uniform buffer
bound per draw, so merging would also need rewritten shaders.

## Variable rate shading

Upper bound: 2x2 shading forced on every pass 2 draw, without any test where it would be visible.

| Pass 2, GPU ms | Full rate | 2x2 | Saved |
|---|---|---|---|
| Cozumel | 0.663 | 0.496 | 0.167 |
| Market | | | 0.141 |
| Jungle | | | 0.133 |
| Save 202, standing | 1.268 | 1.144 | 0.124 |
| Village | | | 0.094 |
| Overlook | | | 0.074 |
| Save 202, walking | | | 0.067 |

A version that keeps the picture would save less, so it was not built.

## Shadow casters

A sun ray starts at a visible surface and stays inside the solar cone (half-angle 0.698 degrees). `caster_cull.comp`
runs after the capture and before the acceleration structure build:

1. Every depth pixel marks a 128x128 tile per cascade with its height along the light.
2. Six passes widen these marks by the cone. A tile then holds the lowest height at which a caster still matters.
3. Every captured triangle is tested against its tiles, with its edges and its height over each tile. Solid triangles
   that face away from the sun are dropped too, because the rays pass through their backs.
4. Survivors move to a dense copy, and the build reads that copy. Marking triangles inactive in place keeps half of
   the build cost.

Offline, on seven captured scenes and with a fixed number of rays per pixel, no pixel changes its visibility. The
distance to the blocker changes for 0.4-18% of the pixels, because a ray stops at the first blocker it finds. Any other
structure does the same.

| GPU ms, culling off / on in one session | Structures | Sun rays | Local light rays | Culling | Whole frame |
|---|---|---|---|---|---|
| Save 202, standing | 3.94 / 1.25 | 1.30 / 0.57 | | 0.69 | 14.23 / 10.86 |
| Save 202, walking | 3.73 / 0.95 | 0.62 / 0.48 | 0.33 / 0.17 | 0.59 | 12.63 / 9.86 |
| Save 202, moving camera | 3.87 / 1.15 | 1.34 / 0.68 | | 0.61 | 14.22 / 10.83 |
| Cozumel | 2.80 / 2.02 | 0.74 / 0.52 | 0.74 / 0.42 | 0.63 | 13.13 / 12.03 |
| Market | 5.45 / 1.90 | 0.64 / 0.53 | | 0.74 | 14.29 / 11.13 |
| Village | 2.51 / 1.07 | 0.73 / 0.59 | | 0.45 | 10.31 / 8.99 |
| Jungle, overlook | no change: no sun build, or too few casters | | | | |

In the game, a private build traced every frame twice, with the culled and with the whole set, and compared the results.

| Route | Sun frames | Different | Lamp frames | Different |
|---|---|---|---|---|
| Benchmark | 3,499 | 0 pixels | 896 | 0 pixels |
| Moving camera | 1,199 | 5,041 pixels, all in the one frame whose copy was too small | 520 | 8 pixels |

- Tracing the same scene twice already changes a few lamp pixels per run, so 8 pixels are noise.
- The comparison ignores leaves whose mask is unknown. Whether a ray meets such a leaf before its blocker depends on the
  build order, and then the pixel keeps the game's own shadow. With that rule active, up to 701 pixels per frame differ
  in 127 of 3,099 benchmark frames.

Rules that keep it exact:
- Anything uncertain stays, for example projections the test does not know.
- The build size must be known while recording. It is the largest survivor count of the last six frames plus a quarter,
  twice the change within these frames, and 1/12 of the capture (at least 32768 triangles). A cascade that is drawn
  every other frame gets 1/4 of the capture instead. If a frame needs more, the GPU marks the cascade incomplete and the
  game's own shadow map fills in for that frame. This happened 0-1 times per run.
- Up to four lamps of the last frame add their own test: a 64x64 octahedral map per lamp and cascade holds the farthest
  visible surface. A caster stays if the sun or any lamp needs it.
- A lamp that was not in that list, or moved more than 4 cm, makes the frame build everything before its rays. After two
  such frames within 60, culling pauses for 60 frames. More than four lamps turn it off.
- The far cascade is drawn every other frame in some places. In between, its old capture is culled again for the new
  view. Cozumel gains 0.5 ms from this.
- Captures below 200,000 triangles are not culled. The test would cost more than it saves.

`SOTR_SHADOW_CULL=0` turns it off.

## Probe

The code behind the camera draw numbers is not part of the layer. It is on branch `opt/visibility-probe`.
