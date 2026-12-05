# Performance: method and frame breakdown

## How frames are measured

- **Device:** Anbernic RG CubeXX (Allwinner H700: 4x Cortex-A53, Mali-G31 with one shader core at 696 MHz, 1 GB RAM),
  Knulli.
- **Scene:** Sierra 117, the opening jungle, at a fixed spot reached by a scripted input file (the same view every
  run). Other places in the level are not covered yet.
- **Conditions:** as a game launcher runs a port: the firmware's frontend (EmulationStation) stopped, the CPU
  governor on performance, the GPU's lowest frequency pinned to its highest. All three are restored afterwards.
- **Numbers:** the game's own frame statistics every 10 frames (`HALO3_FRAME_STATS=10`): mean frame time, median, 99th
  percentile and the worst frame. Runs last 6-17 minutes, and the numbers come from the last windows, after shader
  compilation and the program cache have warmed up.
- **No profiler in timing runs.** The renderer's pass profiler (`HALO3_GLES_PROFILE`) calls glFinish at each pass
  boundary, so it serialises the CPU and the GPU. It is used only to split a frame, never for frame rates.

## Current settings (2026-12-05)

| Setting | Value | What it does |
| --- | --- | --- |
| `HALO3_RESOLUTION` | 480x270 | internal resolution, scaled to the screen |
| `HALO3_RENDER_TIER` | 4 | the game's 4-player split-screen detail row: decorators, LODs, decals, lights, shadows |
| `HALO3_DETAIL_SCALE` | 0.25 | the row's fade and LOD distances scaled down |
| `HALO3_DRAW_DISTANCE` | 1 | the original object and decorator distances |
| `HALO3_MOTION_BLUR` | 0 | no motion blur |
| `HALO3_PARTICLES` | 0 | no particle systems (their GPU update needs compute shaders the Mali compiler cannot build yet) |
| `HALO3_GLES_VERTEX_SPEC` | 1 | vertex shaders specialised per vertex layout |
| `HALO3_GLES_ZERO_RULE` | materials | IEEE multiplies in material shaders, the Xbox zero rule in post-processing |
| `HALO3_GLES_EXPERIMENT` | mediump | half-precision fragment shaders |
| `HALO3_READBACK_LAG` | 1 | the exposure readback uses the previous finished frame |

Result: **10.5 fps, 95 ms per frame, worst 98 ms.**

## Where a frame goes

With the pass profiler (each pass timed alone, 166 ms per frame at detail 0.5):

| Part | Share |
| --- | --- |
| Albedo pass (surface colours and normals) | 30% |
| Lighting pass | 46% |
| 18 resolve copies | 5% |
| Post-processing (bloom, tone mapping, exposure), the rest | ~19% |

By content (each set of shaders left out for 10 frames in turn, its saving):

| Content | Saving |
| --- | --- |
| Foliage (vertex shaders 798/796, about 200 draws) | ~24 ms (14%) |
| Terrain (1-3 draws covering most of the screen) | ~12 ms (7%) |
| The most common material shader (module 87) | ~13 ms (8%) |
| One common vertex shader (module 46) | ~13 ms (8%) |

## Other measurements

| Measurement | Frame time |
| --- | --- |
| Detail scale 0.5 (the 8.8 fps settings) | 114 ms |
| Detail scale 0.35 | 106 ms |
| Detail scale 0.25 | 95 ms |
| Draw distance 0.5, detail scale 0.5 | 111 ms |
| CPU only: every draw's pixels skipped (measured at the 5.8 fps stage) | ~66 ms on the render thread (15 fps) |

The CPU limit means the GPU and the CPU both have to roughly halve again for 30 fps.
