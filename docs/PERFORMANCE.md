# Performance: method and frame breakdown

## December 21 rendering experiment

**Performance** kept a 320×320 HUD, 240×240 scene and up to 192 particles. Its two tests
averaged **30.73 rendered fps** across 9,720 frames in 316.27 seconds. Graphics swaps averaged
30.70 per second and the simulation averaged 29.94 ticks per second. The slowest 300 frames
averaged **25.25 fps**. Of 154 overlapping 300-frame groups, 107 reached 30 fps.
[Performance windows](../experiments/performance.csv) include both cx170 and cx175 plus a separate check of the menu fix.

The current patch fixes the animated menu background. On this build, **cx177** averaged
**30.15 fps** over 4,920 measured frames with the same Performance settings. Graphics swaps
averaged 30.12 per second and the simulation averaged 29.82 ticks per second. The slowest
300 frames averaged **20.73 fps**. Frame 388 took **994 ms**, including 643 ms of pipeline
setup and 113 ms for textures. This run is separate from the two-run averages.

**Balanced** retained a 360×360 HUD, a 67% scene scale and up to 208 particles.

Two matched tests with the [experimental renderer](../experiments/) averaged **29.95 rendered fps**
and **29.89 graphics swaps per second**. The simulation averaged **29.93 ticks per second**.
The 36 fps render cap lets a delayed frame catch up. The frame rate still varies significantly.

| Run | HUD | Scene | Particles | FPS | Mean window p99 | Longest frame | Slowest 300 frames |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| cx168 | 360 | 74% | 256 | 28.44 | 61.9 ms | 1,078 ms | 22.51 fps |
| cx169 | 360 | 67% | 208 | 30.22 | 58.8 ms | 1,298 ms | 22.61 fps |
| cx171 | 360 | 67% | 208 | 29.69 | 58.3 ms | 539 ms | 24.72 fps |
| cx170 | 320 | 75% | 192 | 30.56 | 58.4 ms | 669 ms | 25.43 fps |
| cx175 | 320 | 75% | 192 | 30.91 | 54.5 ms | 460 ms | 25.25 fps |

Each HUD is square. Scene scale is per axis. All five runs use the same ARM64 executable with audio,
the normal CPU and GPU clock limits, and automatic movement and fire on The Covenant. Each run lasts
200 seconds including loading. We omit the first 300 frames and count complete groups of 60 frames.
The p99 figure averages each group's 99th percentile. The 300-frame comparisons slide by 60 frames
within each run. We captured the display in separate tests.

The two Balanced runs, cx169 and cx171, used identical settings. Dividing 9,420 frames by 314.48 seconds gives
the combined average. **77 of 149** overlapping 300-frame stretches reached 30 fps. Counting instead
from the 60-frame group containing the first enemy sighting in each run through the end, including
respawns, gives 30.00 fps. The two tests logged 202 and 242 sighting messages. Several messages can
refer to the same enemy. [Download the individual windows](../experiments/windows.csv).

Frame 439 of cx169 took 1,298 ms. Setting up 100 pipelines took 697 ms and 78 texture requests
took 137 ms. In cx171, the corresponding pipeline work took 29 ms, yet frame 435 still took
539 ms. Reducing shader setup alone will leave a noticeable pause.

The 320 trials imposed a 128-texel texture limit. The routes produced 165 and 230 sighting messages.
The rate from the first sighting through the end averaged 30.87 fps. Different fights change the
workload, so the comparison cannot isolate the effect of any single setting.
An earlier 240×240 speed test averaged 30.35 fps across two runs but lost HUD clarity and terrain
shading. The regular 360×360 results below use different graphics settings.

## Combat benchmarks through December 21, 2026

**December 21 correction.** The earlier 22–26 fps result came from a build that left scenery out of
The Covenant. Six firefight runs with the scene intact averaged **48.5–56.1 ms per frame** (about **18–21 fps**).
The opening cinematic averaged **52.8–58.2 ms** (about **17–19 fps**). We still aim for 30 fps in combat.

