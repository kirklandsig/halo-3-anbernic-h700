# CubeXX rendering experiment

These changes are for developers with a working ARM64 build. The regular build and menu settings remain unchanged. The [measurements](../docs/PERFORMANCE.md) cover the opening fight on The Covenant, with sound and normal simulation speed.

## Apply to a separate source tree

Use the revision in [UPSTREAM_COMMIT](../UPSTREAM_COMMIT). Start with a fresh checkout of the upstream project and apply this port’s normal scripts first. Run these commands from the H700 repository. Set `TREE` to that separate upstream checkout. The normal scripts regenerate files from Git, so keep hand edits elsewhere.

```sh
TREE=/path/to/separate/halo-3
test "$(git -C "$TREE" rev-parse HEAD)" = "$(cat UPSTREAM_COMMIT)" || exit 1
python3 tools/patch_arm64.py "$TREE"
python3 tools/patch_gles_shaders.py "$TREE"
git -C "$TREE" apply --check "$PWD/experiments/renderer.diff"
git -C "$TREE" apply "$PWD/experiments/renderer.diff"
```

Rebuild the program for the Cortex-A53 from the patched tree. The timing build used ThinLTO and profile-guided optimisation. No profile, program cache, game data or binary is included. The patch was verified by comparing the nine affected files in a clean checkout with those in the measurement build.

Use a separate launcher for the experiment. Source either [balanced.sh](balanced.sh) or [performance.sh](performance.sh) **after** the usual CubeXX graphics settings and **before** starting the patched executable. Retain the normal local paths for your game data, shader pack and device libraries. Each file only exports settings. Start a fresh launcher process to switch between them.

| Preset | HUD | 3D scene | Texture limit | Particle budget | Measured mean |
| --- | --- | --- | --- | ---: | ---: |
| Balanced | 360×360 | about 241×241 | automatic | 208 | 29.95 fps |
| Performance | 320×320 | 240×240 | 128 texels | 192 | 30.73 fps |

The two pairs of measurements used the same executable. The current patch adds a menu correction
after these tests. It fills the complete background when the loaded level is the main menu.
The active level keeps its configured scene scale. With the menu correction the Performance
setting averaged **30.15 fps** in the separate cx177 test, with a 20.73 fps low over 300 frames.

## What changes

- The renderer keeps 16-bit indices where possible, reuses matching shader constants and loads known programs ahead of use within a memory budget. It also shortens waits on idle worker threads.
- The CPU uses a completed one-pixel camera brightness reading on the next update, with the exposure that produced it. It falls back to the regular read on a new surface. Other texture reads keep their original behaviour.
- In Balanced the HUD remains at 360×360. The scene uses 67% of each axis, about 241×241, with the normal automatic texture limit. A fixed menu scale keeps the UI at the same size as the HUD.
- Ambient and vertical lightmap terms restore patches of sunlight and shade. This approximation omits bump lighting and some directional detail. A small fill light helps shaded materials. The weapon can still look very dark.
- Bloom refreshes every fourth frame, the two presets keep particle effects, and distant props, small parts, foliage and shadows have lower detail. The regular actor distance, field of view, water and audio remain active.
- The render cap is 36 fps so presentation can recover from late frames. The simulation still targets 30 ticks per second. Frame time varies, particularly during the first fight.

## Reading the results

[Balanced](windows.csv) and [Performance](performance.csv) contain the per-window timings for the two pairs and the separate cx177 check. Each row covers 60 frames, starting at frame 301. Divide the total number of frames by the total elapsed time to combine runs. The mean p99 across rows is a summary of those windows. It is different from a percentile calculated over every frame.

The [project notice](../NOTICE) and [upstream license](../UPSTREAM_LICENSE) apply to the source diff. Keep all generated game files local.
