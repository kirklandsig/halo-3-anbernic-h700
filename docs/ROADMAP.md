# Roadmap

The goal is a PortMaster package for Allwinner H700 handhelds that sustains 30 fps through fights.

## Combat performance

The [experimental renderer](../experiments/) averaged 29.95 fps in two fights at reduced
scene resolution with a 360×360 HUD. Sustained performance is still the goal. The slowest
300 frames averaged 22.61 fps. The next checks are the first-fight stall, weapon lighting in
shadow and readability in other levels.

The [CubeXX tests](PERFORMANCE.md) put full-scene firefights on The Covenant at about 18–21 fps.
In one run of the corrected build, four of 48 windows reported 30.0 fps. The rest fell short.
The next priorities are reducing the cost of submitting geometry and switching render targets, and
finding the cause of long stalls during fights.

## Display and particles

The CubeXX preset renders gameplay at 360×360 and menus at 720×720. CPU particle simulation
restored muzzle flashes, sparks and energy glows. Earlier 360×360 and widescreen walking tests
reached about 30 fps. We track those separately from combat.

## Playtesting on the handheld

- Interactive testing on the RG CubeXX: more campaign levels, cutscenes, audio, gamepad controls, and display scaling on 720x720 / 640x480 / 720x480 screens.
- Fold the adopted handheld tuning switches into config presets so players can switch seamlessly between 1:1 (720x720) and 4:3/16:9 presets.
- Continue tuning CPU particles (explosion plumes, contrails, plasma/needler variants) and shader pre-warming across all campaign maps.

## Release

- A PortMaster-format zip (bring your own game files) and an install guide, as with the
  [Halo CE port](https://github.com/kirklandsig/halo-ce-anbernic-rg35xx).
- Testing on the other H700 devices and on muOS and ROCKNIX.
