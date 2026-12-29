# Changelog

Versions follow [semantic versioning](https://semver.org): before 1.0.0 the
second number grows with new features, the third with fixes. Saves stay
compatible with the GBA game in every version.

## 0.1.5 (2026-12-29)

- Randomizer: `JULIUS`, `NOUSE` and `NOSOUL` are ordinary names in a randomizer
  game. Julius finds no items, and without souls some seeds could not be
  finished. In a normal game the names work as before.

## 0.1.4 (2026-12-25)

- Randomizer: about a third of the seeds could probably not be finished. The
  logic took every warp room as open once you had reached one; the game opens
  only those you have visited. The rules are new, so the same seed word now puts
  the items elsewhere.
- Randomizer games already started keep their items, and all their warp rooms
  are open, so that they can be finished too.

## 0.1.3 (2026-12-25)

- Julius Mode shows only the map on the second screen and Boss Rush only the
  bestiary: the other page was always empty there.

## 0.1.2 (2026-12-23)

- The map on the second screen keeps your place while the pause menu or the shop
  is open (in large rooms it jumped to another part of the room).
- 3D: water, mist and other layers in front of Soma stay on the screen (they
  stood out by a pixel, which hurt the eyes).

## 0.1.1 (2026-12-23)

- A new installation starts with the game on the top screen and both sizes at
  `FIT` (before: the bottom screen, `1:1`), with the `SCALE2X` filter on a New 3DS
  and `SHARP` on an Old 3DS. Settings you have saved stay.

## 0.1.0 (2026-12-23)

First public version.

- The whole game, running natively on the 3DS.
- Second screen with the live castle map, the bestiary page of the enemy hit
  last and the warp room map.
- Picture scaling and filters, extra buttons, `RED SOUL` and `FILTER` buttons,
  overlay stats.
- Cutscenes can be skipped with `START` from the first game on.
- Randomizer (alpha), stereoscopic 3D (experimental, New 3DS).
