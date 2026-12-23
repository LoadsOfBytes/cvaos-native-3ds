/* The panel's bestiary page: the detail page of the game's bestiary
 * (menu/bestiary.c) drawn again into a picture of the panel's own, from
 * the graphics, palettes, fonts and tables in the ROM. Of the game's state
 * only what the page shows is read (drops found, souls owned); nothing of
 * it is written, no code of the game's menu runs.
 *
 * The picture of the enemy comes from a table (bestiary_sprites.c): in the
 * game the enemy's own creation code makes it.
 *
 * The work is cut into small steps (a few KB decompressed, a sprite, eight
 * lines, a text) which the caller fits into its idle time. */
#include <stddef.h>
#include <string.h>
#include "platform.h"
#include "bestiary_page.h"
#include "gba.h"
#include "structs/ewram.h"
#include "structs/entity_template.h"
#include "data/engine_data.h"
#include "data/graphics.h"
#include "data/menu_data.h"

/* game functions that only read the state */
u8 SoulInventory_GetSoulTotal(s32 soulType, s32 soulIndex);
u32 Text_GetLocalizedEntry(s32 index);
const struct EntityTemplate *Rando_Enemy(s32 id);  /* the seed's drops and souls */
extern const u16 sEnemyNameTextIds[];

#define W 240
#define H 160
#define CLEAR 0x8000            /* a pixel of the frame that shows what is behind it */
#define RESOURCE_BYTES (4 + 0x2000)
#define LZ_STEP 1024            /* bytes decompressed in a step */

#define TEXT_NOTHING 0x34F      /* "nothing": the enemy has no such drop */
#define TEXT_UNKNOWN 10         /* the drop is not found yet */
#define TEXT_DESCRIPTION 0x71   /* from the enemy's name to its description */
#define TEXT_NEWLINE 6

static uint8_t sWindowGfx[RESOURCE_BYTES];      /* the page's digits, icons and marks (BG0) */
static uint8_t sGfx[2][RESOURCE_BYTES];         /* the enemy's; the frame's tiles and map before */
static uint16_t sFrame[H][W];                   /* the frame with its labels (BG1) */
static int sFrameLanguage = -1;                 /* sFrame and sWindowGfx are made, for this language */

/* the steps, in order; each is repeated until it is done */
enum { STEP_WINDOW, STEP_FRAME_GFX, STEP_FRAME_MAP, STEP_FRAME, STEP_GFX0, STEP_GFX1, STEP_BACKGROUND, STEP_SPRITES,
       STEP_OVERLAY, STEP_VALUES, STEP_DROPS, STEP_NAME, STEP_DESCRIPTION, STEP_DONE };
static int sStep = STEP_DONE, sPart;            /* how far within the step */
static int sEnemy;
static uint16_t *sOut;
static const uint8_t *sTiles[2];                /* the enemy's tiles */
static uint64_t sLongest;                       /* the longest step seen, ticks */
static uint64_t sWork;                          /* this page's work, ticks (for the log) */
static int sSlots;                              /* and in how many calls */

/* ---- graphics resources ----
 * A 4-byte header, then the tiles (type 0) or the address of LZ77 data
 * that unpacks to the header and the tiles (type 1). */

static const uint8_t *sLzIn;
static uint8_t *sLzOut, *sLzEnd;

static void LzStart(const uint8_t *in, uint8_t *out)
{
    uint32_t size = in[1] | in[2] << 8 | in[3] << 16;

    sLzIn = in + 4;
    sLzOut = out;
    sLzEnd = out + (size < RESOURCE_BYTES ? size : RESOURCE_BYTES);
}

/* Decompresses about LZ_STEP bytes; returns 1 at the end. */
static int LzRun(void)
{
    uint8_t *stop = sLzEnd - sLzOut > LZ_STEP ? sLzOut + LZ_STEP : sLzEnd;

    while (sLzOut < stop) {
        unsigned flags = *sLzIn++, bit;
        for (bit = 0x80; bit && sLzOut < sLzEnd; bit >>= 1) {
            if (flags & bit) {
                unsigned n = (sLzIn[0] >> 4) + 3;
                const uint8_t *from = sLzOut - ((sLzIn[0] & 15) << 8 | sLzIn[1]) - 1;
                sLzIn += 2;
                while (n-- && sLzOut < sLzEnd)
                    *sLzOut++ = *from++;
            } else {
                *sLzOut++ = *sLzIn++;
            }
        }
    }
    return sLzOut == sLzEnd;
}