The corrected build (`as49`) averaged **52.7 ms per frame, or 19.0 fps**, in a 200-second firefight on
The Covenant. The longest frame after startup took 1.71 seconds. The earlier comparison build (`as43`)
averaged 47.2 ms, or 21.2 fps. These are single runs with different enemy encounters. The difference
doesn't establish a speed gain or loss. Sustaining 30 fps would require finishing each frame in 33.3 ms.

### Firefights on The Covenant

The autopilot approaches enemies, strafes and fires. Each number below is a run average or a range across runs.
The route and the handheld's temperature vary, so these dates show progress across builds without isolating
the cost of any one change.

| Date | Build or change | Frame time | Approx. fps |
| --- | --- | ---: | ---: |
| Dec 9, evening | First combat autopilot | 60–67 ms | 15–17 |
| Dec 10 | Bloom on alternate frames | 48.5–50.2 ms | 20–21 |
| Dec 11 | Full lightmaps and character lighting | 58–64 ms | 16–17 |
| Dec 20–21 | Shader changes (`as38`) | 56.1, 51.2, 48.5 ms | 18–21 |
| Dec 20–21 | Sound and CPU changes with ThinLTO and profile-guided optimisation (`as40pgo`) | 51.2, 50.2, 52.1 ms | 19–20 |
| Dec 21 | Earlier vector routines (`as43`, one run) | 47.2 ms | 21.2 |
| Dec 21 | Corrected unaligned loads (`as49`, one run) | 52.7 ms | 19.0 |

### Slow frames and the opening

The December 20–21 comparisons use the CubeXX's 360×360 gameplay preset, with EmulationStation stopped
and the stock 1.512 GHz CPU limit. The combat runs last 200 seconds and the opening runs 110 seconds.
We discard frames 1–300 and average the remaining complete 60-frame windows. The p99 column averages the
individual windows' 99th percentiles. The worst column gives the longest frame in any of those windows.

| Test | Build | Mean ms | Mean window p99 ms | Worst ms |
| --- | --- | ---: | ---: | ---: |
| Firefight 1 | `as38` | 56.1 | 97.6 | 352.8 |
| Firefight 2 | `as38` | 51.2 | 90.1 | 458.2 |
| Firefight 3 | `as38` | 48.5 | 82.7 | 448.8 |
| Firefight 1 | `as40pgo` | 51.2 | 86.7 | 344.7 |
| Firefight 2 | `as40pgo` | 50.2 | 89.6 | 469.4 |
| Firefight 3 | `as40pgo` | 52.1 | 86.6 | 297.2 |
| Firefight | `as43` | 47.2 | 80.6 | 779.1 |
| Firefight | `as49` | 52.7 | 87.6 | 1,712.2 |
| Opening | `as38` | 58.2 | 119.7 | 1,040.7 |
| Opening | `as40pgo` | 52.8 | 103.9 | 1,141.4 |

The three runs each of `as38` and `as40pgo` came from separate sessions. Each alternated with a build we subsequently excluded.
Differences in route, shader load and temperature make small gaps hard to interpret.

### How often the corrected build reached 30 fps

In the regular `as49` run, only four of 48 complete windows reported 30.0 fps at the log's precision.
Frames 1981–2100 and 2341–2460 lasted about four seconds each. The 60 frames immediately after
the first stretch averaged 15.8 fps. The worst frame, 1829, took 1.71 seconds.

We tested two settings without changing the default. These are individual 200-second hunts on
The Covenant with the same 300-frame warmup. Compare each change with its own control.

| Test | Mean ms | Mean window p99 ms | Worst ms | Average fps |
| --- | ---: | ---: | ---: | ---: |
| GL thread timing enabled, 360×360 | 54.8 | 91.6 | 312.5 | 18.2 |
| GL thread timing enabled, scene at 80% on each axis | 50.2 | 83.6 | 958.8 | 19.9 |
| Normal settings, bloom every second frame | 52.7 | 87.6 | 1,712.2 | 19.0 |
| Bloom every third frame, exposure every frame | 50.5 | 87.8 | 404.1 | 19.8 |

