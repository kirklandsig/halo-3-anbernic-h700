# Roadmap

Goal: Halo 3 playable on Allwinner H700 handhelds at 30 fps, the lows included, in a PortMaster-format zip.

## Done: performance, 1:1 native menus & CPU particles (0.6 fps → 30.0 fps)

- **360x360 1:1 Max-Fidelity + dynamic 720x720 menus (`HALO3_UI_RES_SCALE=menu`):** Sierra 117 deep jungle combat (**29.8–30.0 fps**) and Valhalla combat + river (**29.9–30.2 fps**) hold locked 30 FPS with bump maps, L1-SH + metallic specular/rim, animated refracted water, smooth foliage fade, volumetric god-rays, and Halo CE-style CPU particles (`HALO3_PARTICLES=2`, zero compute shaders, restoring live muzzle flashes, bullet impact sparks, and energy glows on Mali-G31).
- **16:9 Widescreen:** **30.0 fps** at 480x270 and **29.95–30.0 fps** at 512x288.

## Now: playtesting and polish on the handheld

- Interactive testing on the RG CubeXX: more campaign levels, cutscenes, audio, gamepad controls, and display scaling on 720x720 / 640x480 / 720x480 screens.
- Fold the adopted handheld tuning switches into config presets so players can switch seamlessly between 1:1 (720x720) and 4:3/16:9 presets.
- Continue tuning CPU particles (explosion plumes, contrails, plasma/needler variants) and shader pre-warming across all campaign maps.

## Release

- A PortMaster-format zip (bring your own game files) and an install guide, as with the
  [Halo CE port](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx).
- Testing on the other H700 devices and on muOS and ROCKNIX.
