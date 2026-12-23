/* The port's own settings (OPTIONS page of the pause menu, the extra
 * buttons of the CONFIG page): kept in a file of their own
 * (Platform_OptionsPath), not in the game's save, which stays as on the GBA.
 *
 * The buttons the GBA does not have (X, Y, ZL, ZR) reach the game as key
 * bits 10-13: it reads KEYINPUT ^ 0x3FF, so bits above the ten of the GBA
 * pass through to its held/new input, and an action bound to such a bit
 * (playerStatus.attackButton and the others) works as with any button. The
 * game's save gets GBA buttons only (Options_SaveBindingsBegin). */
#ifndef OPTIONS_H
#define OPTIONS_H

/* the size of the game picture, per screen (0 top, 1 bottom): an index
 * into Options_ScalePercent's list (1:1, 110 %, ... , then FIT, as big as
 * the screen allows: 150 % on the top screen, 133 % on the bottom one) */
#define SCALE_SCREENS 2
/* how an enlarged picture is drawn: sharp bilinear (whole-factor nearest,
 * then linear), nearest texels, linear; the picture doubled by a pixel-art
 * enlarger (filter2x.c), then linear - where the platform can afford it
 * (Platform_FilterAvailable; the 3DS: a New 3DS, else SHARP) */
enum { FILTER_SHARP, FILTER_PIXEL, FILTER_SMOOTH, FILTER_SCALE2X, FILTER_XBR, FILTER_MMPX, FILTER_COUNT };
#define FILTER_ENLARGER(f) ((f) >= FILTER_SCALE2X)     /* SCALE2X, XBR, MMPX: filter2x.c */
/* in 3D (3DS, Platform_Has3D) a filter of its own, of the first three: the
 * enlargers do not run there (each eye would need its own) */
#define FILTER_3D_COUNT 3
/* the buttons the GBA does not have, key bit 10 + n */
enum { EXTRA_X, EXTRA_Y, EXTRA_ZL, EXTRA_ZR, EXTRA_COUNT };
#define EXTRA_KEY(n) (1u << (10 + (n)))
#define EXTRA_KEYS 0x3C00u
/* the buttons of the CONFIG page: the game's four (sButtonConfigButtons),
 * then the extra ones */
#define CONFIG_BUTTONS (4 + EXTRA_COUNT)

struct PortOptions {
    int scale[SCALE_SCREENS];   /* per screen: index into Options_ScalePercent's list */
    int filter;                 /* FILTER_* */
    int filter3d;               /* FILTER_* (SHARP, PIXEL or SMOOTH) while the 3DS shows 3D */
    int gameOnTop;              /* the game on the top screen (two screens) */
    int bindExtra[4];           /* per action of playerStatus (attack, jump, ability, guardian): EXTRA_* or -1 */
    int redSoul;                /* the red soul button (up and attack while playing): CONFIG button or -1 */
    int switchFilter;           /* the button that picks the next filter while playing: CONFIG button or -1 */
    int overlay;                /* the stats over the panel (3DS: status.c) */
    int randoDrops;             /* a new randomizer game shuffles the enemy drops (rando_menu.c) */
    int randoSouls;             /* ... and the enemy souls */
};
extern struct PortOptions gOptions;

/* Read the file (missing: defaults) and apply; save after a change. */
void Options_Load(void);
void Options_Save(void);
/* Apply gOptions to the screen layout. */
void Options_Apply(void);
/* The extra buttons the platform has (EXTRA_COUNT, or 2 without ZL/ZR). */
int Options_ExtraButtons(void);
/* The key mask of CONFIG button b. */
unsigned Options_ButtonKey(int b);
/* "SHARP", ... of FILTER_* */
const char *Options_FilterName(int f);
/* The next (step 1) or previous (-1) filter the platform has: FILTER, or in3d
 * the one for 3D. */
void Options_StepFilter(int step, int in3d);
/* Every frame before the game reads its input: the actions bound to extra
 * buttons as gOptions says; returns the keys for the game (the red soul
 * button adds up and attack while playing, the filter button is taken out). */
unsigned Options_GameKeys(unsigned keys);
/* Around the game writing its save: GBA buttons only in it. */
void Options_SaveBindingsBegin(void);
void Options_SaveBindingsEnd(void);
/* The sizes a screen offers: their number, and the percentage of size i
 * (0: FIT). */
int Options_ScaleCount(int screen);
int Options_ScalePercent(int screen, int i);
/* The size of the game picture on a screen, as gOptions sets it. */
void Options_GameSize(int screen, int *w, int *h);

#endif
