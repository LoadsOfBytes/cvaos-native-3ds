# cvaos-native-3ds – Castlevania: Aria of Sorrow for Nintendo 3DS (AI-assisted)

A native Nintendo 3DS port of *Castlevania: Aria of Sorrow* (GBA, USA), built on
the [cvaos decompilation](https://github.com/LoadsOfBytes/cvaos-decomp). The
game's own code runs directly on the 3DS, without a GBA emulator; only graphics,
sound, input and saves are replaced. You need your own copy of the game's ROM.

**Two screens, as in its DS sequel *Dawn of Sorrow*:** the game on one, the live
castle map or the bestiary page of the enemy you hit last on the other.

> **AI-assisted:** nearly all of the port's code was written by AI coding agents,
> directed and tested by a human maintainer, as was most of the decompilation.

<p align="center">
  <img src="docs/images/screenshot.png" width="400" alt="The game on the top screen at 150% with the SCALE2X filter, the castle map on the bottom screen">
</p>

## Download

[![Download cvaos.3dsx](https://img.shields.io/badge/Download-cvaos.3dsx-2ea44f?style=for-the-badge)](https://github.com/LoadsOfBytes/cvaos-native-3ds/releases/latest/download/cvaos.3dsx)

One file for every 3DS and 2DS model. This is an early version, see
[Status](#status). Older versions and what changed:
[all releases](https://github.com/LoadsOfBytes/cvaos-native-3ds/releases).

## How to install

You need a 3DS or 2DS with custom firmware
([guide](https://3ds.hacks.guide)) and the Homebrew Launcher, and your own copy
of the game: **the ROM is not included and cannot be provided.**

1. Download [`cvaos.3dsx`](https://github.com/LoadsOfBytes/cvaos-native-3ds/releases/latest/download/cvaos.3dsx)
   and copy it to the `3ds` folder on your SD card.
2. Create the folder `3ds/cvaos` and copy your **USA** ROM of the game into it,
   named `rom.gba`.
3. For sound you need the file `3ds/dspfirm.cdc`. If you followed the guide above,
   you probably have it already. If not, the game tells you when it starts, and you
   can make the file right there: hold `L + D-Pad Down` and press `SELECT`, choose
   *Miscellaneous options* and *Dump DSP firmware*, and go back with `B`. (Or run
   `DSP1.3dsx` from [DSP1](https://github.com/zoogie/DSP1/releases) once.)
4. Start *Castlevania: Aria of Sorrow* from the Homebrew Launcher.

The SD card then looks like this:

```
SD card
└── 3ds
    ├── cvaos.3dsx          the port
    ├── dspfirm.cdc         for sound
    └── cvaos
        └── rom.gba         your ROM (USA, 8 MiB)
```

The European and Japanese versions do not work. With a ROM hack or a damaged copy
you get a warning, and the game may not work properly. The right ROM has the SHA-1
`abd71fe01ebb201bcc133074db1dd8c5253776c7` (CRC32 `35536183`).

Your save (`cvaos.sav`) and the settings are in `3ds/cvaos` too. **To update**,
replace `cvaos.3dsx`; your save stays.

## Status

Version 0.1.4 ([changes](CHANGELOG.md))

| Part | State |
| --- | --- |
| Main game on a New 3DS | **Beta**: played from start to finish once; keep a copy of your save |
| Randomizer | **Alpha**: only a few seeds have been played |
| Stereoscopic 3D | **Experimental**: in some rooms the depth order is wrong |
| Old 3DS / 2DS | **Untested on hardware**: runs in an emulator; a frame may drop now and then when you change rooms or close the pause menu |

## Differences from the GBA game

| | GBA | This port |
| --- | --- | --- |
| Screens | one | two, in the style of *Dawn of Sorrow*: the second one shows a live castle map, the bestiary page of the enemy you hit last (`SELECT` switches) or the warp room map; `OPTIONS` swaps the two |
| Picture | 240 × 160 | scaling adjustable for each screen in the `OPTIONS` menu, from the original size to the full height of the screen, with the filters `SHARP`, `PIXEL` and `SMOOTH`; on a New 3DS also `SCALE2X`, `XBR` and `MMPX` |
| Stereoscopic 3D | – | New 3DS, experimental |
| Buttons | `A`, `B`, `L`, `R` | also `X`, `Y`, `ZL` and `ZR`, for any action, for `RED SOUL` (up + attack in one press) or for switching the filter; the Circle Pad moves Soma |
| Skipping cutscenes | only after you have cleared the game once | from the start, with `START` |
| Randomizer (alpha) | – | items, souls and enemy drops, with a seed and a spoiler log |
| Pause menu | `CONFIG` sets the buttons | a new `OPTIONS` page (scaling, filter, screens, stats); `CONFIG` adds `RED SOUL` and `FILTER` and offers the extra buttons |
| Glitch warps (leaving a room through a wall, `SLEEP` outside the map) | lead to another room or freeze the game | lead to the same rooms; where the GBA would freeze, you are put back where you entered the room |
| Soul trade | with a link cable | not supported, there is no connection to another console |

Everything else is meant to be as on the GBA: rooms, enemies, drop rates, physics,
music, and Julius Mode, Boss Rush and Hard Mode are unlocked the same way. Saves
work in both directions between the port and the GBA game.

[docs/features.md](docs/features.md) describes the new parts in detail,
[docs/performance.md](docs/performance.md) how the port reaches 60 fps.

## Controls

The buttons work as on the GBA, the Circle Pad as the D-pad.

| Buttons | Action |
| --- | --- |
| `SELECT` (while playing) | Switch the second screen between the map and the bestiary page |
| `START` (while a cutscene's text is shown) | Skip the cutscene |
| `A + B + START + SELECT` | Reset to the title screen, as on the GBA; unsaved progress is lost |
| `START + SELECT` (hold 1 s), or close it from the HOME menu | Quit; save in the game first |

## Settings

Both pages are in the pause menu. At first the game is on the top screen, as large
as fits (`FIT`), with the `SCALE2X` filter on a New 3DS (`SHARP` on an Old 3DS) and
the buttons of the GBA game.

| `OPTIONS` (new) | `CONFIG` (extended) |
| --- | --- |
| ![The OPTIONS page](docs/images/menu-options.png) | ![The CONFIG page](docs/images/menu-config.png) |

| `OPTIONS` | |
| --- | --- |
| `TOP SCALE`, `BOTTOM SCALE` | size of the game: from `1:1` to 140% or `FIT` (150%) on the top screen, to 130% or `FIT` (133%) on the bottom one |
| `2D FILTER`, `3D FILTER` | how the enlarged picture is drawn; a console without 3D has just `FILTER` |
| `SCREEN` | which screen the game is on; the map goes to the other one |
| `OVERLAY STATS` | frames per second, missed frames and times |

| `CONFIG` | |
| --- | --- |
| `ATTACK`, `JUMP`, `GUARDIAN`, `ABILITY` | as on the GBA, but `X`, `Y`, `ZL` and `ZR` can be chosen too |
| `RED SOUL` | new: a button that uses the red soul (up + attack) |
| `FILTER` | new: a button that picks the next filter while playing |

## Reporting a problem

Open an [issue](https://github.com/LoadsOfBytes/cvaos-native-3ds/issues/new/choose) and attach
these files from `3ds/cvaos` on the SD card. They help a lot:

- `log.txt`: the last session. It is written when you quit, so quit the game first.
- `log-prev.txt`: the session before that.
- `hang.txt`: only there after a freeze.

After a crash or a freeze, copy them before you start the game again. If you can
repeat the problem, turn on `OPTIONS -> OVERLAY STATS` first: the log is then
written all the time.

## Building

You need [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the 3DS
packages (`3ds-dev`), Python 3 and git, but no ROM.

```sh
git clone --recursive https://github.com/LoadsOfBytes/cvaos-native-3ds
cd cvaos-native-3ds
make -j8                # -> build/cvaos.3dsx
```

On Windows, use the devkitPro MSYS2 shell and `make -j8 PYTHON=py`.

| Path | Content |
| --- | --- |
| `decomp/` | the decompilation, a git submodule that is never edited |
| `tools/` | adapt its sources to the 3DS compiler, connect them to the ROM's data |
| `overrides.txt`, `replacements.txt` | functions the port replaces, small changes in the game's code |
| `romdata.txt` | tables read from the ROM instead of being compiled, so that glitch warps lead where they do on the GBA |
| `gba_symbols.txt` | names and addresses of the GBA build (no game data) |
| `platform/common/` | what does not depend on the 3DS: picture capture, sound engine, menus, second screen, randomizer |
| `platform/3ds/` | the 3DS: GPU renderer (`gpu_internal.h` lists its files), screens, sound, SD card (`host.h`) |

`Dev_*` and `#ifdef CVAOS_DEV` are hooks for development tools that are not part
of this repository; a normal build contains none of them.

## License

The port is under the MIT License (`LICENSE`); `decomp/` is a separate project
with its own license. MMPX follows the MIT-licensed reference code by Morgan
McGuire and Mara Gagiu (*"MMPX Style-Preserving Pixel Art Magnification"*, JCGT
2021), xBR is an algorithm by Hyllian, Scale2x by Andrea Mazzoleni. The
randomizer's logic uses the room rules of
[AoSRando](https://github.com/EliteSoba/AoSRando) by Elite Soba (MIT License, its
text is in `platform/common/rando_tables.c`).

*Castlevania* and *Aria of Sorrow* are trademarks of Konami. This project is not
affiliated with or endorsed by Konami.
