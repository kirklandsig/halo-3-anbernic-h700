# Roadmap

Goal: Halo 3 playable on Allwinner H700 handhelds at 30 fps, the lows included, in a PortMaster-format zip.

## Done: performance (0.6 fps → 30.0 fps)

- Both benchmarks (Sierra 117 jungle and The Covenant opening battle) now run at **30.0 fps** at 480x270 with ~17–19%
  GPU headroom, and **29.95–30.0 fps** at **512x288** (+14% sharper pixels) with 101–256 MB free RAM.

## Now: playtesting and polish on the handheld

- Interactive testing on the RG CubeXX: other campaign levels, menus, cutscenes, audio, gamepad controls, and display
  scaling on 720x720 / 640x480 / 720x480 screens.
- Fold the adopted handheld tuning switches into config presets so players can switch between 480x270 (max headroom)
  and 512x288 (sharper).
- Particles: their GPU update uses compute shaders that the Mali compiler cannot build yet (they are too large).
  They need smaller translated shaders.

## Release

- A PortMaster-format zip (bring your own game files) and an install guide, as with the
  [Halo CE port](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx).
- Testing on the other H700 devices and on muOS and ROCKNIX.