With GL timing enabled at full size, the GL thread spent 23.2 ms per frame in 708 indexed draw
calls and 12.9 ms binding framebuffers, including time waiting. The smaller scene had 36% fewer
pixels and the different route averaged 8% fewer indexed draws, so the timing gap cannot be
attributed to resolution alone. Neither setting reached 30 fps on average.

### Checking the picture before timing

We repeated the opening on the RG CubeXX with the same settings and no input. In the second 300-frame
interval, the shader build issued about **660 draws per frame**. The build at `f36c537` (`as39b`) issued
**266**. The audio-only comparison issued **629** and the profile-guided build issued **622**.
Keeping the new audio and other CPU changes but restoring the previous VMX vector routines (`as43`) brought
that count back to **626**. That isolates the regression to the vector changes or their interaction with the
compiler. It also invalidates the earlier claim that profile-guided optimisation made the game slower.

We then tested four builds, changing one part of the vector patch at a time. With normal inlining the
count stayed at 241 draws per frame. Restoring the register accessors gave 229, and restoring the previous
byte permutation gave 266. Only restoring integer shifts for the two partial loads (`lvlx` and `lvrx`)
recovered the expected picture, at **622 draws per frame**. The cleaned build produces the same executable
code as that test. It retains the new sound engine, register accessors, byte permutation and other CPU changes.

The table-lookup loads passed 1,048,576 isolated pairs of unaligned reads at both optimisation levels.
We know which change brings the scenery back. We still need to explain why those reads behave differently
in the full game.

Some shots of the sky still look too bright on multiple builds. We check the scenery and the recorded draw
counts together. The counts alone cannot tell us that the lighting is right.

The renderer reports cumulative draws every five frame reports. With `HALO3_FRAME_STATS=60`, subtract
the first draw count from the second and divide by 300. Dividing the last count by the final frame number
mixes two reporting intervals and can undercount the draws. Use this check on the same opening with the
same graphics settings and warm caches. The autopilot takes different routes each run.

Run `python3 tools/check_opening.py good.log candidate.log` on two idle openings. The check flags a drop
of more than 25% in this interval. It rejects incomplete logs and requires the standard 60-frame reports.
The threshold is a warning for this camera and preset. Confirm the result with captures before reporting speed.

## How the earlier walking tests were measured

- **Device:** Anbernic RG CubeXX (Allwinner H700: 4x Cortex-A53, Mali-G31 with one shader core at 696 MHz, 1 GB RAM),
  Knulli.
- **Scenes:** fixed spots reached by a scripted input file (the same view every run):
  - Sierra 117, the opening jungle (quiet, dense foliage);
  - The Covenant, the start of the level (from 2026-12-05 evening): an open battle on a lakeshore with marines, the
    Arbiter and enemies firing, long views. The harder of the two.
- **Combat runs (from 2026-12-09 evening):** timed inputs walked the player into the water and into rocks (cheap
  frames), so firefights are measured with a test autopilot, `HALO3_AUTOPILOT=hunt` (`src/input_autopilot.inc`): it
  goes for the nearest enemy AI it can see, keeps 6-10 m away strafing, aims and fires bursts, and walks around rocks
  and trees (line tests from the game tick). Its numbers are reported as calm stretches vs firefights.
- **Conditions:** as a game launcher runs a port: the firmware's frontend (EmulationStation) stopped, the CPU
  governor on performance, the GPU's lowest frequency pinned to its highest. All three are restored afterwards.
- **Numbers:** the game's own frame statistics every 10 frames (`HALO3_FRAME_STATS=10`): mean frame time, median, 99th
  percentile and the worst frame. Runs last 6-17 minutes. Reported: the median of the window means over the windows
  after frame 1000, and each window's worst frame as a median and 95th percentile over the run (the lows).
- **Warm caches only.** The first run in a new level compiles its shaders on the handheld (minutes). Draws whose
  shaders are not ready are skipped meanwhile, which makes that run look faster than it is. Its numbers are not
  used.
