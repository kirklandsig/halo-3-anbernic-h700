# Roadmap

Goal: Halo 3 playable on Allwinner H700 handhelds at 30 fps, the lows included, in a PortMaster-format zip.

## Now: performance (10.5 fps → 30 fps)

- The lighting pass (46% of GPU time) and the albedo pass (30%): cheaper material, terrain and foliage shaders,
  possibly hand-written replacements for the most expensive ones.
- Foliage: about 200 draws a frame. Cheaper shaders, fewer distant plants.
- The CPU: the render thread needs ~66 ms per frame even with the GPU idle. Driver calls per draw and the game's own
  submission both need to shrink.
- Frame pacing and the lows: measured while walking and fighting, not only at one spot.
- A sharpening upscale (in the style of AMD FSR 1), if a lower internal resolution becomes necessary.

## Then: the rest of the game on the handheld

- Other campaign levels, menus, cutscenes.
- Particles: their GPU update uses compute shaders that the Mali compiler cannot build yet (they are too large).
  They need smaller translated shaders.
- Audio, controls and the 720x720 / 640x480 / 720x480 screens.

## Release

- A PortMaster-format zip (bring your own game files) and an install guide, as with the
  [Halo CE port](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx).
- Testing on the other H700 devices and on muOS and ROCKNIX.
