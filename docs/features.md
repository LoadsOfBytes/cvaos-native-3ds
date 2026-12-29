# Features in Detail

## Second screen

The game runs on one screen, the other shows a panel. `OPTIONS -> SCREEN` swaps
them.

- **Castle map**, updated as you move.
- **Bestiary page** of the enemy you hit last (`SELECT` switches), as in the
  game's bestiary: a drop shows as `???` until you have found it, the soul is
  ticked once you own it. Before you have defeated the enemy the page is empty.
- **Warp room map**: opens on the panel, the game stays visible.
- **Title logo** outside the game.

Julius Mode has only the map (no bestiary in it), Boss Rush only the bestiary (no
map), Julius' Boss Rush neither: the logo.

## Picture size and filters

`OPTIONS` sets the size for each screen: `1:1` to `140%` or `FIT` (150 %) on the
top screen, `1:1` to `130%` or `FIT` (133 %) on the bottom one. The filter says
how the larger picture is drawn:

| Filter | |
| --- | --- |
| `SHARP` | doubled, then scaled smoothly: sharp pixels of even size |
| `PIXEL` | nearest pixel |
| `SMOOTH` | linear |
| `SCALE2X`, `XBR`, `MMPX` | redrawn at twice the size with smooth edges (New 3DS, not in 3D) |

3D has a filter of its own (the first three). `CONFIG -> FILTER` sets a button
that picks the next filter while playing.

## Stereoscopic 3D (New 3DS, experimental)

With the game on the top screen, the 3D slider gives the picture depth. Soma, the
floor he stands on, the HUD and what is drawn over him (water, mist) stay on the
screen; what the game draws behind them moves back.

How far back a background lies follows from how the game scrolls it: walls that
move with the camera are close, slower layers farther, a fixed sky farthest.
Skies in perspective and clouds in strips get a depth that changes line by line.
Where the game moves a layer by a script, the depth is only a guess and can be
wrong.

Menus, the map and the shop stay 2D.

## Buttons

`X`, `Y`, `ZL` and `ZR` can be set in `CONFIG` for the game's actions, for
`RED SOUL` (up + attack in one press) and for `FILTER`. They are stored in
`options.txt`, not in the save, which stays as the GBA game writes it.

## Skipping cutscenes

`START` skips a cutscene as soon as its text is shown. This is the game's own
skip, which the GBA version allows only in a file that has been cleared; here it
works from the start. The story goes on as if you had watched the scene, only
Soma stays where he stood. As on the GBA, the endings and the short entrances of
bosses cannot be skipped.

## Overlay stats

`OPTIONS -> OVERLAY STATS` shows over the panel, for the last second: frames per
second, missed frames, and the CPU, GPU and filter times in milliseconds (average
/ longest). A frame has 16.7 ms.

## Randomizer (alpha)

`RANDOMIZER` on the title screen, with an 8-letter seed: `A` edits it, `SELECT`
makes a new one, `START` or `Begin` goes on to Select Data.

- **Items and souls lying in rooms** are always shuffled (115 places).
- **The three souls for the good ending** are different in every seed (one red,
  one blue, one yellow). The three Ancient Books name them and who drops them.
- **Enemy drops and enemy souls** can be shuffled or left as they are. A common
  drop stays common and a rare one rare. Souls you need to get on are given by
  bosses or by enemies that drop them often.
- **Every seed can be finished** according to the logic: a way counts when the
  game's own code played it and the rules of another randomizer,
  [AoSRando](https://github.com/EliteSoba/AoSRando), have it too. No difficult
  tricks are needed.
- **A seed word belongs to the version of the rules:** seeds from v0.1.3 and older
  put the items elsewhere. Games started with them keep their items and have all
  warp rooms open.
- **The names `JULIUS`, `NOUSE` and `NOSOUL`** have no special effect in a
  randomizer game.
- `spoiler-<SEED>.txt` in `sdmc:/3ds/cvaos/` says where everything is.

Save slots with a randomizer game carry the `RANDO` tag.

## New 3DS and Old 3DS

One `.3dsx` runs on every model and finds out at start what the console can do.
An Old 3DS has no `SCALE2X`, `XBR`, `MMPX`, no 3D and no `ZL` / `ZR`.

## Files on the SD card

In `sdmc:/3ds/cvaos/`: `rom.gba` (yours), `cvaos.sav`, `options.txt`,
`spoiler-<SEED>.txt`, `log.txt`, `log-prev.txt`, `hang.txt`. The save, the
options and the spoiler log are written only when they change, in the background
and through a `.tmp` file, so that a power loss or a full card leaves the old or
the new file. A save from an emulator or a flash cart (32 or 64 KiB) works when
you copy it here as `cvaos.sav`.