- **No profiler in timing runs.** The renderer's pass profiler (`HALO3_GLES_PROFILE`) calls glFinish at each pass
  boundary, so it serialises the CPU and the GPU. It is used only to split a frame, never for frame rates.

## Earlier settings (2026-12-09 — 360x360 preset on RG CubeXX)

| Setting | Value | What it does |
| --- | --- | --- |
| `HALO3_RESOLUTION` | 360x360 (1:1 default) / 320x320 (Max headroom) / 400x225–512x288 (16:9) | `360x360` is an exact 2× integer upscale to the RG CubeXX's 720×720 LCD (`+26.6%` sharper than 320x320) |
| `HALO3_UI_RES_SCALE` | `menu` | dynamically scales `_surface_display` to `2×` (**exact 1:1 native 720×720**) on Main Menu, Lobbies, and Pause/Settings menus, dropping to `1×` in 3D combat (`+9 ms/frame` saved) |
| `HALO3_MENU_4X3` | 1 | uses Bungie's 4:3 authored menu layout on narrow/square displays for larger, crisp menu text |
| `HALO3_PARTICLES` / `PARTICLE_BUDGET` / `HANDHELD_PARTICLE` | `2` / `256` / `1` | Halo CE-style CPU particle simulator (zero compute shaders) + 55-line GLES billboard VS + dedicated per-frame 256 KB upload buffer (respecting Mali-G31's 262 KB TBO cap) |
| `HALO3_SHADOW_RES` / `SHADOW_DISTANCE_SCALE` | `256` / `2.5` | compact 256×256 shadow maps with extended fade distance for fast Mali-G31 shadow passes |
| `HALO3_EVICT_IDLE_FRAMES` / `TEXTURE_MAX` | `300` / `auto256` | evicts unused textures/buffers after ~10 s so Menu → Level transitions stay at ~528 MB RSS / 374 MB free RAM |
| `HALO3_DETAIL_SCALE` / `LOD_SCALE` / `DECORATOR_SCALE` / `INSTANCE_SCALE` / `NEAR` / `ACTOR_SCALE` | `0.22` / `0.15` / `0.25` / `0.20` / `6` / `0.24` | tuned split-screen detail tier with smooth Hermite foliage fade (no pop-in) and full combat biped/vehicle draw distance |
| `HALO3_GLES_HANDHELD_BUMP` / `HANDHELD_FOG` / `HANDHELD_WATER` | `1` / `0` / `1` | bump-mapped terrain + L1-SH metallic specular/Fresnel rim (`xe_c_vs[4]` + `xe_c_ps[108]` uploaded via `GLSL_ROWS=2`), real volumetric god-rays, and dual-wave animated refracted sparkling water |
| `HALO3_GLES_STATIC_FOLIAGE` | foliage VS list | removes per-vertex wind oscillation math on distant tree foliage vertex shaders |

Results (2026-12-09 — 360x360 1:1 Max-Fidelity + dynamic 720x720 menus + live Mali-G31 CPU particles, timed walking and firing scripts, 0 skipped draws):

| Scene & preset | Steady-state FPS | Window median | Window p99 | Peak RSS | GPU images / buffers | Draws issued (skipped) |
| --- | --- | --- | --- | --- | --- | --- |
| **Main Menu / Lobbies / Pause Menu (native `720x720`)** | **30.0** | **33.3 ms** | — | 528 MB (Menu→S117) | — | 385,969 (**0**) |
| **Sierra 117 (`010_jungle`, walking deep jungle, AR bursts, grenade, pan)** | **29.8–30.0** | **33.28–33.40 ms** | **35.87–36.89 ms** | **637 MB** | 47.0 / 42.9 MB | 330,964 (**0**) |
| **Valhalla (`riverworld`, running, AR bursts, 2 grenades, river pan)** | **29.9–30.2** | **32.96–33.46 ms** | **37.00–38.73 ms** | **594 MB** | 45.3 / 39.2 MB | 160,333 (**0**) |
| **The Covenant (`100_citadel`, moving & firing on beach/ocean)** | **26.2–28.8** | **33.54–34.08 ms** | 55.6–98.7 ms | **683 MB** | 49.7 / 38.2 MB | 60,051 (**0**) |

### Previous settings (2026-12-07)

| Setting | Value | What it does |
| --- | --- | --- |
| `HALO3_RESOLUTION` | 480x270 (or 512x288) | internal resolution, scaled to the screen (`512x288`: +14% sharper pixels at ~30 fps) |
| `HALO3_RENDER_TIER` | 4 | the game's 4-player split-screen detail row: decorators, LODs, decals, lights, shadows |
| `HALO3_DETAIL_SCALE` | 0.18 | the row's fade distances scaled down |
| `HALO3_LOD_SCALE` | 0.1 | the LOD switch distances scaled down |
| `HALO3_INSTANCE_SCALE` / `NEAR` | 0.12 / 3 | instanced trees/plants fade sooner beyond 9 m |
| `HALO3_DRAW_DISTANCE` | 0.5 | half the object and decorator distances |
| `HALO3_ANISOTROPY` | 4 | 4x anisotropic filtering (free on Mali-G31) |
| `HALO3_VK_THREAD` | 1 | the Xbox GPU front end and the GL calls on their own thread |
| `HALO3_GLES_HANDHELD_LIGHTING` | 2 | the simplified lighting: albedo x lightmap or light probe, with eye-distance fog |
| `HALO3_GLES_HANDHELD_ALBEDO` | 1 | the albedo pass without its normal output |
| `HALO3_GLES_MEDIUMP_VARYINGS` | 1 | material shaders' interpolants at half precision |
| `HALO3_GLES_TEXTURE_MAX` | auto | memory-adaptive texture cap (512 / 256 / 128 by free RAM) |
| `HALO3_MOTION_BLUR` / `PARTICLES` | 0 / 0 | no motion blur or GPU particle updates |
| `HALO3_GLES_VERTEX_SPEC` | 1 | vertex shaders specialised per vertex layout |
| `HALO3_GLES_ZERO_RULE` / `MEDIUMP` | materials / materials | IEEE multiplies & half precision in materials; full precision + zero rule in post |
| `HALO3_READBACK_LAG` | 1 | exposure readback uses the previous finished frame |
| `HALO3_LOGICAL_EXCHANGE` / `GAMMA_SRGB` / `PWL_SHARE` | 1 / 1 / 1 | zero-copy view exchange, 8-bit sRGB gamma targets, PWL-coded bloom source |
| `HALO3_GLES_HANDHELD_OPT` / `FOG` / `WATER` / `EARLY_ALPHA` / `NO_TRANS_LIGHTS` / `NO_VFETCH_BOUNDS` | 1 | handheld shader simplifications (eye-distance fog, lightweight water, early foliage discard, trimmed transparent loops) |
| `HALO3_HW_SRGB_TEX` / `NO_SHADER_DEGAMMA` / `ALBEDO_TRIM_VARYINGS` | 1 / 2 / 1 | hardware sRGB textures, software degamma stripped in materials & post/HUD, dead albedo varyings trimmed |
| `HALO3_GLSL_ROWS` / `FAST_BINDS` / `FAST_PRESENT` | 2 / 1 / 2 | live GLSL UBO row & Pass-1/2 fetch pruning, cached binary introspection & shared VBOs, textured present |
| `HALO3_GLES_COPY_TEXSUB` / `SKIP_NORMAL_COPY` / `SKIP_DEPTH_COPY` / `RENAME` / `BLOOM_HANDOFF` | 1 / 1 / 1 / 1 / 4 | fast in-pass small copies, skip unread normal/depth resolves, rename full-res resolve destinations, 7–8 zero-extra-FBO handoffs |
| `HALO3_GLES_HANDHELD_BUMP` / `HALO3_GLES_HANDHELD_FOG` | 1 / 0 (High-Fidelity) | G-buffer normal (`tf11`) L1-SH directional lighting + terrain bump relief with zero-copy `a2b10g10r10_unorm` normal handoff and real volumetric fog/god-rays |
| `HALO3_HUD_FULL_HEIGHT` / `HALO3_FOV_SCALE` | 1 / 1.20 (1:1 displays) | full-height unstretched 1:1 HUD anchoring and diagonal FOV compensation on square screens (e.g. RG CubeXX 720x720) |
| `HALO3_ACTOR_SCALE` / `HALO3_SHADOW_RES` / `HALO3_OPTIONAL_RESOURCES` | 0.05–0.28 / 512 / 0 | extended biped/vehicle draw distance with low-LOD far falloff, 512x512 shadow maps (-4x shadow fill), drop unused optional resources for RAM headroom |

Results (2026-12-07 evening — 1:1 High-Fidelity `HANDHELD_BUMP=1` + `HANDHELD_FOG=0` + `TEX256` + `SHADOW_RES=512`, 0 skipped draws):

| Scene & preset | Window p50 | fps | Mali GPU active | Min free RAM |
| --- | --- | --- | --- | --- |
| **Main Menu, 320x320 1:1 High-Fidelity** | **33.33 ms** | **30.0** | — | — |
| **Opening Cutscene (`005_intro`), 320x320 1:1 High-Fidelity** | **33.33 ms** | **30.0** | **66%** | **355 MB** |
| **The Covenant (`100_citadel`), 320x320 1:1 High-Fidelity** | **33.32 ms** | **30.0** | **52%** | **169 MB** |
| **Sierra 117 (`010_jungle`), 320x320 1:1 High-Fidelity (`ACTOR_SCALE=0.05`)** | **33.78 ms** | **29.2** | **77%** | ~290 MB |
| **Sierra 117 (`010_jungle`), 320x320 1:1 High-Fidelity (`ACTOR_SCALE=0.28`)** | **41.39 ms** | **23.7** | **69%** | **290 MB** |
| **Sierra 117 (`010_jungle`), 360x360 1:1 Crisp (albedo + 256px textures)** | **33.42 ms** | **29.9** | **78%** | ~300 MB |

Results (2026-12-07, Stage 36 widescreen baseline, 0 skipped draws):

| Scene & resolution | Window p50 | Window avg | fps | Worst window p50 | Mali GPU active | Min free RAM |
| --- | --- | --- | --- | --- | --- | --- |
| **Sierra 117 jungle, 480x270** | **33.33 ms** | **33.33 ms** | **30.0** | 34.5–35.9 ms | **83%** (~27.6 ms) | ~240 MB |
| **The Covenant, 480x270** | **33.19 ms** | **33.30 ms** | **30.0** | **35.3 ms** | ~81% (~27 ms) | **84 MB** |
| **Sierra 117 jungle, 512x288** | **33.29 ms** | **33.34 ms** | **30.0** | **33.9 ms** | **89%** (~29.6 ms) | **256 MB** |
| **The Covenant, 512x288** | **33.39 ms** | **33.53 ms** | **29.95** | 37.8 ms | **93%** (~31.1 ms) | **101 MB** |
| Sierra 117 jungle, 544x306 | 33.39 ms | 33.38 ms | 29.95 | 36.2 ms | 93% (~31.0 ms) | — |
| The Covenant, 544x306 | 34.95 ms | 34.92 ms | 28.6 | 38.4 ms | 96% (~33.6 ms) | — |
| The Covenant, 576x324 | 37.15 ms | 37.11 ms | 26.9 | 44.4 ms | ~100% | — |

Historical progression (earlier builds):

Results (2026-12-05 evening build):

| Scene | Frame time | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- |
| Sierra 117 jungle | 90.6 ms | 11.0 | 92.9 / 96.2 ms |
| The Covenant, opening battle | 122.5 ms | 8.2 | 126.2 / 132.9 ms |
| The Covenant, half draw distance, textures 128 (night) | 112.2 ms | 8.9 | 115.7 / 120.2 ms |

Results (2026-12-05 late night, the settings above; the first row with `HALO3_GLES_HANDHELD_LIGHTING=0`):

| Scene | Frame time | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- |
| Sierra 117 jungle, original lighting | 83.2 ms | 12.0 | 85.8 / 90.9 ms |
| Sierra 117 jungle, handheld lighting | 61.1 ms | 16.4 | 63.1 / 69.5 ms |
| The Covenant, handheld lighting | 74.8 ms | 13.4 | 78.3 / 83.2 ms |

Results (2026-12-06, the settings above):

| Scene | Frame time | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- |
| Sierra 117 jungle | 55.1 ms | 18.1 | 57.4 / 61.1 ms |
| The Covenant | 67.7 ms | 14.8 | 70.1 / 75.3 ms |

Real costs in The Covenant, measured by skipping one thing at a time: foliage 8.7 ms (alpha-tested leaves in the
albedo pass are most of it), water 3.7 ms, HUD 1.0 ms, final composite 0.4 ms. With every draw call issued but no
rasterization, the game reaches its own 30 fps cap: the CPU side fits, the GPU is the gap.

Note: a run's numbers count only if every shader program was compiled before it. A program that cannot be compiled
during play (too little free memory) has its draws skipped for that run, which makes the frame look cheaper than it
is. Timing runs are therefore always a second start with a warm program cache.

## Where a frame goes

**Now (2026-12-11, 360x360, a firefight on The Covenant):** GPU time per pass from the Mali's counters, with the pass
profiler (each pass alone, 696 MHz), 62.6 ms per frame in all:

| Pass | GPU | Fragment | Vertex |
| --- | --- | --- | --- |
| Lighting | 25.3 ms | 10.6 ms | 14.8 ms |
| Albedo | 15.0 ms | 8.0 ms | 7.0 ms |
| Water and transparents | 7.3 ms | 5.3 ms | 2.0 ms |
| Upscale with display gamma (`HALO3_GLES_FAST_PRESENT=2`; mode 1, now the default, ~2 ms) | 6.2 ms | | |
| Composite ~2.5, dither pass 1.0, bloom passes and copies ~0.1-0.2 each | ~5 ms | | |

In play the GPU is about 96% busy in firefights once the driver's submission thread runs at nice -10
(`HALO3_GLES_DRIVER_NICE`), and the thermal governor (power_allocator, control trip 70 C) holds it at 600 MHz for
65-72% of a 200 s run. So a firefight frame is the GPU's work at its throttled clock; 30 fps there needs that work
cut by about 40%.

**Earlier (2026-12-05):** with the pass profiler (each pass timed alone, 166 ms per frame at detail 0.5):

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
| 416x234 (detail 0.25) | 88 ms |
| 320x180 (detail 0.25) | 79 ms |
| Bilinear instead of trilinear mip filtering | no change (90.4 vs 90.6 ms) |
| Draw distance 0.5, detail scale 0.5 | 111 ms |
| CPU only: every draw's pixels skipped (measured at the 5.8 fps stage) | ~66 ms on the render thread (15 fps) |

The CPU limit means the GPU and the CPU both have to roughly halve again for 30 fps.

## GPU counters and CPU profile (jungle, 480x270, detail 0.25)

- Mali hardware counters over 10 s: GPU active 78% of the time, fragment work 60%, vertex/tiler 20% (at 320x180:
  72% / 52% / 21%). The rest of the time the GPU waits for the CPU.
- Resolution scaling (95 / 88 / 79 ms at 480x270 / 416x234 / 320x180): about 30 ms of the frame scales with pixels,
  about 65 ms does not.
- CPU sampling profile: the render thread (game render submission, the Xbox GPU front end and the GLES backend on one
  thread) spends about half its time in the Mali driver. The game thread (AI, physics, objects) and the audio mixer
  run on other cores.

## Memory (The Covenant)

The H700 handhelds have 1 GB of RAM shared by the CPU and GPU; about 800 MB is free with the frontend stopped. At the
start of The Covenant the game's own memory (the Xbox's physical memory) has 413 MB resident, the Mali driver's GPU
memory is 271 MB (textures and render targets ~110 MB, buffers ~46 MB, the rest the driver's own: compiled shaders,
tiler heap), and the free memory drops to ~56 MB. One run was killed by the out-of-memory killer.
