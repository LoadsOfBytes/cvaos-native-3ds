/* The panel screen's own pictures in the dual layout (panel.c): the live
 * castle map, the bestiary page of the enemy hit last, and the title logo
 * outside the game. */
#ifndef CVAOS_PANEL_H
#define CVAOS_PANEL_H

#include <stdint.h>

/* The panel's pictures: during play the map or the bestiary (SELECT
 * switches between them), outside the game the title logo. Each is kept
 * by itself, so switching draws nothing again. */
enum { PANEL_MAP, PANEL_BESTIARY, PANEL_LOGO, PANEL_PICTURES };

/* The pictures: 240x160 GBA colours (BGR555), drawn by Panel_Update. */
extern uint16_t gPanelPictures[PANEL_PICTURES][240 * 160];

/* Brings the pictures up to date for this frame; returns the one the
 * panel shows (PANEL_*), -1 when it shows nothing. */
int Panel_Update(void);

/* Whether the game's own picture belongs on the panel now, the game screen
 * keeping its last one: the warp room's choice of destination (in-game
 * sub-mode 7, a map of the castle). */
int Panel_ShowsGame(void);

/* Whether the game screen shows the castle being played (in-game play, room
 * transitions, the fade in, the player's death) rather than a menu (title
 * and file screens, pause menu and its pages, map screen, warp room's map,
 * shop, game over, credits). The 3DS draws stereoscopic 3D only then. */
int Panel_InGameplay(void);

/* The room's scroll setup of BG layer bg (gEwramData->bgInfo[bg], set from
 * the room's layer table and applied each frame by Bg_UpdateScrollModes):
 * its scroll mode and map size in pixels. Returns 0 outside the game (the
 * values are then not set). The 3DS stereo depth reads the parallax from it. */
int Panel_BgScroll(int bg, int *mode, int *w, int *h);

/* Changes of picture pic since the previous call: the bounding box
 * [x0, x1) x [y0, y1); returns 0 when nothing changed. */
int Panel_TakeChanges(int pic, int *x0, int *y0, int *x1, int *y1);

/* The keys the game gets (GBA bits, active high) from the live keys: during
 * play in the dual layout SELECT switches the panel instead of opening the
 * game's map screen, but for the game's reset (A + B + START + SELECT). */
unsigned Panel_FilterKeys(unsigned keys);

/* The game was reset: the panel as at the start (map, no enemy hit). */
void Panel_Reset(void);

/* Work of the panel in the CPU's idle time at the end of a frame, after
 * it was presented, until deadline (Platform_Ticks; timed = 0: no limit). */
void Panel_Idle(int timed, uint64_t deadline);

/* The game resolved a hit on an enemy (Hit_ResolveDamage, replacements.txt). */
void Platform_EnemyHit(int enemyId);

#endif
