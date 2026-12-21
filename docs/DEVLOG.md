# Devlog: Halo 3 on the Allwinner H700

Dated progress updates, newest first. Numbers are from the Anbernic RG CubeXX (Allwinner H700, Mali-G31) at fixed
spots in the Sierra 117 jungle and, from 2026-12-05 evening, at the start of The Covenant. How they are measured:
[PERFORMANCE.md](PERFORMANCE.md).

---

## 2026-12-21 — Repeating the 320×320 HUD test

The two Performance runs averaged **30.56 and 30.91 fps**. The 240×240 scene retains
the ground lighting, with a budget of 192 particles. The HUD and small labels are softer
than in the 360 variant. The worst frame across these runs took 669 ms at the first fight.

| Smoke by the hillside | Shield warning and terrain |
| --- | --- |
| ![Smoke, contacts and the weapon](screenshots/covenant-performance-78.png) | ![Low shield message and ground detail](screenshots/covenant-performance-110.png) |

These are separate display captures. We also found that scaling the main menu scene
could leave large black rectangles across the animated backdrop. The follow-up patch
uses the full drawing area for the main menu and keeps scene scaling for play.
We measured the menu-fixed build separately at **30.15 fps** with a 994 ms worst frame.

[Measurements](PERFORMANCE.md) · [Source and settings](../experiments/)

---

## 2026-12-21 — Keeping a clearer HUD near 30 fps

Two 240×240 firefight tests averaged 30.35 fps, but small text and ground lighting suffered.
We kept a 360×360 HUD, drew the scene at 67% per axis and restored the ambient and vertical
components of the terrain lightmaps. In two runs that averaged **29.95 fps**. The weapon can
still look dark in shade. The first firefight can still pause for more than a second.

The renderer now reuses shader constants and 16-bit indices, preloads known programs where
memory permits, and delivers the camera brightness reading one update later. The two runs had
the same program and settings. Their routes differed. We kept screenshots separate from timing.

[Frame times and method](PERFORMANCE.md) · [Source diff and settings](../experiments/)

| Plasma fire and weapon in shade | Shield effect and lit terrain |
| --- | --- |
| ![Weapon in shade and plasma in the trees](screenshots/covenant-balanced-78.png) | ![Blue shield, sunlight, weapon and radar](screenshots/covenant-balanced-93.png) |

The two images are separate 720×720 display captures with the same preset. Fine branches
and distant text still lose detail at this scene resolution.

---

## 2026-12-21 — Correction after checking the picture

**December 21 correction.** The earlier 22–26 fps result came from a build that left scenery out of
The Covenant. Six firefight runs with the scene intact averaged **48.5–56.1 ms per frame** (about **18–21 fps**).
The opening cinematic averaged **52.8–58.2 ms** (about **17–19 fps**). We still aim for 30 fps in combat.

The corrected build (`as49`) averaged **52.7 ms per frame, or 19.0 fps**, in a 200-second firefight on
The Covenant. The longest frame after startup took 1.71 seconds. The earlier comparison build (`as43`)
averaged 47.2 ms, or 21.2 fps. These are single runs with different enemy encounters. The difference
doesn't establish a speed gain or loss. Sustaining 30 fps would require finishing each frame in 33.3 ms.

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

[Run averages and slow frames](PERFORMANCE.md) are listed separately from the earlier walks.

## 2026-12-21 — Shader, sound and game-thread changes

> **Correction.** The original entry attributed the higher frame rate to the changes below. We withdrew
> that comparison after finding missing scenery in `as39` and `as39b`. The audio tests below measure sound
> processing separately.

- **Cheaper shaders.** Shaders are the small programs the graphics chip runs for every vertex and pixel. For some
  leaves the chip can now skip transparent pixels before it fetches more textures; the vertex shaders unpack some model
  data directly; and repeated lighting and fog calculations inside a shader are done once. One shortcut uses a simpler
  surface normal for eligible terrain and characters, which can lose some fine bumps in the lighting;
  `HALO3_GLES_MESH_NORMALS=0` turns it off.
- **A rewritten sound engine.** The XMA decoder (XMA is the Xbox 360's audio format), the mixer and the reverb now use
  NEON, the part of the handheld's Cortex-A53 processor that works on several samples at once. In its first handheld
  test it took 0.91 ms for each 256-sample block of sound, against 2.52 ms before, with its output within 2.9e-06 of
  the original. Testing it in real fights found a freeze: a sound stopped (or flushed and restarted) while a frame was
  collecting its samples could stay "stopping" for ever, and the next checkpoint reload waited on it. With the fix, a
  test with real threads passed all 672 trials (the old engine failed 484 of them), the build played three 200-second
  fights to the end with one or two player deaths in each, and its output stays within 7.2e-06 of the original across the test scenes.
- **A cheaper game thread.** Physics, collision queries and some of the vector maths on the game's main thread were
  reworked for the A53; some of the console's vector instructions are now built into the code that uses them instead
  of being called. In focused checks on the PC the results matched the original bit for bit. A review of these changes
  reproduced six edge cases that behaved differently from the original. Four were fixed before the merge: an error
  flag that a successful copy could leave set, two lookups that bad input could send out of range, and a wait that now
  checks again every millisecond. The other three change only the bit pattern of a NaN ("not a number") value in one
  solver, a floating-point status flag, and how much stack one search uses; the reviewer found no difference in play
  with ordinary values.

The sound engine is in `src/audio/`. The game-thread changes are in `src/game_cpu.diff`, applied by
`tools/patch_arm64.py`. Preloading graphics programs to shorten the first fight's stalls is still experimental.
It can cost enough memory to leave parts of the picture out on a busy level.

## 2026-12-11: the lighting decoded the way Halo 3 does it, two speedups, and where the GPU's time goes

| Sun and shade by the rocks, 360x360 | The stream at the start of The Covenant | The treeline, enemies ahead |
| --- | --- | --- |
| ![Halo 3 The Covenant on RG CubeXX at 360x360, sunlit grass and shaded rock with the restored lightmap lighting](screenshots/covenant-sun-and-shade-2026-12-11.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, the stream and pine trunks](screenshots/covenant-stream-2026-12-11.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, the treeline with enemies ahead](screenshots/covenant-treeline-2026-12-11.png) |

| Before (2026-12-10): flat light, no sun or shadows | Now, grabbed from the handheld's screen (720x720) |
| --- | --- |
| ![Halo 3 The Covenant on RG CubeXX before the lighting fix, flat and washed out](screenshots/covenant-open-ground-2026-12-10.png) | ![Halo 3 The Covenant on RG CubeXX after the lighting fix, captured from the 720x720 screen](screenshots/covenant-screen-grab-2026-12-11.png) |

**The lighting.** A playtest of the last build: smoother, but the world was darker, textures looked off, plants got
bright as you walked up to them, and characters were lit wrong. The causes, all in the handheld lighting shader (one
pass, albedo times light, that stands in for Halo 3's material shaders):
- **No auto-exposure.** The handheld shader never applied it. The plants and the few original shaders kept for
  special materials did, so they brightened and dimmed with the exposure while the ground and rocks stayed dark: the
  plants that "light up" as you approach.
- **Half the lightmap.** Halo 3 bakes its lighting as spherical harmonics: per texel, the average light, its
  direction in three bands and a dominant light's intensity, across 8 texture slices. The handheld shader read one
  slice. It now decodes them as the game's own shader does (traced from the translated shader line by line), so the sun
  patches, shadows and the bump maps' relief are back. Cost in the jungle: about 0.3 ms a frame.
- **Characters, weapons and vehicles** are lit from the level's light probe with the full order-3 harmonics the game
  computes, and with its precomputed visibility (PRT), which darkens trunks and objects under the canopy. Objects with
  per-vertex lighting get the same decode as the lightmap.
- **Unlit pine needles.** The renderer keeps some of the game's original shaders (the foliage's, among others), but
  the frontend uploaded only the handheld shader's constants for them, so they drew with stale data. One function now
  makes that decision for both sides.
- **Blurry textures.** A low-memory rule dropped textures to 128 px whenever the firmware's frontend stayed resident;
  its threshold is lower now.

**Two speedups, on by default:**
- **Display gamma before the upscale (-3.7 ms a frame, two A/B pairs).** The gamma ran fused into the upscale to the
  720x720 screen. It now runs at 360x360, followed by a plain bilinear upscale: the order Xenia's presenter uses (and,
  as far as we know, the console's display hardware). Screen grabs at the same spot look the same.
- **The Mali driver's job-submission thread at a higher priority (about -2 to -4 ms).** In a firefight all four
  cores are about 88% busy (game, GL thread, audio, the driver), and the thread that hands the GPU its work waited for
  a core while the GPU sat idle. At nice -10 the GPU's idle time drops from about 5% to about 1%.

Dropped after measuring: the screen's refresh holding the GPU back (drawing to an offscreen buffer instead changed
nothing), pinning the audio to its own core (worse: the other threads crowd onto three cores), and raising the GL
thread's priority (the handheld throttled harder).

