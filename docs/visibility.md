# Visibility: what can be left out

Measured on an RX 7900 XTX with RADV Mesa 26.3.2, 2575x1448 internal, 3840x2160 output.

## Decision

| Idea | Result | Status |
|---|---|---|
| Hide camera draws behind the depth buffer | at most 0.02-0.49 ms, the exact part under 0.1 ms | not built |
| Merge draws (multi-draw, instancing) | at most about 0.15 ms per geometry pass | not built |
| Leave out shadow casters no visible surface can see | 2.6 ms less GPU time standing in save 202, 2.8 ms in the market | built, `culling.cpp` |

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

| GPU ms, culling off and on in one session | Structures | Sun rays | Culling | Whole frame |
|---|---|---|---|---|
| Save 202, standing | 3.2 / 1.2 | 2.6 / 1.5 | 0.5 | 14.1 / 11.5 |
| Same, second run | 3.3 / 1.3 | 2.5 / 1.5 | 0.5 | 14.8 / 12.1 |
| Market | 5.7 / 1.9 | 1.5 / 1.2 | 0.8 | 15.3 / 12.4 |
| Village | 2.5 / 1.0 | 1.5 / 1.2 | 0.5 | 12.2 / 11.8 |
| Cozumel, jungle, overlook | no change: lamps, no sun rays, or too few casters | | | |

Rules that keep it exact:
- Anything uncertain stays, for example projections the test does not know.
- The build size must be known while recording. It is the largest survivor count of the last six frames plus 25% and
  16384 triangles. If a frame needs more, the GPU marks the cascade incomplete and the game's own shadow map fills in.
- With an active lamp, and for 30 frames after, everything is built. Lamp rays come from other directions.
- A cascade that will be held for the next frame is not culled.
- Captures below 400,000 triangles are not culled. The test would cost more than it saves.

`SOTR_SHADOW_CULL=0` turns it off.

## Probe

`SOTR_VISIBILITY=<folder>` records queries, timestamps, placements and depth for every draw. It slows the game and is
meant for measurements only.
