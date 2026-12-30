# bl2perf

A plugin that makes **Borderlands 2 on the PS Vita** run faster. Unofficial fan work, not connected to the makers of the game. It contains no game files.

| Average FPS (lowest 5-second average) | Thousand Cuts, fight | Sanctuary, walking |
|---|---|---|
| Game as it is | 20.6 (16.8) | 19.2 (14.7) |
| With overclock and 720x408, no bl2perf | 26.8 (22.1) | 20.3 (17.1) |
| **The same with bl2perf** | **36.6 (28.9)** | **33.6 (28.6)** |

One run each on one PS Vita, same route, December 2026. It is not a locked 30.

A tour through all areas with some fights (12 minutes of play without loading) averaged 39.3 FPS with bl2perf. Of 117 six-second averages, 91 were at 35 or more and 15 were under 30, the lowest 21.6. One area stayed at 26-30 for a minute.

## You need

- A hacked PS Vita with taiHEN
- Borderlands 2, US version **PCSE00383** with update **1.09** (Europe, PCSF00570 or PCSF00576 with 1.07: may work, not tested; with any other version the plugin does nothing)
- [VitaGrafix](https://github.com/Electry/VitaGrafix) with its [patch list](https://github.com/Electry/VitaGrafixPatchlist), set to 720x408 for this game
- [PSVshell](https://github.com/Electry/PSVshell) or [PSVshell Plus](https://github.com/GrapheneCt/PSVshellPlus), for the clocks

The easiest way to get these plugins is [AutoPlugin II](https://github.com/ONElua/AutoPlugin2). They are other people's projects: for help with them please use their pages.

## Install

Download the zip from **Releases** and follow the README.txt in it. Make a copy of your saves first.

## Good to know

- Overclocking to 500 MHz is more than the Vita's normal maximum: more heat, shorter battery life, at your own risk.
- Some effects are off (light shafts, lens flares, FXAA), and grass and distant objects end a little closer.
- You may sometimes see a horizontal line through the picture when turning.
- Co-op has not been tested. The longest sessions tested were about 30 minutes each, without a crash.

## Source code

What is where and how to build it: [BUILDING.txt](BUILDING.txt).

This was an experiment, and I am not working on it any more. The source code is here for anyone who wants to use it or continue it.

Licence: [MIT](LICENSE.txt). Two shaders come from [libvita2d](https://github.com/xerpi/libvita2d) ([licence](libvita2d-LICENSE.txt)).

Thanks to yifanlu and others for taiHEN, the VitaSDK team, Electry, GrapheneCt and xerpi.