/* One step of making a resource's tiles ready in buf (part 0: the first). */
static int LoadTiles(const uint8_t *resource, uint8_t *buf, const uint8_t **tiles)
{
    if (resource[0] == 0) {
        *tiles = resource + 4;
        return 1;
    }
    *tiles = buf + 4;
    if (!sPart)
        LzStart(*(const uint8_t *const *)(resource + 4), buf);
    return LzRun();
}

/* ---- the frame (BG1) ---- */

static const uint16_t *BgPalette(int n)
{
    return (const uint16_t *)((n == 13 ? sSaveSelectBgPalette : sBestiaryMenuBgPalette) + 4) + n * 16;
}

static uint16_t FrameEntry(const uint16_t *tiles, int tx, int ty)
{
    /* BgMap_GetTileEntry: blocks of 4x4 tiles, flipped as a whole */
    int block = sBestiaryDetailBgMap.blockMap[(tx >> 2) + (ty >> 2) * 8 * sBestiaryDetailBgMap.widthCells];
    int x = tx & 3, y = ty & 3;

    if (!(block & 0x3FFF))
        return 0;
    if (block & 0x4000)
        x = 3 - x;
    if (block & 0x8000)
        y = 3 - y;
    return (uint16_t)(tiles[((block & 0x3FFF) - 1) * 16 + y * 4 + x] ^ (block & 0xC000) >> 4);
}

static void DrawFrameRow(const uint8_t *gfx, const uint16_t *map, int ty)
{
    int tx, x, y;

    for (tx = 0; tx < W / 8; tx++) {
        unsigned e = FrameEntry(map, tx, ty);
        const uint8_t *tile = gfx + (e & 0x3FF) * 32;
        const uint16_t *pal = BgPalette(e >> 12);

        for (y = 0; y < 8; y++) {
            const uint8_t *row = tile + (e & 0x800 ? 7 - y : y) * 4;
            for (x = 0; x < 8; x++) {
                int sx = e & 0x400 ? 7 - x : x, c = row[sx >> 1] >> (sx & 1) * 4 & 15;
                sFrame[ty * 8 + y][tx * 8 + x] = c ? pal[c] & 0x7FFF : CLEAR;
            }
        }
    }
}

/* ---- the enemy (sprites) ---- */

static void DrawSprite(const struct PreviewSprite *s, const uint8_t *gfx, const uint16_t *pal)
{
    int w = s->w * 8, h = s->h * 8, areaW = w, areaH = h, x, y;
    const struct PreviewMatrix *m = s->matrix ? &gPreviewMatrices[s->matrix - 1] : NULL;

    if (m && m->doubled)
        areaW *= 2, areaH *= 2;
    gfx += (s->row * 16 + s->col) * 32;
    for (y = s->y < 0 ? -s->y : 0; y < areaH && s->y + y < H; y++) {
        uint16_t *out = sOut + (s->y + y) * W + s->x;
        for (x = s->x < 0 ? -s->x : 0; x < areaW && s->x + x < W; x++) {
            int u, v, c;
            if (m) {
                int dx = x - areaW / 2, dy = y - areaH / 2;
                u = ((m->pa * dx + m->pb * dy) >> 8) + w / 2;
                v = ((m->pc * dx + m->pd * dy) >> 8) + h / 2;
                if (u < 0 || v < 0 || u >= w || v >= h)
                    continue;
            } else {
                u = s->flip & 1 ? w - 1 - x : x;
                v = s->flip & 2 ? h - 1 - y : y;
            }
            c = gfx[(v >> 3) * 0x200 + (u >> 3) * 32 + (v & 7) * 4 + (u >> 1 & 3)] >> (u & 1) * 4 & 15;
            if (c)
                out[x] = pal[c] & 0x7FFF;
        }
    }
}

/* ---- the entry (BG0) ----
 * Tiles of the window graphics put at tile positions of the page, as
 * HudMap_WriteTilesWide and HudMap_PrintNumber write them into its map;
 * entry: the map entry (palette << 12 | 0x300 + tile). */

static void PutTiles(int tx, int ty, unsigned entry, int count)
{
    const uint16_t *pal = BgPalette(entry >> 12);

    for (; count > 0; count--, tx++, entry++) {
        const uint8_t *tile = sWindowGfx + 4 + (entry & 0xFF) * 32;
        uint16_t *out = sOut + ty * 8 * W + tx * 8;
        int x, y;
        for (y = 0; y < 8; y++, out += W)
            for (x = 0; x < 8; x++) {
                int c = tile[y * 4 + (x >> 1)] >> (x & 1) * 4 & 15;
                if (c)
                    out[x] = pal[c] & 0x7FFF;
            }
    }
}

