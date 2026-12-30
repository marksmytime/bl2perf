# bl2perf

An unofficial plugin that makes **Borderlands 2 on the PS Vita** run faster.

| Average FPS (lowest 5-second average) | Thousand Cuts, fight | Sanctuary, walking |
|---|---|---|
| Game as it is | 20.6 (16.8) | 19.2 (14.7) |
| Overclock and 720x408 | 26.8 (22.1) | 20.3 (17.1) |
| **The same with bl2perf** | **36.6 (28.9)** | **33.6 (28.6)** |

A tour through all areas with bl2perf averaged 39.3 FPS. Measured on one PS Vita, one run each.

## You need

- Borderlands 2, US version PCSE00383 with update 1.09
- [VitaGrafix](https://github.com/Electry/VitaGrafix) with its [patch list](https://github.com/Electry/VitaGrafixPatchlist), set to 720x408
- [PSVshell](https://github.com/Electry/PSVshell) or [PSVshell Plus](https://github.com/GrapheneCt/PSVshellPlus), set to 500/222/222/166

The easiest way to get these plugins is [AutoPlugin II](https://github.com/ONElua/AutoPlugin2).

## Install

1. Download **bl2perf-0.9.0-beta1.zip** from [Releases](https://github.com/marksmytime/bl2perf/releases) and copy `bl2perf.suprx` to `ur0:tai/`
2. Add these two lines at the end of `ur0:tai/config.txt` (if there is a `ux0:tai/config.txt`, your Vita uses that one instead):

   ```
   *PCSE00383
   ur0:tai/bl2perf.suprx
   ```

3. In VitaGrafix, set Borderlands 2 to 720x408
4. Restart the Vita
5. In the game, set the clocks to 500/222/222/166 with PSVshell and save them for this game

To remove it, take the two lines out again and restart.

## Good to know

- It is not a locked 30: big fights and busy places can still drop under it.
- Some effects are off, and grass and distant objects end a little closer.
- You may sometimes see a horizontal line through the picture when turning.
- Co-op and the European version are not tested.

## Source code

This was an experiment, and I am not working on it any more. The source code is here for anyone who wants to use it or continue it. How to build it: [BUILDING.txt](BUILDING.txt).

Licence: [MIT](LICENSE.txt). Two shaders come from [libvita2d](https://github.com/xerpi/libvita2d) ([licence](libvita2d-LICENSE.txt)).

Thanks to yifanlu and others for taiHEN, the VitaSDK team, Electry, GrapheneCt and xerpi.
