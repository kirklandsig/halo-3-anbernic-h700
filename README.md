# Halo 3 on Anbernic H700 handhelds (RG CubeXX, RG35XX, RG40XX, RG34XX, RG28XX) — native ARM64 port for PortMaster

**Can an Allwinner H700 handheld run Halo 3?** This project is finding out. It is a native ARM64 (AArch64) port of
the [Halo 3 decompilation](https://github.com/summers-aaron/halo-3) to the Allwinner H700 and its Mali-G31 GPU, the
chip inside the Anbernic RG CubeXX, RG35XX Plus / H / SP / 2024, RG40XX H / V, RG34XX and RG28XX. There is no
emulation: no Xenia, no Box64, no Wine. The game is compiled for the handheld's Cortex-A53 cores and draws through a
new OpenGL ES 3.2 renderer written for the Mali-G31.

It is the sequel project to [Halo: Combat Evolved on the Anbernic RG35XX H](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx),
which runs at 40-60 fps on the same chip and ships as a Knulli zip and a PortMaster zip. Halo 3 will be packaged the
same way.

**More native ports for these handhelds** (Mario Kart 7, Super Smash Bros. Brawl, New Super Mario Bros. Wii, Super Mario Galaxy and
Super Mario 3D Land) are in [h700-ports](https://github.com/kirklandsig/h700-ports).

- **Status (2026-12-21): playable on the RG CubeXX at `360x360` in the development build.** In six runs of our automated firefight test on The Covenant it averaged 38-46 ms a frame depending on the run (about 22-26 fps); the opening cutscene averaged about 28 fps. The first fight still pauses for about a second while graphics programs load. The goal is 30 fps in firefights. Details in the [devlog](docs/DEVLOG.md).
- **Earlier status (2026-12-11): Playable on RG CubeXX at `360x360` (2× integer upscale), with native `720x720` menus and pause screens, Halo CE-style CPU particles, and the baked lighting decoded the way Halo 3 does it (sun, shadows, characters lit from the level's light probes): about 30 fps walking through quiet areas, 16-17 fps in firefights on The Covenant (58-64 ms a frame; 30 there is the open problem). Work in progress, no release yet.**
  - **Correction (2026-12-09 evening):** the 30 fps figures below were measured with timed inputs that, on The Covenant, walked the player into water and rocks. With a test autopilot that fights like a player, The Covenant runs 60-67 ms a frame in firefights and 33-40 ms in calm stretches; the CPU is the limit (the game, the GL driver and the audio engine each use most of a core). Details in the [devlog](docs/DEVLOG.md).
  - **1:1 30 FPS Max-Fidelity (`360x360` 3D gameplay + dynamic `720x720` menus/lobbies/pause screens via `HALO3_UI_RES_SCALE=menu` + CPU particles `HALO3_PARTICLES=2` + bump maps, L1-SH & metallic specular/rim + animated refracted water + smooth foliage fade + volumetric god-rays):**
    - **Main Menu, Lobbies & In-Game Pause Menu:** Exact 1:1 native **`720x720`** crisp text on the RG CubeXX LCD, switching dynamically to `360x360` during live combat to reclaim `+9 ms/frame`.
    - **Sierra 117 (`010_jungle`, moving & fighting in deep jungle):** **29.8–30.0 fps** (`median 33.3–33.4 ms`, `p99 35.9–36.9 ms`, `0` skipped draws, `635 MB` RSS).
    - **Valhalla (`riverworld`, moving, firing AR, throwing grenades, panning over river):** **29.9–30.2 fps** (`median 33.0–33.5 ms`, `p99 37.0–38.7 ms`, `0` skipped draws, `594 MB` RSS).
    - **The Covenant (`100_citadel`, moving & firing on beach/ocean):** **26.2–28.8 fps** (`median 33.5–34.1 ms`, `0` skipped draws, `635–683 MB` RSS).
    - **Menu → Campaign Lobby → Sierra 117 transition:** `528 MB` RSS, `374 MB` free RAM, `0` skipped shaders.
  - **16:9 Widescreen (`400x225` Max-Fidelity / `480x270`–`512x288` Stage 36):** **30.0 fps** in Sierra 117 and **30.0 / 29.95 fps** in The Covenant.
  - Built-in Anbernic H700 XX controls, audio, rumble, live muzzle flashes / bullet impact sparks / energy mist, and clean `MENU + START` quit are all working on hardware. Next: wider campaign playtesting and PortMaster packaging.
- **Test device:** Anbernic RG CubeXX (Allwinner H700, 720x720 screen, 1 GB RAM) running Knulli.
- **Distribution plan:** a PortMaster-format zip for any H700 firmware (Knulli, muOS, ROCKNIX, ...), like the Halo CE
  port. No release yet.
- **You need your own copy of the game.** This repository holds source code, build tools and documentation only:
  no game files, no shaders translated from the game, no Mali driver.
- **Licence:** CC0 1.0 for this project's own work; parts that modify the upstream decompilation carry its licence
  (see [NOTICE](NOTICE)).

## Contents

- [Latest progress](#latest-progress)
- [Screenshots](#screenshots)
- [Performance](#performance)
- [Supported devices](#supported-devices)
- [How it works](#how-it-works)
- [Roadmap](#roadmap)
- [FAQ](#faq)
- [Documentation](#documentation)
- [Legal notice](#legal-notice)
- [Credits](#credits)

## Latest progress

The full log with numbers for every step is in [docs/DEVLOG.md](docs/DEVLOG.md).

**2026-12-21: firefights at 22-26 fps, The Covenant's opening at about 28.** Our automated firefight test on The Covenant now averages 38-46 ms a frame in the development build, depending on the run (58-64 ms on 2026-12-11). Three changes did it: cheaper shaders, a sound engine rewritten for the handheld processor's NEON vector unit (with a freeze at checkpoint reloads found and fixed on the way), and a cheaper game thread (physics, collision and vector maths). The first fight's pause while graphics programs load, about a second, is the next target.

**2026-12-11: the lighting decoded the way Halo 3 does it, two speedups, and where the GPU's time goes.** The handheld
lighting shader now applies the auto-exposure and decodes Halo 3's spherical-harmonic lightmaps in full, so the sun
patches, shadows and bump relief are back; characters get the full light-probe lighting and precomputed shadowing.
The display gamma now runs before the upscale (-3.7 ms a frame) and the Mali driver's submission thread runs at a
higher priority (about -2 to -4 ms). A per-pass GPU profile puts the lighting pass's vertex shaders first (14.8 ms
of a 62.6 ms frame), and the handheld runs its GPU thermally capped at 600 MHz for most of a firefight. Firefights
measure 58-64 ms a frame, slower than the last entry's figure; the devlog explains what we know.

**2026-12-10: bloom every other frame, textures off the render thread, the Brutes no longer black.** The firefight
autopilot on The Covenant averages 48.5-50.2 ms a frame (about 20 fps), down from 54.7-56.4 ms the same day: the
bloom runs every other frame while the auto-exposure still runs every frame. Texture format conversion moved to a
background thread, which cuts the render-thread time lost to texture bursts by about 60%. Brute and Covenant armour
is lit from the level's light probes instead of a neutral ambient, so it is no longer black.

**2026-12-09 (evening): real firefights, fewer freezes, and a correction.** A test autopilot now plays The Covenant like
a player (fights the nearest enemy it can see, strafes, walks around rocks). Measured with it: 60-67 ms a frame in
firefights, 33-40 ms in calm stretches; the earlier "locked 30 fps" held only for walking. Shaders now compile in the
background, streamed memory no longer blocks the game for a render frame, and lightmaps are transcoded at half size:
no frame over 0.4 s in play except a checkpoint reload. The motion tracker's blips sit on the tracker again.

**2026-12-09: 360x360 locked 30 fps, exact 1:1 native 720x720 dynamic menus/pause screens, and Halo CE-style CPU particles on Mali-G31.**
- **Halo CE-style CPU particle simulator (`HALO3_PARTICLES=2`, zero compute shaders):** Replaces Xbox 360's massive 7,497-line `particle_update` and 1,722-line `particle_spawn` compute shaders with Cortex-A53 CPU simulation feeding Bungie's real sprite sheets into a 55-line GLES billboard vertex shader (`handheld_particle_vs_main`). Fixing a Mali-G31 `262,144`-byte `GL_MAX_TEXTURE_BUFFER_SIZE` limit (moving particle vertices out of the 17.5 MB upload ring into a dedicated per-frame `<= 256 KB` upload buffer with a 200-row / 3,200-slot pool cap) restored live Assault Rifle muzzle flashes, bullet impact sparks, gunsmoke, and man-cannon energy mist on real Mali-G31 hardware at locked 30 fps.
- **Exact 1:1 native `720x720` dynamic menus & pause screens (`HALO3_UI_RES_SCALE=menu`):** Benchmarking showed fixed 2× UI cost `+9 ms/frame` in 3D combat from 4× tone-mapping, while `360x360` (exact 2× integer scale to the 720×720 panel) ran locked 30 fps. Switching `_surface_display` dynamically to `2×` (`720x720`) whenever the Main Menu, Campaign/MP/Forge/Theater Lobby, or in-game Pause/Settings screen is open — and dropping to `1×` (`360x360`) in live 3D combat — gives console-sharp text everywhere AND locked **29.8–30.2 fps** in moving combat on Sierra 117 and Valhalla.
- **Campaign Lobby 4× repeat & metallic specular fix (`HALO3_GLSL_ROWS=2`):** Uploading `xe_c_ps[108]` (4-strip tile origin) and `xe_c_vs[4]` (camera view vector) for handheld lighting shaders completely eliminated the repeating helmet silhouette and horizontal strip seams in lobbies while restoring metallic specular & Fresnel rim sheen on weapons, armor, and vehicles.
- **Visual polish & RAM safety:** Upgraded water with dual-wave animated normals, scene refraction, Fresnel sky reflections, and sun sparkle; smoothed decorator/instance foliage fade to eliminate pop-in; and cut Menu → Campaign Lobby → Sierra 117 memory from `780 MB RSS / 39 MB free / 74 skipped shaders` to **`528 MB RSS / 374 MB free / 0 skipped shaders`**.

**2026-12-07 (evening): Live playtest fixes, native 1:1 square HUD/FOV, and bump-mapped L1-SH lighting.** First
interactive playtesting on the RG CubeXX surfaced an ARM64 ABI jump crash (`actor_moving.cpp`, `campaign_metagame.cpp`),
Anbernic H700 built-in gamepad mapping differences, horizontal Main Menu lines from integer `glViewport` rounding, flat
albedo-only lighting, and short Marine draw distance. Fixing all of them plus adding `HALO3_GLES_HANDHELD_BUMP=1`
(on-chip G-buffer normal `tf11` with zero-copy `a2b10g10r10_unorm` handoff, exact Halo 3 L1 SH directional lighting,
calibrated terrain bump relief, and real volumetric god-rays), native unstretched 1:1 HUD anchoring, diagonal FOV
compensation, `HALO3_ACTOR_SCALE`, and `HALO3_SHADOW_RES=512` brings **320x320 1:1 High-Fidelity** to **30.0 fps** on
Main Menu, Opening Cutscene, and The Covenant, and **29.2 fps** in Sierra 117 (**29.9 fps** at 360x360 1:1 Crisp).

**2026-12-07: 30 fps on both benchmarks, and headroom for 512x288.** A sequence of GPU shader passes (removing the
bloom-source PWL decode/encode passes, eye-distance fog, simplified water, early alpha discard on foliage, hardware sRGB
texture decoding across materials and post-processing, and backward-liveness varying trimming) cut the Mali-G31 from
~50 ms down to ~27 ms per frame — turning the port CPU-bound on the recording thread for the first time. Moving to the
CPU side (live GLSL UBO row scanning for both lighting and albedo passes, active-uniform/attribute introspection on
cached Mali program binaries, stream-shared VBOs, skipping unread depth copies, textured present, and 7 zero-extra-FBO
bloom handoffs respecting Mali's ~12-FBO queue limit) brought both maps to **30.0 fps** at 480x270, with enough GPU
headroom left to run **512x288** at **30.0 fps** in the jungle and **29.95 fps** in The Covenant.

**2026-12-06 (evening): 21 fps in the jungle, 18.6 in The Covenant; the water is back.** A Mali driver stall in the
bloom and exposure chain left the GPU idle 16% of every frame: copies inside a render pass now leave the pass's
framebuffer bound. Instanced trees and plants fade sooner, but never within 9 m of the camera. Fixed: draws after
such a copy landed in the wrong texture, which hid the water and broke the bloom blur.

**2026-12-06 (overnight): 18 fps in the jungle, 14.8 in The Covenant; the first-run corruption fixed.** The albedo
pass no longer writes the normals the simplified lighting never reads (-7 to -9%), and material shaders pass
half-precision interpolants. Measured: the CPU side already fits 30 fps, so the remaining gap is all GPU. Fixed: the
picture could be corrupted for a whole run after shaders compiled during play (garbage in new render targets fed
through the bloom and exposure chain).

**2026-12-05 (late night): 16 fps in the jungle with a simplified handheld lighting model.** The lighting pass's
material shaders are replaced by a small generated one: the albedo times the baked lightmap (or the light probe for
characters), with the game's fog. Same build, same spot: 83.2 → 61.1 ms. The Covenant: 74.8 ms (13.4 fps).

**2026-12-05 (night): The Covenant at 112 ms with a clean picture.** Its white boxes were half-precision overflow
in the bloom chain (fixed: half precision only in material shaders); half draw distance in this open map: -10%.

**2026-12-05 (evening): 11 fps in the jungle; The Covenant is the new benchmark (8.2 fps).** A CPU profile found
the renderer reading uncached GPU memory for every draw (fixed, -5%). Mali counters show the GPU busy 78% of the frame.
The Covenant's open battle surfaced the next walls: memory (1 GB shared with the GPU) and white water from
half-precision overflow. Both are being worked on.

**2026-12-05: 0.6 → 10.5 fps in one day of GPU work.** Highlights:

- The H700's GPU turned out to be a **single-core Mali-G31** (the driver reports one shader core), so every cycle
  counts.
- Vertex shaders specialised per vertex layout: about 3x cheaper vertex work.
- Half-precision (mediump) fragment math: +12% on the real hardware, with no visible artifacts.
- The Xbox 360's "zero times anything is zero" rule kept only where the picture needs it: +15%.
- A Mali driver stall found and avoided: copying into a texture the GPU is still reading made the CPU wait 5 ms per
  copy, 18 times a frame.
- Distant detail fades earlier (the game's own split-screen tuning): +17%, invisible at close range.

## Screenshots

Captured on the Anbernic RG CubeXX by the game itself (direct Mali-G31 frame dumps at the game's 360x360, shown at
2x) or from its screen. Known look issue: the first-person weapon is too dark outside The Covenant.

### Current build (2026-12-11)

| Sierra 117: Pelicans over the Marine outpost | Sierra 117: the Forerunner structures, mid-mission | The Covenant: a Chopper and plasma fire |
| --- | --- | --- |
| ![Halo 3 Sierra 117 on RG CubeXX at 360x360, Pelicans flying over the Marine outpost](docs/screenshots/jungle-pelicans-2026-12-11.png) | ![Halo 3 Sierra 117 on RG CubeXX at 360x360, the Forerunner structures mid-mission](docs/screenshots/jungle-forerunner-structures-2026-12-11.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, a Brute Chopper and blue plasma fire in a firefight](docs/screenshots/covenant-chopper-firefight-2026-12-11.png) |

| The Covenant: a plasma blast | The Covenant: Marines and Brutes | The Covenant, grabbed from the 720x720 screen |
| --- | --- | --- |
| ![Halo 3 The Covenant on RG CubeXX at 360x360, a plasma blast by a rock](docs/screenshots/covenant-plasma-blast-2026-12-11.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, Marines fighting Brutes](docs/screenshots/covenant-marines-brutes-2026-12-11.png) | ![Halo 3 The Covenant captured from the RG CubeXX's 720x720 screen](docs/screenshots/covenant-screen-grab-2026-12-11.png) |

| Valhalla: assault rifle fire, tracers and shell casings | Valhalla: the valley | Main menu at the screen's native 720x720 |
| --- | --- | --- |
| ![Halo 3 Valhalla on RG CubeXX at 360x360, assault rifle fire with tracers and shell casings](docs/screenshots/valhalla-rifle-fire-2026-12-11.png) | ![Halo 3 Valhalla on RG CubeXX at 360x360, the valley](docs/screenshots/valhalla-valley-2026-12-11.png) | ![Halo 3 main menu at native 720x720 on RG CubeXX](docs/screenshots/mainmenu-720x720-2026-12-11.png) |

### Earlier builds

| The Covenant, 2026-12-11 (morning): sun and shade from the decoded lightmaps | The stream at the start of The Covenant |
| --- | --- |
| ![Halo 3 The Covenant on RG CubeXX at 360x360 with sun and shadow from the decoded lightmaps](docs/screenshots/covenant-sun-and-shade-2026-12-11.png) | ![Halo 3 The Covenant on RG CubeXX at 360x360, the stream and pine trunks](docs/screenshots/covenant-stream-2026-12-11.png) |

| Native 720x720 Main Menu (2026-12-09) | Native 720x720 Campaign Lobby (2026-12-09) | Live 720x720 In-Game Pause Menu (2026-12-09) |
| --- | --- | --- |
| ![Halo 3 Main Menu running natively at exact 1:1 720x720 on Anbernic RG CubeXX](docs/screenshots/mainmenu-720x720-2026-12-09.png) | ![Halo 3 Campaign Lobby running natively at 720x720 on RG CubeXX with Master Chief and Arbiter](docs/screenshots/lobby-720x720-2026-12-09.png) | ![Halo 3 live mid-combat Pause Menu automatically scaled to native 720x720 on RG CubeXX](docs/screenshots/pause-720x720-2026-12-09.png) |

| Valhalla 360x360 (2026-12-09): CPU-simulated AR muzzle flash | Valhalla 360x360 (2026-12-09): bullet impact sparks, muzzle flash & energy mist | Sierra 117 360x360 (2026-12-09): bump maps & god-rays |
| --- | --- | --- |
| ![Halo 3 Valhalla on RG CubeXX Mali-G31 at 360x360 30 fps with live CPU-simulated Assault Rifle muzzle flash](docs/screenshots/valhalla-muzzle-flash-360x360-2026-12-09.png) | ![Halo 3 Valhalla on RG CubeXX Mali-G31 with live bullet impact sparks, muzzle flash, and man-cannon glow](docs/screenshots/valhalla-sparks-360x360-2026-12-09.png) | ![Halo 3 Sierra 117 jungle on RG CubeXX at 360x360 30 fps with bump-mapped lighting, specular AR, and volumetric god-rays](docs/screenshots/jungle-360x360-2026-12-09.png) |

| Sierra 117, 320x320 1:1 High-Fidelity (2026-12-07) | The Covenant, 320x320 1:1 High-Fidelity, 30.0 fps (2026-12-07) | Valhalla Valley & Forerunner Spire, 360x360, 30.0 fps (2026-12-09) |
| --- | --- | --- |
| ![Halo 3 Sierra 117 on RG CubeXX at 320x320 1:1 with bump-mapped L1-SH lighting and volumetric god-rays](docs/screenshots/jungle-320x320-bump-2026-12-07.png) | ![Halo 3 The Covenant on RG CubeXX at 320x320 1:1 with bump-mapped lighting and ocean water at 30 fps](docs/screenshots/covenant-320x320-bump-2026-12-07.png) | ![Halo 3 Valhalla valley and Forerunner Spire on RG CubeXX at 360x360 30 fps](docs/screenshots/valhalla-valley-360x360-2026-12-09.png) |

| Sierra 117 jungle, 512x288, 30.0 fps (2026-12-07) | The Covenant, opening battle, 512x288, 30.0 fps (2026-12-07) |
| --- | --- |
| ![Halo 3 Sierra 117 jungle running natively on an Anbernic RG CubeXX at 512x288, 30 fps](docs/screenshots/jungle-512x288-2026-12-07.png) | ![Halo 3 The Covenant running natively on an Anbernic RG CubeXX at 512x288, 30 fps](docs/screenshots/covenant-512x288-2026-12-07.png) |

| Sierra 117 jungle, original lighting, 12.0 fps | The same spot, handheld lighting, 16.4 fps |
| --- | --- |
| ![Halo 3 Sierra 117 jungle running natively on an Anbernic RG CubeXX (Allwinner H700, Mali-G31) at 480x270 with the original lighting](docs/screenshots/jungle-original-lighting-2026-12-05.png) | ![Halo 3 Sierra 117 jungle on the RG CubeXX with the simplified handheld lighting](docs/screenshots/jungle-handheld-lighting-2026-12-05.png) |

| The Covenant, opening battle, handheld lighting, 13.4 fps (2026-12-05) |
| --- |
| ![Halo 3 The Covenant running natively on an Anbernic RG CubeXX (Allwinner H700, Mali-G31) at 480x270](docs/screenshots/covenant-handheld-lighting-2026-12-05.png) |

| A bug found on the way: NaN garbage at the screen edges | The same view after the fix |
| --- | --- |
| ![Halo 3 on the Mali-G31: NaN pixels at the screen edges spread by the bloom chain](docs/screenshots/bug-nan-band-2026-12-05.png) | ![Halo 3 on the Mali-G31 after the NaN guard fix](docs/screenshots/jungle-nan-guard-2026-12-05.png) |

## Performance

Measured on the RG CubeXX at fixed spots in Sierra 117 (the jungle) and The Covenant (from 2026-12-05 evening), with
the firmware's frontend stopped and the CPU and GPU clocks pinned, as a game launcher does. Frame rates are averages over 10-frame windows
after warm-up. "Worst" is the slowest frame in the window.

| Date | Change | fps | Frame time (worst) |
| --- | --- | --- | --- |
| 2026-12-05 | First GLES renderer, PC settings | 0.6 | ~1.7 s |
| 2026-12-05 | Handheld detail tier, 480x270 | 1.2 | ~830 ms |
| 2026-12-05 | Leaner translated shaders | 2.3 | 440 ms |
| 2026-12-05 | Vertex shader specialisation | 4.8 | 210 ms |
| 2026-12-05 | Exposure readback without a stall, detail 0.5 | 5.8 | 172 ms (178) |
| 2026-12-05 | Resolve copies without a CPU stall | 6.4 | 157 ms (160) |
| 2026-12-05 | Half-precision fragment math | 7.2 | 139 ms (145) |
| 2026-12-05 | Xbox zero rule only in post-processing, NaN guard | 8.8 | 114 ms (118) |
| 2026-12-05 | Distant detail fades earlier (detail 0.25) | 10.5 | 95 ms (98) |
| 2026-12-05 | No uncached reads of GPU memory per draw | **11.0** | **91 ms (93)** |
| 2026-12-05 | The Covenant, opening battle (new benchmark) | 8.2 | 123 ms (126) |
| 2026-12-05 | The Covenant: half draw distance, bloom overflow fixed | 8.9 | 112 ms (116) |
| 2026-12-05 | Jungle: GPU front end on its own thread, detail 0.18 | 12.0 | 83 ms (86) |
| 2026-12-05 | Jungle: simplified handheld lighting | 16.4 | 61 ms (63) |
| 2026-12-05 | The Covenant: the same | 13.4 | 75 ms (78) |
| 2026-12-06 | Jungle: no normals in the albedo pass, half-precision interpolants | 18.1 | 55 ms (57) |
| 2026-12-06 | The Covenant: the same | 14.8 | 68 ms (70) |
| 2026-12-06 | Jungle: instance fades, bloom-chain copies without a driver stall | **21.1** | **47 ms (55)** |
| 2026-12-06 | The Covenant: the same | **18.6** | **54 ms (60)** |
| 2026-12-07 | Logical target image exchange, 8-bit sRGB targets, shared PWL bloom source | 23.1 / 20.3 | 43.2 / 49.2 ms |
| 2026-12-07 | Handheld shader opts (fog, water, early alpha, no transparent lights, no vfetch bounds) | 25.0 / 24.9 | 40.0 / 40.1 ms |
| 2026-12-07 | Hardware sRGB textures, software degamma stripped, albedo varying trimming | 27.8 / 27.6 | 36.0 / 36.2 ms |
| 2026-12-07 | Live GLSL UBO rows, program introspection, stream-shared VBOs, fast present | 30.0 / 29.9 | 33.3 / 33.4 ms |
| 2026-12-07 | Post/HUD degamma strip, Pass-1 live pruning, zero-extra-FBO bloom handoffs (480x270) | **30.0 / 30.0** | **33.3 / 33.2 ms** (worst p50 35.9 / 35.3) |
| 2026-12-07 | **512x288 (+14% pixels): Sierra 117 / The Covenant** | **30.0 / 29.95** | **33.3 / 33.4 ms** (worst p50 33.9 / 37.8) |
| 2026-12-09 | **360x360 1:1 Max-Fidelity + dynamic 720x720 menus + live CPU particles (moving & combat): Sierra 117 / Valhalla / The Covenant** | **30.0 / 30.0 / 26.2–28.8** | **33.3 / 33.2 / 33.5–34.1 ms** (p99 35.9–38.7 ms, 0 skipped) |

The first three rows were measured with a profiler that slowed the game somewhat. Where the frame goes now, and how
it is measured: [docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Supported devices

The port targets every handheld built on the Allwinner H700 (4x Cortex-A53, Mali-G31, 1 GB RAM):

| Device | Screen | Status |
| --- | --- | --- |
| Anbernic RG CubeXX | 720x720 | **Test device** |
| Anbernic RG35XX Plus, RG35XX H, RG35XX SP, RG35XX 2024 | 640x480 | Expected to work (same chip) |
| Anbernic RG40XX H, RG40XX V | 640x480 | Expected to work |
| Anbernic RG34XX, RG34XX SP | 720x480 | Expected to work |
| Anbernic RG28XX | 640x480 | Expected to work |

Firmware: tested on Knulli. The PortMaster package is meant for Knulli, muOS, ROCKNIX and other firmware that runs
PortMaster on these devices. Other Mali handhelds (RK3326, RK3566) may run it later; they are not a target yet.

## How it works

1. **The game:** [summers-aaron/halo-3](https://github.com/summers-aaron/halo-3) decompiles Halo 3 (Xbox 360) into
   C++ and runs it on PCs with Vulkan or Direct3D 12. This project builds it for 64-bit ARM Linux (glibc 2.31, so it
   runs on every H700 firmware) and fixes what x86 and Windows assumed (memory ordering, calling conventions, the
   low-4 GB allocator).
2. **The renderer:** the H700's Mali driver has no Vulkan, so the port adds a third rendering backend, OpenGL ES 3.2,
   behind the upstream renderer's backend interface. The game's Xbox 360 (Xenos) shaders are translated to GLSL ES at
   build time and compiled by the Mali driver on the handheld, with a program binary cache so it happens once.
3. **The tuning:** the Mali-G31 has a single shader core, so the work is in doing less: cheaper translated shaders,
   the game's own split-screen detail settings, a 480x270 internal resolution scaled to the screen, and avoiding
   the driver's CPU stalls.

More: [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) and the [Mali-G31 notes](docs/MALI-G31-NOTES.md).

## Roadmap

1. Performance, the main work now: cheaper lighting and foliage shaders, less driver work per draw, memory headroom
   for the heavier levels (target 33 ms per frame, the lows included).
2. More of the game checked: other levels, menus, cutscenes, audio, controls on the handheld.
3. A PortMaster-format zip and install guide (bring your own game files), as with the Halo CE port.
4. Testing on the other H700 devices and firmware.

Details: [docs/ROADMAP.md](docs/ROADMAP.md).

## FAQ

**Can the Anbernic RG35XX, RG40XX or RG CubeXX run Halo 3?**
Yes — the game runs natively on the RG CubeXX's H700 chip: about **30 fps** walking through Sierra 117 and Valhalla and 16-17 fps in firefights on The Covenant (being worked on), at **360x360** (exact 2× integer upscale to the 720×720 screen) with **exact 1:1 native 720×720** dynamic menus & pause screens, bump-mapped L1-SH + metallic specular lighting, animated refracted water, volumetric god-rays, and live CPU-simulated muzzle flashes & impact sparks (and **30 fps** in 16:9 widescreen at 480x270 / 512x288). It is in playtesting and PortMaster packaging next.

**Is this Xbox 360 emulation (Xenia)?**
No. Xenia needs a desktop GPU and an x86 PC. This is the decompiled game, compiled natively for ARM64.

**Is it on PortMaster?**
Not yet. It will ship as a PortMaster-format zip once it is playable, the way the Halo CE port does.

**Do I need the game?**
Yes. You will need your own copy of Halo 3 for the Xbox 360. This project contains no game data.

**Why is it slow?**
The H700's Mali-G31 has one shader core at 696 MHz, and Halo 3 was made for the Xbox 360's 240-GFLOP Xenos. Every
frame draws the world twice, once for the surfaces' colours and once for lighting, plus HDR post-processing. The
devlog follows the work of fitting that into 33 ms.

**What about Halo: Combat Evolved?**
It is already playable on these handhelds: [halo-ce-anbernic-rg35xx](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx).

**When will it be released?**
When it is playable. Follow the [devlog](docs/DEVLOG.md) or watch this repository for updates.

## Documentation

- [docs/DEVLOG.md](docs/DEVLOG.md): dated progress updates with numbers and screenshots.
- [docs/PERFORMANCE.md](docs/PERFORMANCE.md): how frames are measured, where the time goes.
- [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md): the port's architecture.
- [docs/MALI-G31-NOTES.md](docs/MALI-G31-NOTES.md): what the Mali-G31 and its driver do, measured.
- [docs/GLES-RENDERER.md](docs/GLES-RENDERER.md): the OpenGL ES 3.2 backend's design.
- [docs/ROADMAP.md](docs/ROADMAP.md): what comes next.
- [docs/LEGAL.md](docs/LEGAL.md): what is and is not in this repository.

## Legal notice

This is a fan project with no affiliation to Microsoft, Xbox Game Studios, Bungie, 343 Industries or Halo Studios.
Halo is a trademark of Microsoft. The repository contains no game data and no files derived from it. You need your
own legally obtained copy of the game. See [docs/LEGAL.md](docs/LEGAL.md).

## Credits

- Aaron Summers and contributors: the [Halo 3 decompilation](https://github.com/summers-aaron/halo-3) this port
  builds on.
- The Knulli, PortMaster, muOS and ROCKNIX communities, who keep these handhelds alive.
- Arm, for the Mali GPU Best Practices guide and the Mali Offline Compiler.