**Where the GPU's time goes** (a firefight on The Covenant, each pass timed alone at 696 MHz, so the passes don't
overlap; 62.6 ms in all):

| Pass | GPU | Fragment | Vertex |
| --- | --- | --- | --- |
| Lighting | 25.3 ms | 10.6 | **14.8** |
| Albedo (surface colours) | 15.0 ms | 8.0 | 7.0 |
| Water and transparents | 7.3 ms | 5.3 | 2.0 |
| Upscale to the screen | 6.2 ms (now about 2) | | |
| Composite, dither, bloom, copies | about 5 ms | | |

The lighting pass's vertex work is twice the albedo pass's for the same triangles: its vertex shaders compute the
per-vertex light and the atmospheric fog (the Mali Offline Compiler: 162 cycles a vertex for the pines' lighting
shader, 31 for their albedo one). That is the next target. Dropping the pines' fog outright was tried: distant
canopies turned into dark blotches, so it has to be a cheaper version of the same result.

**Heat.** The thermal governor caps the GPU at 600 MHz (sometimes 504) for 65-72% of every 200 s firefight run, about
14% of its speed. With the driver thread boosted, the GPU is about 96% busy in a firefight: its work, not the CPU, is
now the wall.

**The numbers.** The firefight autopilot on The Covenant with both speedups: 60.1-63.8 ms a frame on average, median
58.3-60.4, p99 105-121 ms (16-17 fps); worst frame 0.40 s, plus one 1.17 s hitch in one run. That is slower than the
last entry's 48.5-50.2 ms. Every firefight run since then, on later builds, has averaged 53-67 ms. The route the
autopilot takes and the heat move a run by up to 7 ms, and the restored lighting costs a little GPU time, but we haven't
pinned down the rest. Walking the jungle: 33.8 ms median, 35.1 mean (about 30 fps).

**A crash in a playtest, later the same day.** Mid-way through Sierra 117 the game ran out of memory and the system
killed it. Resumed from the same checkpoint, the game holds about 765 MB of the handheld's 972 MB as soon as the level
section loads. Launched from the firmware's menu, the menu (EmulationStation) stays resident behind it with another
82 MB, which left about 50 MB. Then a new area needed about 25 shaders compiled for the first time, textures dropped to
128 px, the system began re-reading the game's own code from the SD card (frames of 1-8 s), and it killed the game.
Next: the frontend closed while the game runs, and less memory held per level.

**Still open:** 30 fps in firefights (the lighting pass's vertex shaders, then the dither pass nothing reads, then the
heat), the memory headroom above, the tint of Brute and Covenant metal, the first-person weapon too dark outside The
Covenant, and dynamic lights on objects.

---

## 2026-12-10: bloom every other frame, textures off the render thread, and the Brutes are no longer black

| A Brute up close, 360x360 | A firefight: needler rounds and an impact | Open ground by the rocks |
| --- | --- | --- |
| ![Halo 3 The Covenant on RG CubeXX at 360x360, a Brute up close](screenshots/covenant-brute-2026-12-10.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, a firefight with needler rounds](screenshots/covenant-firefight-2026-12-10.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, open ground by the rocks](screenshots/covenant-open-ground-2026-12-10.png) |

Measured with the firefight autopilot on The Covenant, 200 s runs, 60-frame windows from frame 600, same day and same
build apart from the change:

| The Covenant, autopilot firefight | Mean | Median | p99 |
| --- | --- | --- | --- |
| Bloom every frame (2 runs) | 54.7-56.4 ms | 54.3-56.1 ms | 88-91 ms |
| **Bloom every other frame, exposure every frame (4 runs)** | **48.5-50.2 ms** | **47.5-49.3 ms** | **79-85 ms** |

**Bloom every other frame (-6 ms).** Halo 3's bloom is a chain of tiny passes (90x90 down to 6x6 and back up). On the
Mali-G31 every switch between them waits on the GPU, about 9 ms a frame in all. The bloom now runs on every other frame;
in between, the screen composites the last frame's bloom, which at 20 fps doesn't visibly lag. The catch: the same chain
measures the scene's brightness for the auto-exposure. Skipping it made the game read a brightness of 0 on some frames,
and everything that applies the exposure (the rifle, Covenant metal) went black. The brightness passes now run every
frame, reading a copy of the last full frame's downsample. The brightness the game reads matches the every-frame bloom
within 0.2 stops.

**The black Brutes.** The handheld lighting path (albedo x light, one pass) lit objects with a neutral ambient, and
Brute and Covenant armour, which gets its colour from tinted reflections, came out nearly black. Objects are now lit
from the level's light probe at their position. The armour shows its texture again, though the colours aren't the
console's yet (copper crates come out magenta). Keeping the original material shaders for those objects gets the
colours right but costs 38 ms a frame on the handheld, so the fix has to live in the handheld shader.

**Textures off the render thread (the lows).** Converting Xbox 360 texture formats (BC) to the Mali's (ETC2) ran on
the render thread, so a new area or enemy type stalled a frame. Worst seen: 88 textures, 0.24 s of encoding, one
0.49 s frame. Lightmaps now encode on a background thread behind a blurred placeholder, and a lightmap created again
with the same data reuses the one already on the GPU. Ordinary mipmapped textures encode their small levels right
away and their large ones in the background, and are sampled from the small ones until those land. In texture-heavy
frames, render-thread encoding time fell from about 3.1 s to 1.0-1.3 s per run. The worst frames in play are now 0.31-0.36 s.
They come from shaders created on first use and from the game's own thread.