/* value ending at (tx, ty), at least digits places (zeros or nothing) */
static void PutNumber(int tx, int ty, unsigned value, int digits)
{
    do {
        PutTiles(tx--, ty, 0x1300 + value % 10, 1);
        value /= 10;
        digits--;
    } while (value || digits > 0);
}

/* The attribute icons of mask from (0x15, ty), five in a row. */
static void PutIcons(int ty, unsigned mask)
{
    int i, n = 0;

    for (i = 0; i <= 8; i++)
        if (mask >> i & 1) {
            const struct BestiaryAttributeIcon *icon = &sBestiaryAttributeIcons[i];
            PutTiles(0x15 + n % 5, ty + n / 5, 0xD300 + icon->tileColumn + icon->tileRow * 16, 1);
            n++;
        }
}

/* The page's text is in colour 1 of palette 1. A line ends at the first
 * control byte; returns where it stands. */
static const uint8_t *PutLine(const uint8_t *text, int x, int y, int right, int large)
{
    uint16_t colour = BgPalette(1)[1] & 0x7FFF;

    for (; *text & 0xE0; text++) {
        int ch = *text - 0x20, i, j;
        const uint8_t *glyph = large ? sText12Font[ch] : sText8Font[ch];
        int skip = large ? sText12GlyphMetrics[ch].sourceBitSkip : sText8GlyphMetrics[ch].sourceBitSkip;
        int width = large ? sText12GlyphMetrics[ch].width : sText8GlyphMetrics[ch].width;

        for (j = 0; j < (large ? 12 : 8); j++)
            for (i = 0; i < width && skip + i < 8; i++)
                if (glyph[j] << (skip + i) & 0x80 && x + i < right)
                    sOut[(y + j) * W + x + i] = colour;
        x += width;
    }
    return text;
}

static const uint8_t *Text(int id)
{
    return (const uint8_t *)(uintptr_t)Text_GetLocalizedEntry(id) + 2;
}

static int SoulOwned(const struct EntityTemplate *e)
{
    return e->soulIndex && SoulInventory_GetSoulTotal(e->soulType, e->soulIndex - 1);
}

/* BestiaryMenu_DrawEntry */
static void DrawValues(void)
{
    const struct EntityTemplate *e = Rando_Enemy(sEnemy);

    PutNumber(8, 1, sEnemy + 1, 2);
    PutNumber(0x14, 2, e->hp, 1);
    PutNumber(0x1B, 0xB, e->exp, 1);
    PutIcons(4, e->flags_1C);
    PutIcons(6, e->resist);
    if (e->soulType == 0 && e->soulIndex == 0) {
        PutTiles(0x19, 1, 0x399, 2);    /* no soul */
        PutTiles(0x19, 2, 0x3A9, 2);
    } else if (SoulOwned(e)) {
        PutTiles(0x18, 1, 0x3B8, 3);
        PutTiles(0x18, 2, 0x3C8, 3);
        PutTiles(0x1C, 0x10, 0x134E, 1);
    }
}

/* BestiaryMenu_PrintDrops */
static void DrawDrops(void)
{
    const struct PlayerStatus *ps = &gEwramData->playerStatus;
    const struct EntityTemplate *e = Rando_Enemy(sEnemy);
    int i;

    for (i = 0; i < 2; i++) {
        int item = i ? e->dropItem1 : e->dropItem0;
        int found = ps->enemyDropFlags[i][sEnemy >> 5] >> (sEnemy & 31) & 1;
        PutLine(Text(!item ? TEXT_NOTHING : found ? sItemNameTextIds[item - 1] : TEXT_UNKNOWN), 0x12 * 8,
                (8 + i) * 8, 0x1C * 8, 0);
    }
}

/* BestiaryMenu_DrawDetailTitle: centred */
static void DrawName(void)
{
    const uint8_t *text = Text(sEnemyNameTextIds[sEnemy]), *c;
    int width = 0;

    for (c = text; *c & 0xE0; c++)
        width += sText8GlyphMetrics[*c - 0x20].width - sText8GlyphMetrics[*c - 0x20].sourceBitSkip;
    PutLine(text, 0xB0 - width / 2 - 0x80 + 2 * 8, 0xC * 8, 0xE * 8, 0);
}

