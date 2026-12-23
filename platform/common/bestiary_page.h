/* The panel's bestiary page of an enemy (bestiary_page.c). */
#ifndef CVAOS_BESTIARY_PAGE_H
#define CVAOS_BESTIARY_PAGE_H

#include <stdint.h>

#define BESTIARY_ENEMIES 0x70   /* entries of the bestiary list */

/* Starts the page of enemy (-1: the empty page, the frame and its labels
 * alone) into out (240x160 BGR555); a page under way is dropped. */
void BestiaryPage_Start(int enemy, uint16_t *out);

/* Works in small steps until the deadline (Platform_Ticks; timed = 0: no
 * limit); returns 1 when the page has just been finished. */
int BestiaryPage_Step(int timed, uint64_t deadline);

int BestiaryPage_Busy(void);

/* The enemies' pictures (bestiary_sprites.c). */
struct PreviewMatrix {
    int16_t pa, pb, pc, pd;
    int16_t doubled;
};

struct PreviewSprite {
    int16_t x, y;
    uint8_t w, h;               /* tiles */
    uint8_t col, row;           /* the first tile in the graphics */
    uint8_t gfx, pal;           /* of the enemy's */
    uint8_t flip;               /* 1 horizontal, 2 vertical */
    uint8_t matrix;             /* gPreviewMatrices + 1, 0 none */
};

struct Preview {
    uint16_t first, count;      /* in gPreviewSprites */
    uint32_t gfx[2], pal[2];    /* ROM addresses */
};

extern const struct PreviewMatrix gPreviewMatrices[];
extern const struct PreviewSprite gPreviewSprites[];
extern const struct Preview gPreviews[BESTIARY_ENEMIES];

#endif
