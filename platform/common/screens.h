/* Screen layout: the single GBA screen, or two screens like the 3DS
 * (top 400x240, bottom 320x240) with the game on one and a panel
 * (live map, bestiary, title logo) on the other. */
#ifndef CVAOS_SCREENS_H
#define CVAOS_SCREENS_H

#include <stdint.h>

#define GBA_W 240
#define GBA_H 160

/* Both screens in one canvas, top screen above the bottom one; the
 * bottom screen is centered horizontally (columns 40-359). */
#define SCREEN_TOP_W 400
#define SCREEN_BOTTOM_W 320
#define SCREEN_H 240
#define SCREENS_W SCREEN_TOP_W
#define SCREENS_H (2 * SCREEN_H)
#define SCREEN_BOTTOM_X ((SCREEN_TOP_W - SCREEN_BOTTOM_W) / 2)

struct ScreenLayout {
    int dual;           /* two screens instead of the GBA picture alone */
    int gameOnTop;      /* game on the top screen, panel on the bottom */
};

/* Colours (XRGB8888) of the dual layout: around the game picture, the
 * panel background, the frame around the panel picture. */
#define SCREENS_BG_COLOR 0xFF000000u
#define SCREENS_PANEL_COLOR 0xFF10101Cu
#define SCREENS_BORDER_COLOR 0xFF3A3A58u

/* Pictures a screen can show (each 240x160, centered). */
enum {
    SCREEN_PIC_NONE,
    SCREEN_PIC_CURRENT,     /* the frame just rendered (on the panel: 1:1) */
    SCREEN_PIC_PANEL,       /* the panel's own picture (panel.c: map, bestiary, logo) */
    SCREEN_PIC_KEPT         /* what the screen showed last, left as it is */
};

/* What one frame shows; Screens_Compose decides it, the CPU compositor
 * (gScreens) or a backend's own presentation (Platform_GpuPresent) draws
 * it. */
struct ScreenPlan {
    int game, panel;    /* SCREEN_PIC_* on the game screen and the panel */
    int panelPicture;   /* SCREEN_PIC_PANEL: which one (PANEL_*, panel.h) */
};

extern struct ScreenLayout gScreenLayout;
extern uint32_t gFramebuffer[GBA_W * GBA_H];     /* the GBA picture (gfx.c) */
extern uint32_t gScreens[SCREENS_W * SCREENS_H]; /* both screens (dual layout) */

void Screens_Init(void);
void Screens_Compose(void);
void Screens_ToggleDual(void);
void Screens_ToggleSwap(void);

#endif