/* BestiaryMenu_DrawDescription: two lines, a line a step */
static int DrawDescription(void)
{
    const uint8_t *text = Text(sEnemyNameTextIds[sEnemy] + TEXT_DESCRIPTION);
    int line;

    for (line = 0; line < sPart; line++) {
        while (*text & 0xE0)
            text++;
        if (*text++ != TEXT_NEWLINE)
            return 1;
    }
    PutLine(text, 3 * 8, 0xE * 8 + line * 12, 0x1C * 8, 1);
    return line == 1;
}

/* ---- the steps ---- */

/* A piece of the current step; returns 1 when the step is done. */
static int Work(void)
{
    static const uint8_t *frameTiles;
    static const uint8_t *frameMap;
    const struct Preview *p = sEnemy >= 0 ? &gPreviews[sEnemy] : NULL;
    const uint8_t *tiles;
    int language = gEwramData->gameState.language, x, y;

    switch (sStep) {
    case STEP_WINDOW:
        return LoadTiles(language == 2 ? sLocalizedWindowGfxLanguage2 : language == 3 ? sLocalizedWindowGfxLanguage3
                                                                                      : sLocalizedWindowGfx,
                         sWindowGfx, &tiles);
    case STEP_FRAME_GFX:
        return LoadTiles(language == 2 ? sBestiaryMenuGfx3 : language == 3 ? sBestiaryMenuGfx2 : sBestiaryMenuGfx,
                         sGfx[0], &frameTiles);
    case STEP_FRAME_MAP:
        frameMap = sGfx[1] + 4;
        if (!sPart)
            LzStart((const uint8_t *)sBestiaryDetailBgMap.tileData, sGfx[1]);
        return LzRun();
    case STEP_FRAME:
        DrawFrameRow(frameTiles, (const uint16_t *)frameMap, sPart);
        if (sPart < H / 8 - 1)
            return 0;
        sFrameLanguage = language;
        return 1;
    case STEP_GFX0:
    case STEP_GFX1:
        x = sStep - STEP_GFX0;
        return !p || !p->gfx[x] || LoadTiles((const uint8_t *)(uintptr_t)p->gfx[x], sGfx[x], &sTiles[x]);
    case STEP_BACKGROUND:
        for (x = 0; x < W * 16; x++)
            sOut[sPart * 16 * W + x] = BgPalette(0)[0] & 0x7FFF;
        return sPart == H / 16 - 1;
    case STEP_SPRITES:
        if (!p)
            return 1;
        {
            const struct PreviewSprite *s = &gPreviewSprites[p->first + sPart];
            DrawSprite(s, sTiles[s->gfx], (const uint16_t *)(uintptr_t)p->pal[s->pal]);
        }
        return sPart == p->count - 1;
    case STEP_OVERLAY:
        for (y = sPart * 8; y < sPart * 8 + 8; y++)
            for (x = 0; x < W; x++)
                if (sFrame[y][x] != CLEAR)
                    sOut[y * W + x] = sFrame[y][x];
        return sPart == H / 8 - 1;
    case STEP_VALUES:
        if (p)
            DrawValues();
        return 1;
    case STEP_DROPS:
        if (p)
            DrawDrops();
        return 1;
    case STEP_NAME:
        if (p)
            DrawName();
        return 1;
    case STEP_DESCRIPTION:
        return !p || DrawDescription();
    }
    return 1;
}

void BestiaryPage_Start(int enemy, uint16_t *out)
{
    sEnemy = enemy;
    sOut = out;
    sPart = 0;
    sWork = 0;
    sSlots = 0;
    sStep = sFrameLanguage == gEwramData->gameState.language ? STEP_GFX0 : STEP_WINDOW;
}

int BestiaryPage_Busy(void)
{
    return sStep != STEP_DONE;
}

int BestiaryPage_Step(int timed, uint64_t deadline)
{
    uint64_t perMs = Platform_TicksPerMs(), start = Platform_Ticks(), now = start, t;
    int ran = 0;

    while (sStep != STEP_DONE) {
        if (timed && now + sLongest + perMs / 8 >= deadline)
            break;
        if (Work()) {
            sStep++;
            sPart = 0;
        } else {
            sPart++;
        }
        t = Platform_Ticks();
        /* (a step interrupted by another thread is no measure) */
        if (t - now > sLongest)
            sLongest = t - now < perMs ? t - now : perMs;
        now = t;
        ran = 1;
    }
    sWork += now - start;
    sSlots += ran;
    if (!ran || sStep != STEP_DONE)
        return 0;
    if (timed && perMs)
        Platform_Log("bestiary: page of enemy %d: %.2f ms in %d frames, the longest step so far %.2f ms", sEnemy,
                     (double)sWork / perMs, sSlots, (double)sLongest / perMs);
    return 1;
}