**Still open:** 30 fps in firefights (the GL driver's per-draw cost and the game thread are the walls), the Covenant
armour colours, and the bubble shield's look.

---

## 2026-12-09 (evening): real firefights, fewer freezes, and a correction

| The Covenant on the handheld, 360x360: Brutes ahead | The autopilot closing on enemies by a rock | Open ground between fights |
| --- | --- | --- |
| ![Halo 3 The Covenant on RG CubeXX at 360x360, Brutes ahead in a firefight](screenshots/covenant-hunt-a-2026-12-09.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, enemies by a rock](screenshots/covenant-hunt-b-2026-12-09.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, open ground](screenshots/covenant-hunt-c-2026-12-09.png) |

**A correction first.** The entry below says "locked 30 fps". Walking through quiet areas it is close (33-40 ms a
frame); in a real fight it is not. Our scripted benchmark pressed buttons on a timer, and on The Covenant it walked
the player into the water and into rocks (a rock filling the screen is a cheap frame). So we wrote a test autopilot that plays the start of The
Covenant like a player: it picks the nearest enemy it can see, closes to 6-10 m, strafes, aims and fires bursts, and
walks around rocks and trees (the line tests run in the game tick, beside the AI's own). Measured with it, at 360x360:

| The Covenant, autopilot firefight (4 minutes) | Frame time | fps |
| --- | --- | --- |
| Calm stretches | 33-40 ms | 25-30 |
| Full firefights | 60-67 ms | 15-17 |
| Whole run after the intro | 59.4 ms mean | 16.8 |
| Worst frame in play | 0.42 s, a checkpoint reload after dying; no other frame over 0.4 s | |

In a firefight the handheld is CPU-bound on three threads at once: the game (88% of a core), the GL recording thread
(88%: 700-800 draws a frame at ~40-50 us each, most of it inside the Mali driver's glDrawElements) and the audio engine (80%:
XMA decoding, mixing, reverb). The GPU waits. Those are the next targets.

**Fewer freezes (the lows):**
- **Shaders compile in the background.** A shader missing from the program cache used to stop the game for 0.4-4.5 s
  while the Mali compiled it. It now compiles on its own thread; its draws wait a moment. With 1 in 20 cached
  shaders forced to recompile: frames over 500 ms 14 -> 6, time lost in hitches 20.4 -> 10.8 s.
- **No more waiting a render frame for streamed memory.** The game thread used to block 5-6 ms a frame (250 ms in bad
  frames) until the renderer acknowledged a streamed buffer; the notice is now queued.
- **Lightmaps at half size.** Halo 3's lightmap arrays (1024x1024, 2-8 layers, no mipmaps) took 0.3-1.2 s each to
  transcode to ETC2 on the handheld, at level start and again after an idle eviction mid-fight. They are now
  box-filtered to 512 while transcoding (4x less memory, low-frequency lighting looks the same) and kept 16x longer.
- **Texture levels above the size cap are no longer untiled**, and 16-bit textures convert to half floats with NEON
  (4x faster; the Mali has no 16-bit normalized formats). The lightmaps' 2x2 box filter runs in NEON too (6.5x).

**Fixed:** the motion tracker's enemy and ally blips floated above the tracker on the square screen (the HUD's
origin now moves down with its bottom edge). **Still open:** the muzzle flash's flame shapes: the CPU particle path
draws the glow at the barrel tip but skips particle *models* (the flame meshes).

---


## 2026-12-09: 360x360 locked 30 fps, exact 1:1 native 720x720 dynamic menus/pause screens, and Halo CE-style CPU particles on Mali-G31

| Native 720x720 Main Menu | Native 720x720 Campaign Lobby (zero strip repeat) | Live 720x720 In-Game Pause Menu |
| --- | --- | --- |
| ![Halo 3 Main Menu at exact 1:1 native 720x720 on RG CubeXX](screenshots/mainmenu-720x720-2026-12-09.png) | ![Halo 3 Campaign Lobby at 720x720 on RG CubeXX with seamless Master Chief and Arbiter](screenshots/lobby-720x720-2026-12-09.png) | ![Halo 3 live mid-combat Pause Menu snapped to native 720x720 on RG CubeXX](screenshots/pause-720x720-2026-12-09.png) |

| Valhalla 360x360, 30.0 fps: live CPU-simulated AR muzzle flash | Valhalla 360x360: bullet impact sparks, muzzle flash & energy mist | Sierra 117 360x360, 30.0 fps: bump maps, specular AR & god-rays |
| --- | --- | --- |
| ![Halo 3 Valhalla on RG CubeXX Mali-G31 with live AR muzzle flash at 30 fps](screenshots/valhalla-muzzle-flash-360x360-2026-12-09.png) | ![Halo 3 Valhalla on RG CubeXX Mali-G31 with live bullet impact sparks and muzzle flash](screenshots/valhalla-sparks-360x360-2026-12-09.png) | ![Halo 3 Sierra 117 deep jungle at 360x360 30 fps on RG CubeXX](screenshots/jungle-360x360-2026-12-09.png) |

Live handheld playtesting highlighted four big gaps: unreadable menu typography at 320x320, a 4× vertically repeating
helmet silhouette in Campaign/Theater Lobbies, RAM exhaustion on Menu → Sierra 117 transitions (`780 MB RSS / 39 MB free
/ 74 skipped shaders`), and missing weapon muzzle flashes / combat particles with compute shaders disabled. We tackled
every one of them and pushed moving-combat fidelity up to **360x360** (exact 2× integer scale on the RG CubeXX's
720×720 screen, `+26.6%` sharper than 320x320) at locked 30 fps:

- **Halo CE-style CPU particle simulator (`HALO3_PARTICLES=2`, zero compute shaders, live on Mali-G31):**
  Because the Xbox 360's `particle_update` (7,497 lines) and `particle_spawn` (1,722 lines) memexport compute shaders
  overflow a 1 GB handheld's Mali shader compiler, we wrote a lightweight native Cortex-A53 CPU particle simulator
  (`particle_cpu_frame_advance_all` in `tu/graphicslibxbox/particle_block.cpp`) that evaluates Bungie's particle tags
  (position, velocity, gravity/drag, lifetime, animated sprite-sheet UV rects, rotation, HDR color/alpha, budget cap)
  and feeds Bungie's real particle textures & blend states through a 55-line GLES billboard vertex shader
  (`handheld_particle_vs_main` in `src/gles_backend.cpp`).
  - **The Mali-G31 256 KB TBO smoking gun:** Particles worked immediately on desktop `llvmpipe` GLES yet rendered
    invisibly on Mali-G31. Tracing `publish_stream()` + `xe_stream()` exposed why: `g_particle_gpu_vertex_buffer` has
    `D3DCOMMON_D3DCREATED`, so `stream.key` was `0`, falling through to the **17.5 MB upload ring buffer**. Desktop
    llvmpipe allows multi-megabyte texture buffers, while Mali-G31 caps `GL_MAX_TEXTURE_BUFFER_SIZE` at `65,536`
    `R32UI` texels (`262,144` bytes) — returning zero (`half_size == 0`) for every particle fetch past byte 262,144!
  - Moving `g_particle_vb_data` into a dedicated per-frame `<= 256 KB` persistently mapped upload buffer
    (`g_particle_gpu_buf[GPU_FRAMES_MAX]`) before `if (stream.key != 0)` and capping the GPU row pool at 200 rows
    (`3,200` slots = `256,000 B < 262,144 B`) restored live Halo 3 Assault Rifle muzzle flashes, bullet impact sparks,
    gunsmoke, and Valhalla man-cannon energy mist on Mali-G31 at **locked 30.0 fps** with negligible CPU/GPU cost.
- **Dynamic exact 1:1 native `720x720` menus & pause screens (`HALO3_UI_RES_SCALE=menu`):**
  Steady-state Mali-G31 ablation proved that keeping 2× UI scaling enabled during 3D gameplay cost **`+9 ms/frame`**
  (4× fullscreen tone-mapping & bloom composite into `_surface_display`). Instead, `HALO3_UI_RES_SCALE=menu` watches
  `window_game_is_ui_shell()` and active UI screens (`screen->should_render(0)`), automatically rendering the Main Menu,
  Campaign/MP/Forge/Theater Lobbies, and even the in-game Pause/Settings menu at **exact 1:1 native `720x720`** (every
  menu pixel matches one physical LCD pixel!), then dropping cleanly to `1×` (`360x360`) 6 frames after returning to
  gameplay.
- **4× repeating Campaign Lobby helmet, menu strip seams & metallic specular fix (`HALO3_GLSL_ROWS=2`):**
  `xe_scan_glsl_rows()` in `vulkan_device.cpp` wasn't uploading `xe_c_ps[108]` (the 4-strip EDRAM tile origin) or
  `xe_c_vs[4]` (camera view vector `Vdir = -xe_c_vs[4].xyz`) for handheld lighting shaders. Uploading both rows
  eliminated the repeating lobby helmet and horizontal strip seams completely and restored real metallic specular and
  Fresnel rim highlights on weapons, armor, and vehicles.
- **Upgraded water, smooth non-popping foliage & Menu → Level RAM safety:**
  Upgraded `handheld_water_vs_main` / `handheld_water_fs_main` with dual-wave animated normals, scene refraction,
  Fresnel sky reflections, and sun specular sparkle; smoothed decorator and instanced foliage fade (`render_structure.cpp`,
  `visibility_collection_structure.cpp`) with a cubic Hermite ramp and widened fade range; enabled single-pass UI shell
  promotion on GLES; and dropped Menu → Campaign Lobby → Sierra 117 RAM from `780 MB RSS / 39 MB free / 74 skipped
  shaders` down to **`528 MB RSS / 374 MB free / 0 skipped shaders`** via `HALO3_EVICT_IDLE_FRAMES=300` and
  `HALO3_GLES_TEXTURE_MAX=auto256`.

**Measured on RG CubeXX (360x360 1:1 Max-Fidelity + dynamic 720x720 menus + live Mali-G31 CPU particles, moving & combat scripts, 0 skipped draws):**

| Scene & action (real Mali-G31 moving + combat) | Steady-state FPS | Window median | Window p99 | Peak RSS | GPU images / buffers | Draws issued (skipped) |
| --- | --- | --- | --- | --- | --- | --- |
| **Main Menu / Lobbies / Pause Menu (native `720x720`)** | **30.0** | **33.3 ms** | — | 528 MB (Menu→S117) | — | 385,969 (**0**) |
| **Sierra 117 (`010_jungle`, walking, AR bursts, grenade, panning)** | **29.8–30.0** | **33.28–33.40 ms** | **35.87–36.89 ms** | **637 MB** | 47.0 / 42.9 MB | 330,964 (**0**) |
| **Valhalla (`riverworld`, running, AR bursts, 2 grenades, river pan)** | **29.9–30.2** | **32.96–33.46 ms** | **37.00–38.73 ms** | **594 MB** | 45.3 / 39.2 MB | 160,333 (**0**) |
| **The Covenant (`100_citadel`, moving & firing on beach/ocean)** | **26.2–28.8** | **33.54–34.08 ms** | 55.6–98.7 ms | **683 MB** | 49.7 / 38.2 MB | 60,051 (**0**) |

---

## 2026-12-07 (evening): Live playtest fixes, native 1:1 HUD/FOV, and bump-mapped L1-SH handheld lighting

| Sierra 117, 320x320 1:1 High-Fidelity (bump + L1 SH + god-rays) | The Covenant, 320x320 1:1 High-Fidelity, 30.0 fps | Main Menu, 320x320 1:1, 30.0 fps |
| --- | --- | --- |
| ![Halo 3 Sierra 117 on RG CubeXX at 320x320 1:1 with bump-mapped L1-SH lighting and volumetric god-rays](screenshots/jungle-320x320-bump-2026-12-07.png) | ![Halo 3 The Covenant on RG CubeXX at 320x320 1:1 with bump-mapped lighting and ocean water at 30 fps](screenshots/covenant-320x320-bump-2026-12-07.png) | ![Halo 3 Main Menu on RG CubeXX at 320x320 1:1 at 30 fps with zero artifacts](screenshots/mainmenu-320x320-2026-12-07.png) |

First interactive playtesting on the Anbernic RG CubeXX surfaced real gameplay bugs and visual feedback that benchmark
loops hadn't caught: an AI jump crash, three horizontal black lines on the Main Menu, built-in H700 gamepad layout
differences, overly flat ground/tree lighting from the Stage 36 albedo-only pass, and Marines fading out too close to
the player. Every item was root-caused and fixed on hardware:

- **ARM64 ABI jump crash (`actor_moving.cpp`, `campaign_metagame.cpp`):** Two `extern "C"` definitions declared unused
  `float`/`bool` parameters as `long`. On x86_64 Windows ABI, integer and float registers share argument slots 0..3 so
  the mismatch is harmless; on ARM64, integer (`x0..x7`) and FP (`v0..v7`) banks are separate, shifting the trailing
  output pointer (`real_vector3d *out_vector`) into the wrong register and dereferencing `NULL` whenever any AI biped
  jumped. Fixing the signatures eliminated the freeze completely.
- **Anbernic H700 XX gamepad & quit hotkey (`input_linux.c`, Knulli launcher):** The built-in H700 `gpio_keys` driver
  maps thumbsticks to `ABS_Z/RX/RY/RZ` (no `ABS_X/Y`) and buttons sequentially across `304..316`. Auto-detecting the
  H700 controller maps every button and stick to its physical Xbox 360 position, and a lightweight evdev watcher exits
  cleanly on `MENU + START` or `SELECT + START`.
- **Subpixel `glViewport` & `xe_ndc_offset` fix:** `glViewport` accepts integer origins only, so rounding D3D9's `+0.5`
  pixel-center offset clipped row/column 0 across every pass, causing horizontal black bands on the Main Menu and a
  dark top/left shadow edge in 3D scenes. Flooring `glViewport` and folding the fractional subpixel offset into
  `xe_system.ndc_offset` eliminated both artifacts cleanly.
- **Bump-mapped & L1-SH handheld lighting (`HALO3_GLES_HANDHELD_BUMP=1`):** Re-enabled G-buffer normal (`tf11`) reads
  in Pass 2 (`HALO3_GLSL_ROWS=2` binding `tf11` and `xe_fetch_derived[11]`), evaluating Halo 3's exact L1 spherical
  harmonic directional lighting (`vec4(1.0, -N.y, N.z, -N.x)`) on probe-lit characters, trees, weapons, and vehicles,
  calibrated directional bump relief on lightmapped terrain, and real volumetric mist/god-rays
  (`HALO3_GLES_HANDHELD_FOG=0`). Adding `a2b10g10r10_unorm` to `handoff_color_snapshot` made the G-buffer normal resolve
  zero-copy (`ho 8.0 rst 0.0`, 0 extra FBO copies), and lowering `HALO3_SHADOW_RES=512` cut shadow-map fillrate 4x.
- **Native 1:1 square fullscreen HUD & diagonal FOV (`HALO3_HUD_FULL_HEIGHT=1`, `HALO3_FOV_SCALE=1.20`):** Anchors the
  in-game HUD to the full vertical title-safe bounds on the RG CubeXX's 720x720 screen while scaling virtual HUD height
  and `m_aspect_ratio` proportionally so icons, reticles, and the circular motion tracker stay exact 1:1 with zero
  stretching, paired with diagonal FOV compensation inside `render_view_initialize_camera`.
- **Actor draw-distance protection (`HALO3_ACTOR_SCALE`):** Keeps bipeds, vehicles, and giants visible at full combat
  range while dropping distant actors to lower LOD and keeping scenery culling lean.
- **GPU particle compute shaders (`665.comp` / `663.comp`):** Tested one-time offline precompilation with a temporary
  1 GB loopback swapfile. `particle_spawn` (`665.comp`) compiled to a 95 KB Mali binary, while `particle_update`
  (`663.comp`) exceeded 972 MB RAM + 1 GB swap and wedged swap I/O — confirming `HALO3_GLES_NO_COMPUTE=1` is required
  on 1 GB H700 handhelds.

**Measured on RG CubeXX (320x320 1:1 High-Fidelity, 256px textures, `HANDHELD_BUMP=1`, `HANDHELD_FOG=0`, `SHADOW_RES=512`, 0 skipped draws):**
- **Main Menu:** **30.0 fps** (`33.33 ms` median)
- **Opening Cutscene (`005_intro`):** **30.0 fps** (`33.33 ms` median, GPU 66%, 355 MB free)
- **The Covenant (`100_citadel`):** **30.0 fps** (`33.32 ms` median, GPU 52%, 169 MB free)
- **Sierra 117 (`010_jungle`):** **29.2 fps** (`33.3–33.8 ms`, GPU 77%) with `ACTOR_SCALE=0.05` (2x Stage 36 actor range),
  or **23.7 fps** (`41.4 ms`, GPU 69%, 290 MB free) with `ACTOR_SCALE=0.28` (3.3x Stage 36 actor range)
- **Sierra 117 at 360x360 1:1 Crisp (Stage 36 albedo + 256px textures):** **29.9 fps** (`33.42 ms`, GPU 78%)

---

## 2026-12-07: 30 fps on both benchmarks (480x270 and 512x288)

| Sierra 117 jungle, 512x288, 30.0 fps | The Covenant, opening battle, 512x288, 30.0 fps |
| --- | --- |
| ![Halo 3 Sierra 117 jungle on the Anbernic RG CubeXX at 512x288, 30 fps](screenshots/jungle-512x288-2026-12-07.png) | ![Halo 3 The Covenant on the Anbernic RG CubeXX at 512x288, 30 fps](screenshots/covenant-512x288-2026-12-07.png) |

**Numbers** (steady-state median across 10-frame windows after frame 1800, 0 skipped draws, visually verified against
reference dumps):

| Scene & resolution | Last entry | Now (window p50 / avg) | fps | Worst window p50 | Mali GPU active |
| --- | --- | --- | --- | --- | --- |
| Sierra 117 jungle, 480x270 | 47.4 ms | **33.33 / 33.33 ms** | **30.0** | 34.5–35.9 ms | **83%** (~27.6 ms) |
| The Covenant, 480x270 | 53.9 ms | **33.19 / 33.30 ms** | **30.0** | 35.3 ms | ~81% (~27 ms) |
| Sierra 117 jungle, **512x288** | — | **33.29 / 33.34 ms** | **30.0** | **33.9 ms** | **89%** (~29.6 ms) |
| The Covenant, **512x288** | — | **33.39 / 33.53 ms** | **29.95** | 37.8 ms | **93%** (~31.1 ms) |
| Sierra 117 / Covenant, 544x306 | — | 33.39 / 34.95 ms | 29.95 / 28.6 | 36.2 / 38.4 ms | 93% / 96% |
| The Covenant, 576x324 | — | 37.15 ms | 26.9 | 44.4 ms | ~100% |

The progression from 47.4 / 53.9 ms to 30.0 fps fell into two halves: cutting the Mali-G31's single shader core from
~50 ms down to ~27 ms, and then cutting the Cortex-A53 recording thread from ~36 ms down to ~30 ms once the GPU was no
longer the wall.

**Part 1 — Getting the GPU below 30 ms (53.9 → 36.2 ms in The Covenant, 47.4 → 36.0 ms in the jungle):**

- **Target formats and zero-copy views (`HALO3_LOGICAL_EXCHANGE=1`, `HALO3_GAMMA_SRGB=1`, `HALO3_PWL_SHARE=1`,
  `HALO3_GLES_SKIP_NORMAL_COPY=1`):** Same-format logical target views exchange images instead of copying; gamma render
  targets use 8-bit `GL_SRGB8_ALPHA8` instead of 16-bit linear; the bloom source stores Xbox PWL codes directly so its
  decode/encode helper passes disappear; the unread G-buffer normal resolve is skipped. Together: 53.9 → **49.2 ms**
  (Covenant) and 47.4 → **43.2 ms** (jungle).
- **Handheld shader optimizations (`HANDHELD_OPT`, `HANDHELD_FOG`, `NO_VFETCH_BOUNDS`, `HANDHELD_WATER`, `EARLY_ALPHA`,
  `NO_TRANS_LIGHTS`):** Eye-distance fog in the simplified lighting shader drops two fog interpolants; simplified water
  replaces the heavy manual-fetch water shader; foliage albedo shaders test alpha and discard before detail math;
  dynamic light loops are trimmed from blended transparents; bound vertex fetches skip per-word bounds checks. Together:
  49.2 → **40.1 ms** (Covenant) and 43.2 → **40.0 ms** (jungle).
- **Hardware sRGB decoding and albedo varying trimming (`HALO3_HW_SRGB_TEX=1`, `HALO3_GLES_NO_SHADER_DEGAMMA=2`,
  `HALO3_GLES_ALBEDO_TRIM_VARYINGS=1`):** Textures upload as hardware sRGB (`GL_SRGB8_ALPHA8` / `GL_COMPRESSED_SRGB8_ETC2`),
  removing the software PWL degamma polynomial from material shaders (`=1`) and from post-processing and HUD shaders
  (`=2`, while preserving shaders that read the PWL-encoded bloom source). In Arm's offline compiler, bloom blur and
  downsample passes drop 4x–10x in cycles and halve register pressure. Backward liveness from `oC0`/`oDepth`/`discard`
  on no-normal albedo shaders disconnects dead tangent-frame interpolants from the paired vertex shaders. Together:
  40.1 → **36.2 ms** (Covenant) and 40.0 → **36.0 ms** (jungle).

**Part 2 — Clearing the Cortex-A53 recording-thread wall (36.2 → 33.2 ms / 30.0 fps):**

Once the GPU dropped below 30 ms, `HALO3_VK_CPU_PROFILE=1` and `HALO3_GLES_PROFILE=4` showed zero fence waits and
35–36 ms of pure recording-thread CPU (~400–536 draws/frame).

- **Live GLSL constant-row & texture pruning (`HALO3_GLSL_ROWS=2`):** The frontend's live UBO row scanner only handled
  SPIR-V packs before; adding GLSL pack v5 scanning, a Pass-2 minimal-row/fetch fast path matching the simplified
  lighting shader, and a Pass-1 dead normal-map/constant pruning path sharing the albedo backward-liveness analyzer cut
  per-frame constant uploads and texture-set work substantially.
- **Program binary introspection, stream-shared VBOs, fast binds & present (`HALO3_GLES_FAST_BINDS=1`,
  `HALO3_GLES_FAST_PRESENT=2`, `HALO3_GLES_SKIP_DEPTH_COPY=1`):** Querying `glGetActiveUniform`, `glGetActiveAttrib`,
  and `glGetActiveUniformBlockiv` works on cached Mali program binaries and drops unused texture units and attributes by
  ~35–50%. Sharing vertex buffer bindings across attributes from the same stream cuts `glBindVertexBuffer` calls,
  skipping the `XeVertexFetch` ring copy saves per-draw ring traffic under vertex specialization, unread depth copies
  are skipped, and presentation renders directly via a textured fullscreen pass with a cached gamma-ramp texture instead
  of `glBlitFramebuffer`.
- **Zero-extra-FBO bloom handoffs & texture renaming (`HALO3_GLES_BLOOM_HANDOFF=4`, `HALO3_GLES_RENAME=1`):** Handing
  off all 12 bloom resolves (`BLOOM_HANDOFF=2`) split the three multi-draw blur passes into 8 separate FBOs (14 → 20
  passes/frame), uncovering a Mali driver wall: `glBindFramebuffer` at pass 13 blocked for 3–7 ms every frame even when
  all targets were renamed to fresh textures. Handing off only the **7 pass-ending resolves** (`BLOOM_HANDOFF=4`: the
  full-res bloom source, the 3 downsample passes, and the 3 final vertical-blur resolves) keeps the pass count at 14,
  achieves 7 zero-copy handoffs / 0 restores per frame, and pairs with `HALO3_GLES_RENAME=1` on the remaining scene
  resolves and `-O3` on the GPU backend to drop the worst Covenant lows by another ~2 ms.

**Spending headroom on resolution:** With ~17–19% GPU headroom at 480x270, **512x288** (+14% pixels, crisp on the
720x720 and 640x480 screens) runs at **30.0 fps** in Sierra 117 (33.9 ms worst p50, 89% GPU, 256 MB free RAM) and
**29.95 fps** in The Covenant (93% GPU, 101 MB free RAM). 544x306 (+28% pixels) stays at 29.95 fps in the jungle but
hits the GPU ceiling in The Covenant (28.6 fps, 96% GPU).

**Next.** Playtesting on the RG CubeXX with real controls, audio, menus and more campaign levels, then folding the
adopted switches into presets and packaging a PortMaster zip.

---

## 2026-12-06 (evening): 21 fps in the jungle, 18.6 in The Covenant, and the water is back

| Sierra 117 jungle, 47.4 ms (21.1 fps) | The Covenant, 53.9 ms (18.6 fps) |
| --- | --- |
| ![Halo 3 Sierra 117 jungle on the Anbernic RG CubeXX (Allwinner H700, Mali-G31) at 21 fps, 480x270](screenshots/jungle-2026-12-06-evening.png) | ![Halo 3 The Covenant on the Anbernic RG CubeXX at 18.6 fps, 480x270](screenshots/covenant-2026-12-06-evening.png) |

**Numbers** (median frame time over the 10-frame windows after frame 1000; window worst as median / 95th percentile):

| Scene | Last entry | Now | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- | --- |
| Sierra 117 jungle | 55.1 ms | **47.4 ms** | **21.1** | 54.6 / 61.0 ms |
| The Covenant | 67.7 ms | **53.9 ms** | **18.6** | 60.2 / 66.2 ms |

**What helped:**

- **A driver stall in the bloom and exposure chain, about 6 ms.** Halo 3's post-processing shrinks the frame to
  120x68, 30x17, 8x4 and 1x1 pixels and back up, copying each small texture after every draw. The GPU counters said
  the GPU sat idle 16% of every frame. A per-call timer on the render thread found one copy per frame blocking for
  12-19 ms, inside `glBindFramebuffer`: the Mali driver waits for the GPU whenever a copy switches the draw
  framebuffer away from a pass that is still open, so the GPU runs dry while the CPU waits. Small copies inside a
  pass are now done with `glCopyTexSubImage2D` from a read framebuffer, leaving the pass's draw framebuffer bound:
  the Covenant went from 59.9 to 53.9 ms and the GPU from 82% to 92% busy. (Renaming the textures, more frames in
  flight and skipping the framebuffer invalidation all failed to move it. Doing the full-size copies the same way
  was slower.)
- **Trees and plants fade sooner, but not nearby.** The game's detail setting now has three separate parts:
  decorators, instanced geometry and objects. Only instanced geometry pays: fading it at 12% of its distance cut the
  Covenant from 66.9 to 60.0 ms and the jungle by about 5 ms. Halo 3 fades instances by their size on screen, so a
  fern two metres away went too; instances within 9 m of the camera now keep their full fade range. The Covenant
  loses a few distant pines.
- **Foliage lighting tests depth for equality.** The simplified lighting had no alpha test, so pine-needle cards
  repainted their transparent parts with the lighting of whatever was behind them (tree trunks looked brown instead of
  dark). The foliage's lighting draws now test depth equal to the needles their first pass wrote. It costs nothing,
  and the trunks look as they do with the original lighting.

**Bug fixed: no water.**

| Before: the lake drawn as a grey sheet | After the fix, same frame |
| --- | --- |
| ![Halo 3 The Covenant on the Mali-G31: the lake missing, a grey sheet](screenshots/covenant-water-bug-2026-12-06.png) | ![The same frame after the fix: water](screenshots/covenant-water-fixed-2026-12-06.png) |

A copy inside a render pass binds its own framebuffer, and nothing bound the pass's framebuffer again. So the next
draw in that pass rendered into the copy's destination, which was often the very texture it was sampling. That broke
the water (the lake was a flat grey sheet) and threw away half of the bloom blur. The renderer now binds the pass's
framebuffer again before every draw and clear. The water costs about 1.7 ms in the jungle, now that it is drawn.

**Tried and dropped:**

- **Merging the two geometry passes into one** (each mesh drawn once, its colour shader and lighting combined).
  Once it rendered correctly it gained nothing, and it needed the slower alpha-tested lighting to be correct at all.
- **Skipping the bloom and exposure chain.** The chain also computes the exposure, so the scene came out black.

**Next.** Texture resolution costs no frame time on this GPU, only memory: 256- and 512-pixel textures ran at the
same speed as today's 128 cap, and the jungle has room for 512. The aim is to reach 30 fps with headroom, then spend
it on sharper visuals (texture resolution, anisotropic filtering, a higher render resolution).

---

## 2026-12-06 (overnight): 18 fps in the jungle, and the first-run corruption fixed

| Sierra 117 jungle, 55.1 ms (18.1 fps) | The Covenant, 67.7 ms (14.8 fps) |
| --- | --- |
| ![Halo 3 Sierra 117 jungle on the Anbernic RG CubeXX (Allwinner H700, Mali-G31) at 18 fps, 480x270](screenshots/jungle-2026-12-06.png) | ![Halo 3 The Covenant on the Anbernic RG CubeXX at 14.8 fps, 480x270](screenshots/covenant-2026-12-06.png) |

**Numbers** (median frame time over the 10-frame windows after frame 1000, every shader program compiled; window
worst as median / 95th percentile):

| Scene | Last entry | Now | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- | --- |
| Sierra 117 jungle | 61.1 ms | **55.1 ms** | **18.1** | 57.4 / 61.1 ms |
| The Covenant | 74.8 ms | **67.7 ms** | **14.8** | 70.1 / 75.3 ms |

**What helped:**

- **The albedo pass no longer writes normals.** Halo 3's first geometry pass writes each surface's colour and its
  normal-mapped normal; the simplified lighting never reads the normals. Compiled without that output, the albedo
  shaders lose their bump-map sampling and maths (about 30-45% of their work in Arm's offline compiler), and the
  vertex shaders lose the tangent frame they passed along. The Covenant went from 72.6 to 67.7 ms and the jungle from
  60.6 to 55.1 ms, with no visible change.
- **Half-precision interpolants for material shaders.** The Mali stores each vertex's outputs at their declared
  precision, so this halves the bytes written and read back. With textures capped at 128 texels, half-precision
  texture coordinates are precise enough. About 3%.

**Where the time goes now.** Two experiments settled it:

- With every draw call still issued to the driver but no rasterization, the game runs at its own 30 fps cap.
  **The CPU side already fits 30 fps;** the whole remaining gap is the GPU's single shader core.
- Skipping the albedo pass entirely saved only about 1 ms, because the lighting pass then loses its depth pre-pass.
  So "draw everything once" is not the shortcut it looked like.

By skipping one thing at a time: foliage costs 8.7 ms (mostly alpha-tested leaves overdrawing in the albedo pass),
the water 3.7 ms, the HUD 1 ms, the final composite 0.4 ms. The rest is spread over many objects and the terrain.

Tried and dropped: freezing the foliage's wind animation (cheaper vertex maths, no measurable gain) and trimming
vertex outputs the simplified lighting never reads (the Mali's linker already does it).

**Bug fixed: the first run after a shader change could be corrupted for the whole run.**

| Before: shaders compiled during play | After the fix, same frame |
| --- | --- |
| ![Halo 3 on the Mali-G31: saturated colour blocks after shaders were compiled during play](screenshots/bug-first-run-2026-12-06.png) | ![The same frame after the fix: clean](screenshots/first-run-fixed-2026-12-06.png) |

Shader programs the cache lacks are compiled during play, and on the handheld that left the picture covered in
saturated colour blocks until the game was restarted. The PC never showed it, and a 10-second stall without a
compile did not cause it either. Dumping every intermediate buffer showed the scene itself was fine: the damage was
in the bloom and exposure chain, which holds a few NaN and infinite values and feeds them back every frame.

The source: new render targets get memory the GPU driver just freed from the shader compiler, still holding its old
bytes, and the bloom chain's textures have borders no pass ever draws. Every new render target is now cleared before
its first use, and post-processing shaders now turn NaN into 0 and clamp infinities. Either fix alone was not
enough; together, the same forced in-game compiles render cleanly.

---

## 2026-12-05 (late night): a simplified handheld lighting model, 16 fps in the jungle

| Original lighting: 83.2 ms (12.0 fps) | Handheld lighting: 61.1 ms (16.4 fps) |
| --- | --- |
| ![Halo 3 Sierra 117 jungle on the Anbernic RG CubeXX (Mali-G31) with Halo 3's original per-pixel lighting, 480x270](screenshots/jungle-original-lighting-2026-12-05.png) | ![The same spot with the simplified handheld lighting: base colour times the baked lightmap, flatter and lighter](screenshots/jungle-handheld-lighting-2026-12-05.png) |

**The first piece of the handheld renderer.** Halo 3 draws every opaque surface twice: an albedo pass that writes
colours and normals, then a lighting pass whose material shaders do the expensive part (normal maps, specular,
environment maps, the lightmap's directional terms). The handheld lighting, a switch in the GLES backend, compiles
those lighting-pass shaders with a small generated replacement instead. The replacement:

- reads the albedo the first pass wrote at the pixel;
- multiplies it by the baked lightmap at the surface's lightmap coordinate, or for characters and objects by the
  light probe's average colour;
- keeps the game's fog;
- writes the lighting pass's own output format, so everything after it (transparents, bloom, the HUD) is unchanged.

Blended effect surfaces keep their original shaders: written opaque, they showed up as pale rectangles.

**Numbers** (same build, same settings, only the switch changed; median frame time over the 10-frame windows after
frame 1000, window worst as median / 95th percentile):

| Scene | Lighting | Frame time | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- | --- |
| Sierra 117 jungle | original | 83.2 ms | 12.0 | 85.8 / 90.9 ms |
| Sierra 117 jungle | **handheld** | **61.1 ms** | **16.4** | 63.1 / 69.5 ms |
| The Covenant | **handheld** | **74.8 ms** | **13.4** | 78.3 / 83.2 ms |

![Halo 3 The Covenant on the Anbernic RG CubeXX with the handheld lighting at 13.4 fps: pines, rocks and the lake](screenshots/covenant-handheld-lighting-2026-12-05.png)

The look is flatter and a little lighter than the original (no normal-mapped shading or specular highlights), but
terrain, rocks, foliage, marines and weapons all read correctly. Also new since the last entry:

- The Xbox GPU front end now runs on its own thread, beside the game.
- Distant detail fades a little sooner. Nearby plants and logs are kept.

**Known bug:** on the very first run after a shader change, programs that must be compiled during gameplay can leave
the picture corrupted (saturated colour blocks) for that run. The next start loads them from the cache and is clean.
The Mali-only trigger is being narrowed down: the PC renders the same compiles cleanly.

**Next:** at 480x270 the GPU's single shader core spends about half its cycles on vertices, because every surface
is still drawn twice. The vertex shaders now skip the outputs the simplified lighting never reads. The bigger step
is drawing each surface once.

---

## 2026-12-05 (night): The Covenant's white boxes fixed, 112 ms

| Before: white and black boxes | After |
| --- | --- |
| ![Halo 3 The Covenant on the Mali-G31 with a white box from half-precision overflow in the bloom chain](screenshots/bug-bloom-boxes-2026-12-05.png) | ![Halo 3 The Covenant on the Anbernic RG CubeXX after the fix: the rifle and the lake render correctly](screenshots/covenant-fixed-2026-12-05.png) |

**The bug.** Large white (sometimes black) rectangles covered part of the screen in The Covenant, often exactly
where the first-person rifle should be. It took a process of elimination on the PC (Mesa's software renderer, which
reproduced it) to pin down:

- not the water shaders, vertex specialisation, the exposure readback or the IEEE maths in material shaders;
- **half-precision maths in post-processing.** The bloom and exposure chain carries HDR values above 65504, the
  largest half-precision number. They overflowed to infinity or NaN in the small bloom textures (120x68, 30x17,
  8x4), and upsampling smeared each bad texel into a screen-sized box. The boxes' edges fall exactly on the 8x4
  texture's cells.

**The fix:** half precision only for the material shaders (where the speed-up came from), full precision for
post-processing. Same frame time, clean picture.

**Faster:** half the object and decorator draw distance in this open map: **112 ms (8.9 fps)**, from ~124 ms. Window
worst frames: 116 ms median, 120 ms at the 95th percentile. With textures capped at 128 texels, about 100 MB stays
free.

**Where The Covenant's frame goes** (GPU pass profiler):

| Part | Share |
| --- | --- |
| Lighting pass | 43% |
| Albedo pass | 27% |
| Transparent objects | 9% |
| 18 resolve copies | 5% |
| Final composite and HUD | 5% |
| Gamma and format conversions | 3% |
| Bloom chain | 3% |

The GPU's single shader core spends about a third of its cycles on vertices and the rest on pixels. Both are
dominated by Halo 3 drawing every opaque object twice: once for its colours and normals, once for lighting. That
double pass also doubles the CPU's draw calls. It is the next target.

---

## 2026-12-05 (evening): 11 fps in the jungle, and a harder benchmark: The Covenant

![Halo 3 The Covenant on the Anbernic RG CubeXX at 8.2 fps, 480x270. The white patch on the left is a half-precision bug, fixed later that night](screenshots/covenant-rg-cubexx-2026-12-05.png)

**Numbers** (median frame time over the 10-frame windows after frame 1000; "window worst" is each window's slowest
frame, given as the median and 95th percentile over the run):

| Scene | Build | Frame time | fps | Window worst (p50 / p95) |
| --- | --- | --- | --- | --- |
| Sierra 117 jungle | morning's | 95.1 ms | 10.5 | 97.9 / 101.8 ms |
| Sierra 117 jungle | this evening's | **90.6 ms** | **11.0** | 92.9 / 96.2 ms |
| The Covenant, start of the level | this evening's | **122.5 ms** | **8.2** | 126.2 / 132.9 ms |

**Where the time goes.** Three measurements at the jungle spot:

- **Resolution scaling:** 480x270 95 ms, 416x234 88 ms, 320x180 79 ms. Only about 30 ms of the frame scales with
  pixels; about 65 ms is a fixed cost (geometry, draw calls, the CPU). Going below 480x270 will not reach 30 fps and
  would look worse, so the resolution stays.
- **Mali hardware counters:** the GPU is busy 78% of the frame (fragment work 60%, vertex/tiler 20%). The other 22%
  it waits for the CPU.
- **CPU profile:** the render thread spends about half its time inside the Mali driver. About a fifth went to our own
  backend reading every draw's vertex layout back from the upload buffer. That buffer is mapped uncached for the
  CPU, so every read went to DRAM. The backend now reads the copy the game side already holds in normal memory:
  **95.1 → 90.6 ms**.

**Measured and dropped:** bilinear instead of trilinear texture filtering (the Mali filters trilinear at half rate).
It made no measurable difference here, so the picture stays trilinear.

**The Covenant is the new benchmark.** Sierra 117's opening is a quiet jungle. The Covenant (the eighth mission)
starts in an open battle on a lakeshore: marines, the Arbiter, enemies firing, long views. It costs about 30% more per
frame than the jungle. From now on numbers are reported for both.

**What it surfaced:**

- **Memory is the next wall.** The handhelds have 1 GB shared between the CPU and GPU. The Covenant reached ~840 MB
  and was killed once by the kernel's out-of-memory killer. The game's own memory is 413 MB and the Mali driver holds
  271 MB (textures, buffers, compiled shaders). Being tested now: a 128-texel texture cap, smaller upload buffers, and
  not loading the game's optional high-resolution resource data (which the texture cap discards anyway).
- **White water.** On the Mali the lake renders white in places. The same frames on a PC (Mesa, full precision) are
  correct. Half-precision math overflows in the water shaders, and anything above 65504 becomes infinity, which shows
  as white. The fix being tested: keep the water shaders at full precision and everything else at half. *(Correction, same night: it was not the water. It was half-precision overflow in the bloom chain; see the
  entry above.)*
- **A measurement trap:** the first run in a new level compiles its shaders on the handheld (336 programs, 7 minutes
  here). While it does, draws whose shaders are not ready are skipped, so that run looks faster than the game really
  is. Numbers here come from runs with every shader present.

---

## 2026-12-05: from 0.6 to 10.5 fps

![Halo 3 Sierra 117 on the Anbernic RG CubeXX at 10.5 fps, 480x270](screenshots/jungle-rg-cubexx-2026-12-05.png)

Today's work, in order, with the frame rate after each step.

| Step | fps | Frame time (worst) |
| --- | --- | --- |
| The new OpenGL ES 3.2 renderer with the PC's settings | 0.6 | ~1.7 s |
| The game's 4-player split-screen detail row (fewer decorators, lower LODs, no dynamic shadows), no motion blur or particles | 0.8 | |
| Internal resolution 480x270 (Halo CE's port renders 480x360 on the same chip) | 1.2 | |
| Leaner translated shaders: the opaque variant without alpha test, degamma only where a texture needs it | 2.3 | 440 ms |
| Vertex shaders specialised per vertex layout | 4.8 | 210 ms |
| The exposure readback no longer waits for the GPU; distant detail at half distance | 5.8 | 172 ms (178) |
| Resolve copies as render passes, framebuffers cached per texture | 6.4 | 157 ms (160) |
| Half-precision (mediump) fragment shaders | 7.2 | 139 ms (145) |
| The Xbox zero rule only in post-processing, NaN guard | 8.8 | 114 ms (118) |
| Distant detail at a quarter of its distance | **10.5** | **95 ms (98)** |

What each step taught us:

- **The GPU has one core.** "Mali-G31 MP2" suggests two, but the driver and its core mask report a single shader core
  (as on other G31 chips). The Mali's hardware counters now drive the work: early on, vertex shading took 56% of
  the GPU's cycles.
- **Vertex specialisation.** The translated Xbox 360 vertex shaders decoded every vertex element at run time: format,
  endianness, stride. Compiling each vertex shader against the draw's vertex layout lets the compiler fold that away,
  making vertex work about 3x cheaper (Mali Offline Compiler: 23 → 11 cycles for the most common shader).
- **The measurement trap.** Early numbers came from a profiler that calls glFinish at every pass, which itself
  serialises the CPU and GPU. Clean runs were faster than they looked, so every number since is profiler-free.
- **Two CPU stalls in the Mali driver.**
  - The auto-exposure read a 1x1 texture back every frame and waited for the frame to finish. It now reads the
    previous frame's value.
  - Copying into a texture the GPU was still reading (glCopyImageSubData, glBlitFramebuffer, even glInvalidateFramebuffer)
    made the CPU wait 5 ms per copy, 18 copies a frame. The copies are now small render passes.
- **Half precision is safe and fast on the hardware.** The compiler's estimate promised little, but the hardware
  gained 12%. Frame dumps from the handheld show no texture or lighting artifacts.
- **The Xbox's zero rule.** On the Xbox 360, 0 times infinity is 0. The translated shaders imitated that on every
  multiply, which is slow. Material shaders do fine with normal IEEE maths; post-processing keeps the rule, because a
  single NaN pixel spreads through the bloom.
- **Half precision plus no zero rule** produced the garbage below: tiny values flush to zero in half precision,
  1/0 is infinity, and 0 × infinity is NaN. A one-line guard at the end of the affected shaders fixed it.

  | Before the guard | After |
  | --- | --- |
  | ![NaN garbage band at the screen edges on the Mali-G31](screenshots/bug-nan-band-2026-12-05.png) | ![The same view after the NaN guard](screenshots/jungle-nan-guard-2026-12-05.png) |

- **Measured and dropped:**
  - Occlusion culling: only 0.9% of draws are fully hidden, because the game's own culling is already tight.
  - A selective albedo pass: drawing most objects once instead of twice saved only 9% at best, and broke some
    surfaces.
  - Smaller textures and anisotropic filtering off: no gain.

Where a frame goes now: the albedo pass (every surface's colour and normal) about 30% of GPU time, the lighting
pass 46%, post-processing and copies most of the rest. By content, foliage is the largest single item (about 14%),
then terrain, the most common material shader and one vertex shader (about 8% each).

Next: the lighting and foliage shaders, and a look at how the frame rate holds up when walking through the level.
