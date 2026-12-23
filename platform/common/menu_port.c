/* The pause menu with the port's own entries (overrides.txt):
 * - the page list gets an eighth entry, OPTIONS, with the rows 7 pixels
 *   apart instead of 8 so that the eight fit the red frame of the seven;
 * - the OPTIONS page, in the style of the CONFIG page: the size of the game
 *   picture and its filter, the screen the game is on, the stats (options.c);
 * - the CONFIG page gets two more rows, RED SOUL (up and attack with one
 *   button) and FILTER (the next filter), and the buttons the GBA does not
 *   have (X, Y, ZL, ZR) to choose for its rows besides the game's four.
 * The labels are drawn in the game's own bold menu font: its letters are
 * taken from the label graphics of the page list and the CONFIG page (in
 * VRAM while the pause menu shows them); the few letters these do not have
 * are drawn here in the same style. The functions follow the originals in
 * menu/pause_menu.c and menu/system_menus.c. */
#include <stdio.h>
#include <string.h>
#include "platform.h"
#include "options.h"
#include "graphics.h"
#include "gameplay.h"
#include "structs/ewram.h"
#include "bg_map.h"
#include "core.h"
#include "sound.h"
#include "music.h"
#include "menu_entity.h"
#include "gba.h"
#include "math_anim.h"
#include "menu_common.h"
#include "obj_gfx.h"
#include "pause_menu.h"
#include "soul_menu.h"
#include "text12.h"
#include "data/menu_data.h"
#include "constants/songs.h"

typedef s32 (*MenuPageFunc)(struct EwramData_EntityData *ent);
extern const MenuPageFunc sPauseMenuPageOpenFuncs[];
extern const MenuPageFunc sPauseMenuPageUpdateFuncs[];
void PauseMenu_LoadGraphics(void);
void PauseMenu_DrawStatusPage(struct GameState *gameState);
void PauseMenu_Exit(void);
void MenuPage_Reset(struct EwramData_EntityData *entity);
void MenuPageTitle_Update(struct EwramData_EntityData *entity);
void MenuPageTitle_Delete(struct EwramData_EntityData *title);
void Scene_VramMark(uintptr_t addr, uint32_t len);

#define BG0_TILES 0x06004000u       /* the menu text layer's tiles */
#define BG1_MAP 0x0600E800u         /* the page frame layer's map */

/* ---- the bold menu font ---- */

#define FONT_H 6
struct Glyph {
    uint8_t w;
    uint8_t rows[FONT_H];   /* bit 7: the leftmost pixel */
};
static struct Glyph sFont[128];
static int sFontReady;

/* where the game's labels have each letter: the label's first tile, the
 * letter's x and width, the label's first row */
static const struct {
    char c;
    uint16_t tile;
    uint8_t x, w, y;
} sFontSources[] = {
    { 'S', 0x340, 0, 6, 0 },  { 'O', 0x340, 7, 6, 0 },  { 'U', 0x340, 14, 6, 0 }, { 'L', 0x340, 21, 5, 0 },
    { 'E', 0x340, 35, 6, 0 }, { 'T', 0x340, 42, 6, 0 }, { 'Q', 0x350, 7, 6, 0 },  { 'P', 0x350, 26, 6, 0 },
    { 'I', 0x360, 0, 4, 0 },  { 'M', 0x360, 19, 7, 0 }, { 'A', 0x370, 0, 6, 0 },  { 'B', 0x370, 7, 6, 0 },
    { 'Y', 0x370, 37, 6, 0 }, { 'C', 0x390, 0, 6, 0 },  { 'F', 0x390, 21, 6, 0 }, { 'G', 0x390, 33, 6, 0 },
    { 'N', 0x3A0, 7, 6, 0 },  { 'K', 0x359, 42, 6, 1 }, { 'J', 0x369, 13, 6, 1 }, { 'R', 0x379, 22, 6, 1 },
    { 'D', 0x379, 29, 6, 1 },
};

/* the letters none of the labels has, in the same style */
static const struct {
    char c;
    const char *rows[FONT_H];
} sFontExtra[] = {
    { 'X', { "##..##", ".####.", "..##..", "..##..", ".####.", "##..##" } },
    { 'Z', { "######", "...##.", "..##..", ".##...", "##....", "######" } },
    { 'H', { "##..##", "##..##", "######", "##..##", "##..##", "##..##" } },
    { 'V', { "##..##", "##..##", "##..##", "##..##", ".####.", "..##.." } },
    { 'W', { "##...##", "##...##", "##.#.##", "#######", "###.###", "##...##" } },
    { '0', { ".####.", "##..##", "##.###", "###.##", "##..##", ".####." } },
    { '1', { ".##.", "###.", ".##.", ".##.", ".##.", "####" } },
    { '2', { ".####.", "##..##", "...##.", "..##..", ".##...", "######" } },
    { '3', { ".####.", "##..##", "...##.", "....##", "##..##", ".####." } },
    { '4', { "...##.", "..###.", ".####.", "##.##.", "######", "...##." } },
    { '5', { "######", "##....", "#####.", "....##", "##..##", ".####." } },
    { '6', { ".####.", "##....", "#####.", "##..##", "##..##", ".####." } },
    { '7', { "######", "....##", "...##.", "..##..", "..##..", "..##.." } },
    { '8', { ".####.", "##..##", ".####.", "##..##", "##..##", ".####." } },
    { '9', { ".####.", "##..##", "##..##", ".#####", "....##", ".####." } },
    { '%', { "##...#", "##..##", "...##.", "..##..", ".##.##", "##..##" } },
    { ':', { "..", "##", "..", "..", "##", ".." } },
};

static int TilePixel(unsigned tile, int x, int y)
{
    const uint8_t *t = (const uint8_t *)(uintptr_t)(BG0_TILES + (tile + x / 8) * 32 + y * 4);
    return t[(x & 7) >> 1] >> ((x & 1) * 4) & 15;
}

/* The letters from the label graphics, once (the page list shows them). */
static void Font_Take(void)
{
    unsigned i;
    int x, y, j, ink = 0;

    if (sFontReady)
        return;
    for (i = 0; i < sizeof(sFontSources) / sizeof(sFontSources[0]); i++) {
        struct Glyph *g = &sFont[(int)sFontSources[i].c];
        g->w = sFontSources[i].w;
        for (y = 0; y < FONT_H; y++) {
            g->rows[y] = 0;
            for (x = 0; x < g->w; x++)
                if (TilePixel(sFontSources[i].tile, sFontSources[i].x + x, sFontSources[i].y + y))
                    g->rows[y] |= 0x80 >> x;
            ink += g->rows[y] != 0;
        }
    }
    if (ink < 100) {    /* not the graphics expected */
        Platform_Log("menu: no font in the page list graphics");
        return;
    }
    for (i = 0; i < sizeof(sFontExtra) / sizeof(sFontExtra[0]); i++) {
        struct Glyph *g = &sFont[(int)sFontExtra[i].c];
        g->w = (uint8_t)strlen(sFontExtra[i].rows[0]);
        for (y = 0; y < FONT_H; y++) {
            g->rows[y] = 0;
            for (j = 0; j < g->w; j++)
                if (sFontExtra[i].rows[y][j] == '#')
                    g->rows[y] |= 0x80 >> j;
        }
    }
    sFont[' '].w = 2;
    sFontReady = 1;
}

static int Font_Width(const char *s)
{
    int w = 0;

    for (; *s; s++)
        w += sFont[*s & 127].w + (s[1] ? 1 : 0);
    return w;
}

/* Into an image of colour indices (stride bytes a row). */
static void Font_Draw(uint8_t *img, int stride, int x, int y, const char *s, int color)
{
    int gx, gy;

    for (; *s; s++) {
        const struct Glyph *g = &sFont[*s & 127];
        for (gy = 0; gy < FONT_H; gy++)
            for (gx = 0; gx < g->w; gx++)
                if (g->rows[gy] & 0x80 >> gx)
                    img[(y + gy) * stride + x + gx] = (uint8_t)color;
        x += g->w + 1;
    }
}

/* An image of w x h tiles into the text layer's tiles from tile0, row by row. */
static void Tiles_Write(const uint8_t *img, int w, int h, unsigned tile0)
{
    uint8_t *dst = (uint8_t *)(uintptr_t)(BG0_TILES + tile0 * 32);
    int tx, ty, y, x;

    for (ty = 0; ty < h; ty++)
        for (tx = 0; tx < w; tx++) {
            uint8_t *t = dst + (ty * w + tx) * 32;
            for (y = 0; y < 8; y++)
                for (x = 0; x < 8; x += 2) {
                    const uint8_t *p = img + (ty * 8 + y) * w * 8 + tx * 8 + x;
                    t[y * 4 + x / 2] = (uint8_t)(p[0] | p[1] << 4);
                }
        }
    Scene_VramMark(BG0_TILES + tile0 * 32, (uint32_t)(w * h * 32));
}

static void Tiles_Clear(unsigned tile0, int n)
{
    memset((void *)(uintptr_t)(BG0_TILES + tile0 * 32), 0, (size_t)n * 32);
    Scene_VramMark(BG0_TILES + tile0 * 32, (uint32_t)n * 32);
}

/* A text of the game's own 12-pixel font into the current Text12 region
 * ('\n' a new line), as MenuText_ClearAndPrint does with its entries. */
static void MenuText_PrintAscii(const char *s)
{
    u16 x = gEwramData->text12Column, y = gEwramData->text12Row;
    int lines = 0;

    Text12_ClearRegion();
    for (; *s; s++) {
        if (*s == '\n')
            Text12_SetCursor(x, (u16)(y + ++lines));
        else
            Text12_PutChar((u8)*s);
    }
}

/* ---- the page list ---- */

#define PAGES 8                 /* the seven of the game and OPTIONS */
#define PAGE_SAVE 4
#define PAGE_CONFIG 5
#define PAGE_ENEMY 6
#define PAGE_OPTIONS 7
#define LIST_X 2
#define LIST_Y 12               /* the first tile row of the list */
#define LIST_PITCH 7
#define LIST_LABEL 0x340        /* the game's label of page i: 6 tiles from 0x340 + 16 i */
#define LIST_TILES 0x1C0        /* the list as drawn here: 6 x 7 tiles (unused there) */
#define LIST_W 6
#define LIST_H 7

/* The eight labels, the selected one white (palette 7: 1 grey, 3 white). */
static void List_Draw(void)
{
    static uint8_t img[LIST_H * 8 * LIST_W * 8];
    int sel = gEwramData->pauseMenuPage, i, x, y;

    Font_Take();
    memset(img, 0, sizeof(img));
    for (i = 0; i < PAGES; i++) {
        int color = i == sel ? 3 : 1;
        if (i == PAGE_OPTIONS) {
            if (sFontReady)
                Font_Draw(img, LIST_W * 8, 0, i * LIST_PITCH, "OPTIONS", color);
            continue;
        }
        for (y = 0; y < FONT_H; y++)
            for (x = 0; x < LIST_W * 8; x++)
                if (TilePixel(LIST_LABEL + i * 16, x, y))
                    img[(i * LIST_PITCH + y) * LIST_W * 8 + x] = (uint8_t)color;
    }
    Tiles_Write(img, LIST_W, LIST_H, LIST_TILES);
    for (y = 0; y < LIST_H; y++)
        HudMap_WriteTiles(LIST_X, LIST_Y + y, (u16)((LIST_TILES + y * LIST_W) | 0x7000), LIST_W);
}

/* The cursor at the selected row (Cursor_SetTilePosition: 8 * tile + 3). */
static void List_SetCursor(void)
{
    Cursor_SetTilePosition(1, LIST_Y);
    MENU_CURSOR_Y(&gEwramData->entityData[18]) = LIST_Y * 8 + 3 + gEwramData->pauseMenuPage * LIST_PITCH;
}

static void List_PrintHelp(void)
{
    if (gEwramData->pauseMenuPage == PAGE_OPTIONS)
        MenuText_PrintAscii("Change the display settings.");
    else
        MenuText_ClearAndPrint(gEwramData->pauseMenuPage + 0x362);
}

/* Leaving the list: its tiles empty again, as the pages expect them. */
static void List_Clear(void)
{
    Tiles_Clear(LIST_TILES, LIST_W * LIST_H);
}

void PauseMenu_DrawPageList(void)
{
    List_Draw();
    List_PrintHelp();
}

/* ---- the rows of the OPTIONS and CONFIG pages ----
 * The game's four CONFIG rows lie on whole tiles; six would touch the help
 * frame. So the rows are drawn here, each as an image of two tile rows with
 * its text at any pixel line, evenly between the title and the frame. */

#define GAME_ROW_Y(r) ((r) * 2 + 4) /* tile rows of the game's CONFIG rows */
#define GAME_ROWS 4
#define MAX_ROWS 6
#define ROWS_TOP 16                 /* the free lines: from the title's end to the frame */
#define ROWS_BOTTOM 114
#define ROW_PITCH 15
#define ROW_X 3                     /* a row's image: tile columns 3-23 */
#define ROW_W 21
#define ROW_TILES 0x100             /* the images' tiles (unused there; also the list's) */
#define ARROW_LEFT_X 16             /* the page frame's arrows */
#define ARROW_RIGHT_X 22
#define VALUE_X 16                  /* the value is centred in columns 16-22 */
#define VALUE_W 7

static uint8_t sRowImg[2 * 8 * ROW_W * 8];
static int sRowTop;                 /* the letters' first line in sRowImg */

static int Wrap(int v, int n)
{
    return (v % n + n) % n;
}

/* The arrows of the page frame (BG1) taken out: Row_Arrows draws them. */
static void Frame_ClearArrows(void)
{
    u16 *map = (u16 *)(uintptr_t)BG1_MAP;
    u16 blank = map[GAME_ROW_Y(0) * 32 + ARROW_LEFT_X - 1];
    int r;

    for (r = 0; r < GAME_ROWS; r++)
        map[GAME_ROW_Y(r) * 32 + ARROW_LEFT_X] = map[GAME_ROW_Y(r) * 32 + ARROW_RIGHT_X] = blank;
}

/* The screen line of row r's letters, of `rows` rows. */
static int Row_Line(int r, int rows)
{
    return ROWS_TOP + (ROWS_BOTTOM - ROWS_TOP - ((rows - 1) * ROW_PITCH + FONT_H)) / 2 + r * ROW_PITCH;
}

/* A row: begun (empty), drawn into, shown. Icons and arrows start a line
 * above the letters. x: pixels on the screen. */
static void Row_Begin(int r, int rows)
{
    memset(sRowImg, 0, sizeof(sRowImg));
    sRowTop = (Row_Line(r, rows) - 1) % 8 + 1;
}

static void Row_Text(int x, const char *s)
{
    Font_Draw(sRowImg, ROW_W * 8, x - ROW_X * 8, sRowTop, s, 1);
}

/* w tiles of the text layer from tile on, as they are */
static void Row_Tiles(int x, unsigned tile, int w)
{
    int px, y;

    for (y = 0; y < 8; y++)
        for (px = 0; px < w * 8; px++)
            if (TilePixel(tile, px, y))
                sRowImg[(sRowTop - 1 + y) * ROW_W * 8 + x - ROW_X * 8 + px] = (uint8_t)TilePixel(tile, px, y);
}

/* The arrows in tile columns left and right. */
static void Row_Arrows(int left, int right)
{
    static const uint8_t width[8] = { 2, 3, 4, 5, 5, 4, 3, 2 };
    int x, y;

    for (y = 0; y < 8; y++)
        for (x = 0; x < width[y]; x++) {
            uint8_t *line = sRowImg + (sRowTop - 1 + y) * ROW_W * 8;
            line[(left - ROW_X) * 8 + 7 - x] = 1;
            line[(right - ROW_X) * 8 + x] = 1;
        }
}

/* grey: the text in palette 7 (the page list's: colour 1 grey), not the
 * arrows in columns left and right */
static void Row_Show(int r, int rows, int grey, int left, int right)
{
    unsigned t = ROW_TILES + r * 2 * ROW_W;
    int y = (Row_Line(r, rows) - 1) / 8, i, x;

    Tiles_Write(sRowImg, ROW_W, 2, t);
    for (i = 0; i < 2; i++)
        for (x = ROW_X; x < ROW_X + ROW_W; x++) {
            int pal = grey && x != left && x != right ? 0x7000 : 0x3000;
            HudMap_WriteTiles(x, y + i, (u16)((t + i * ROW_W + x - ROW_X) | pal), 1);
        }
}

/* The cursor before row r. */
static void Row_SetCursor(int tileX, int r, int rows)
{
    Cursor_SetTilePosition(tileX, 0);
    MENU_CURSOR_Y(&gEwramData->entityData[18]) = Row_Line(r, rows) + 2;
}

/* The left end of s centred in the value's columns. */
static int Value_X(const char *s)
{
    return VALUE_X * 8 + (VALUE_W * 8 - Font_Width(s)) / 2;
}

/* ---- the OPTIONS page ----
 * Longer labels than CONFIG's: from the left, from column 3, the cursor
 * before them, and the arrows a tile further out, so that a word fits. */

#define OPT_CURSOR_X 1
#define OPT_LABEL_X 3
#define OPT_ARROW_LEFT (ARROW_LEFT_X - 1)
#define OPT_ARROW_RIGHT (ARROW_RIGHT_X + 1)

enum { OPT_SCALE_TOP, OPT_SCALE_BOTTOM, OPT_FILTER, OPT_FILTER_3D, OPT_SCREEN, OPT_OVERLAY, OPT_COUNT };
static int sOptRow;

static int sOpt3D;                  /* Platform_Has3D when the page opened */

/* The option in row r: all of them, but 3D FILTER only where the screen
 * shows 3D. */
static int Options_At(int r)
{
    return r >= OPT_FILTER_3D && !sOpt3D ? r + 1 : r;
}

static int Options_Rows(void)
{
    return sOpt3D ? OPT_COUNT : OPT_COUNT - 1;
}

static const char *const sOptHelp[OPT_COUNT] = {
    "Game size on the top screen.",
    "Game size on the bottom screen.",
    "How a larger picture is drawn.",
    "Experimental: 3D picture filter.",
    "The screen that shows the game.",
    "Speed and frame times.",
};

/* FILTER does something only with a size other than 1:1. */
static int Filter_Used(void)
{
    return Options_ScalePercent(0, gOptions.scale[0]) != 100 || Options_ScalePercent(1, gOptions.scale[1]) != 100;
}

/* 3D FILTER: 3D is shown on the top screen only, the game enlarged there. */
static int Filter3d_Used(void)
{
    return gOptions.gameOnTop && Options_ScalePercent(0, gOptions.scale[0]) != 100;
}

/* The option greyed: nothing it changes now. */
static int Option_Unused(int o)
{
    return (o == OPT_FILTER && !Filter_Used()) || (o == OPT_FILTER_3D && !Filter3d_Used());
}

static void Options_PrintHelp(void)
{
    int o = Options_At(sOptRow);

    if (!Option_Unused(o))
        MenuText_PrintAscii(sOptHelp[o]);
    else if (o == OPT_FILTER)
        MenuText_PrintAscii("Only for sizes other than 1:1.");
    else
        MenuText_PrintAscii("Only on the top screen, not 1:1.");
}

static const char *ScaleName(int screen)
{
    static char buf[2][8];
    int p = Options_ScalePercent(screen, gOptions.scale[screen]);

    if (!p)
        return "FIT";
    if (p == 100)
        return "1:1";
    snprintf(buf[screen], sizeof(buf[screen]), "%d%%", p);
    return buf[screen];
}

/* The page title: the sprite of the CONFIG title (frame 0x24) with its
 * letters, 48 x 8 pixels in the menu sprites' tiles (Title_FirstTile), made
 * OPTIONS from the letters of the other titles; put back when the page
 * closes. The game loads the tiles again after the page opens: kept so. */
#define OBJ_TILES 0x06010000u
#define TITLE_TILE 0x47              /* from the slot's first tile */
#define TITLE_W 48
static uint8_t sTitleSaved[TITLE_W / 8 * 32], sTitleTiles[TITLE_W / 8 * 32];
static int sTitleSet;

/* where the titles have each letter: the title's first tile, x and width */
static const struct {
    char c;
    uint8_t tile, x, w;
} sTitleSources[] = {
    { 'O', 0x00, 10, 6 }, { 'P', 0x08, 28, 7 }, { 'T', 0x00, 47, 6 }, { 'I', 0x20, 3, 4 },
    { 'N', 0x47, 21, 6 }, { 'S', 0x00, 3, 6 },
};

static int ObjPixel(unsigned first, unsigned tile, int x, int y)
{
    const uint8_t *t = (const uint8_t *)(uintptr_t)(OBJ_TILES + (first + tile + x / 8) * 32 + y * 4);
    return t[(x & 7) >> 1] >> ((x & 1) * 4) & 15;
}

static unsigned Title_FirstTile(void)
{
    return gEwramData->objTileSlots[gEwramData->entityData[18].ext.menu.gfxSlot].firstTile;
}

static void Title_SetOptions(void)
{
    static const char text[] = "OPTIONS";
    uint8_t img[8 * TITLE_W];
    unsigned first = Title_FirstTile(), i, j;
    uint8_t *dst = (uint8_t *)(uintptr_t)(OBJ_TILES + (first + TITLE_TILE) * 32);
    int x = 1, ink = 0, gx, y;

    memset(img, 0, sizeof(img));
    for (i = 0; text[i]; i++) {
        for (j = 0; sTitleSources[j].c != text[i]; j++)
            ;
        for (y = 0; y < 8; y++)
            for (gx = 0; gx < sTitleSources[j].w; gx++)
                if ((img[y * TITLE_W + x + gx] = (uint8_t)ObjPixel(first, sTitleSources[j].tile, sTitleSources[j].x + gx, y)))
                    ink++;
        if (text[i] == 'T')
            img[6 * TITLE_W + x + 4] = 0;   /* the titles' T has a pixel right of its foot */
        x += sTitleSources[j].w + 1;
    }
    if (ink < 100) {    /* not the graphics expected */
        Platform_Log("menu: no letters in the page titles");
        return;
    }
    memcpy(sTitleSaved, dst, sizeof(sTitleSaved));
    sTitleSet = 1;
    for (i = 0; i < TITLE_W / 8; i++)
        for (y = 0; y < 8; y++)
            for (gx = 0; gx < 8; gx += 2)
                sTitleTiles[i * 32 + y * 4 + gx / 2] = (uint8_t)(img[y * TITLE_W + i * 8 + gx] | img[y * TITLE_W + i * 8 + gx + 1] << 4);
}

/* The title's tiles OPTIONS (again, after the game loads its graphics). */
static void Title_Keep(void)
{
    uint8_t *dst = (uint8_t *)(uintptr_t)(OBJ_TILES + (Title_FirstTile() + TITLE_TILE) * 32);

    if (!sTitleSet || !memcmp(dst, sTitleTiles, sizeof(sTitleTiles)))
        return;
    memcpy(dst, sTitleTiles, sizeof(sTitleTiles));
    Scene_VramMark((uintptr_t)dst, sizeof(sTitleTiles));
}

static void Title_Restore(void)
{
    uint8_t *dst = (uint8_t *)(uintptr_t)(OBJ_TILES + (Title_FirstTile() + TITLE_TILE) * 32);

    if (!sTitleSet)
        return;
    memcpy(dst, sTitleSaved, sizeof(sTitleSaved));
    Scene_VramMark((uintptr_t)dst, sizeof(sTitleSaved));
    sTitleSet = 0;
}

static const char *Option_Label(int o)
{
    switch (o) {
    case OPT_SCALE_TOP: return "TOP SCALE";
    case OPT_SCALE_BOTTOM: return "BOTTOM SCALE";
    case OPT_FILTER: return sOpt3D ? "2D FILTER" : "FILTER";
    case OPT_FILTER_3D: return "3D FILTER";
    case OPT_SCREEN: return "SCREEN";
    default: return "OVERLAY STATS";
    }
}

static const char *Option_Value(int o)
{
    switch (o) {
    case OPT_SCALE_TOP: return ScaleName(0);
    case OPT_SCALE_BOTTOM: return ScaleName(1);
    case OPT_FILTER: return Options_FilterName(gOptions.filter);
    case OPT_FILTER_3D: return Options_FilterName(gOptions.filter3d);
    case OPT_SCREEN: return gOptions.gameOnTop ? "TOP" : "BOTTOM";
    default: return gOptions.overlay ? "ON" : "OFF";
    }
}

static void Option_Change(int o, int step)
{
    switch (o) {
    case OPT_SCALE_TOP: case OPT_SCALE_BOTTOM: {
        int s = o == OPT_SCALE_BOTTOM;
        gOptions.scale[s] = Wrap(gOptions.scale[s] + step, Options_ScaleCount(s));
        break;
    }
    case OPT_FILTER: case OPT_FILTER_3D:
        Options_StepFilter(step, o == OPT_FILTER_3D);
        break;
    case OPT_SCREEN:
        gOptions.gameOnTop = !gOptions.gameOnTop;
        break;
    default:
        gOptions.overlay = !gOptions.overlay;
        break;
    }
}

static void Options_Draw(void)
{
    int r, rows = Options_Rows();

    for (r = 0; r < rows; r++) {
        int o = Options_At(r);
        Row_Begin(r, rows);
        Row_Text(OPT_LABEL_X * 8, Option_Label(o));
        Row_Text(Value_X(Option_Value(o)), Option_Value(o));
        Row_Arrows(OPT_ARROW_LEFT, OPT_ARROW_RIGHT);
        Row_Show(r, rows, Option_Unused(o), OPT_ARROW_LEFT, OPT_ARROW_RIGHT);
    }
    Row_SetCursor(OPT_CURSOR_X, sOptRow, rows);
}

s32 OptionsPage_Open(struct EwramData_EntityData *menu)
{
    s32 j;

    MenuPage_Reset(menu);
    sOptRow = 0;
    sOpt3D = Platform_Has3D();
    for (j = 0; j <= 2; j++)
        HudMap_WriteTilesWide(5, j + 0xF, j * 0x20 + 0x3200, 0x18);
    Text12_SetRegion(0, 0, 0x20, 2);
    Options_PrintHelp();
    Frame_ClearArrows();
    Options_Draw();
    Cursor_Draw();
    MenuPageTitle_Create(&gEwramData->entityData[20], 0x24);
    Title_SetOptions();
    Title_Keep();
    return 0;
}

s32 OptionsPage_Update(struct EwramData_EntityData *page)
{
    u16 repeated = gEwramData->inputData.repeatedInput, new = gEwramData->inputData.newInput;
    s32 ret = 0;
    int step = 0;

    (void)page;
    if (new & 2) {
        PlaySong(SE_MENU_BACK);
        Options_Save();
        ret = -1;
    } else if (repeated & 0xC0) {
        PlaySong(SE_MENU_CURSOR);
        sOptRow = Wrap(sOptRow + (repeated & 0x40 ? -1 : 1), Options_Rows());
        Options_PrintHelp();
    } else if (repeated & 0x11) {
        step = 1;
    } else if (repeated & 0x20) {
        step = -1;
    }
    if (step && Option_Unused(Options_At(sOptRow))) {
        PlaySong(SE_MENU_DENIED);   /* greyed: nothing to change */
    } else if (step) {
        PlaySong(SE_MENU_CONFIRM);
        Option_Change(Options_At(sOptRow), step);
        Options_Apply();
    }
    if (repeated || new)
        Options_Draw();
    Cursor_Draw();
    MenuPageTitle_Update(&gEwramData->entityData[20]);
    Title_Keep();
    if (ret) {
        MenuPageTitle_Delete(&gEwramData->entityData[20]);
        Title_Restore();
    }
    return ret;
}

/* ---- the CONFIG page: an action a row, the button for it chosen ----
 * The game's four rows (ATTACK, JUMP, GUARDIAN, ABILITY: its labels, rows
 * to actions by sButtonConfigChoiceSlots), then the port's RED SOUL and
 * FILTER. A row's choice is a CONFIG button: the game's four
 * (sButtonConfigButtons: A, B, R, L), then X, Y, ZL, ZR where the platform
 * has them; the port's rows may have none. */

enum { CFG_RED_SOUL = GAME_ROWS, CFG_FILTER, CFG_ROWS };
#define CFG_CURSOR_X 5
#define CFG_LABEL_X 6               /* the game's labels: 7 tiles from 0x359 + 16 r */
#define CFG_LABEL_W 7
#define ICON_X 18                   /* the button icon: 3 tiles */
#define ICON_TILES 0x2AC            /* X, Y, ZL, ZR: 3 tiles each after the game's four */

static int sCfgSel;
static int sCfgChoice[CFG_ROWS];

/* The letters of the icons, 4 x 5, cut out of the icon's shape as on the
 * game's icons (a circle for one letter, a rounded box for more). */
static const struct {
    char c;
    const char *rows[5];
} sIconLetters[] = {
    { 'X', { "#..#", "#..#", ".##.", "#..#", "#..#" } },
    { 'Y', { "#..#", "#..#", ".##.", ".##.", ".##." } },
    { 'Z', { "####", "..#.", ".#..", "#...", "####" } },
    { 'L', { "#...", "#...", "#...", "#...", "####" } },
    { 'R', { "###.", "#..#", "###.", "#..#", "#..#" } },
};
static const char *const sExtraLabels[EXTRA_COUNT] = { "X", "Y", "ZL", "ZR" };

static void Icon_Draw(int e)
{
    static const int8_t circle[7][2] = { { 2, 5 }, { 1, 6 }, { 0, 7 }, { 0, 7 }, { 0, 7 }, { 1, 6 }, { 2, 5 } };
    uint8_t img[8 * 24];
    const char *s = sExtraLabels[e];
    int n = (int)strlen(s), w = n == 1 ? 8 : n * 5 + 5, x0 = 12 - w / 2, lx = x0 + (n == 1 ? 2 : 3);
    int x, y, i, j;

    memset(img, 0, sizeof(img));
    for (y = 0; y < 7; y++) {
        int a = n == 1 ? circle[y][0] : (y == 0 || y == 6), b = n == 1 ? circle[y][1] : w - 1 - (y == 0 || y == 6);
        for (x = a; x <= b; x++)
            img[y * 24 + x0 + x] = 1;
    }
    for (i = 0; i < n; i++, lx += 5) {
        for (j = 0; sIconLetters[j].c != s[i]; j++)
            ;
        for (y = 0; y < 5; y++)
            for (x = 0; x < 4; x++)
                if (sIconLetters[j].rows[y][x] == '#')
                    img[(y + 1) * 24 + lx + x] = 0;
    }
    Tiles_Write(img, 3, 1, ICON_TILES + e * 3);
}

static unsigned Icon_Tile(int b)
{
    return b < 4 ? 0x2A0u + (unsigned)b * 3 : ICON_TILES + (unsigned)(b - 4) * 3;
}

static int Config_Buttons(void)
{
    return 4 + Options_ExtraButtons();
}

/* The CONFIG button of a key (the game's first if none). */
static int Config_ButtonOf(unsigned key)
{
    int b;

    for (b = 0; b < Config_Buttons(); b++)
        if (key == Options_ButtonKey(b))
            return b;
    return 0;
}

static void Config_PrintHelp(void)
{
    if (sCfgSel == CFG_RED_SOUL)
        MenuText_PrintAscii("Up and attack with one button.");
    else if (sCfgSel == CFG_FILTER)
        MenuText_PrintAscii("Next picture filter (OPTIONS).");
    else
        MenuText_ClearAndPrint(0x352);
}

void ButtonConfigMenu_Draw(struct EwramData_EntityData *page)
{
    int r, e;

    (void)page;
    /* the button icons A, B, R, L into tiles 0x2A0- (as the game does) */
    Text8_SetRegion(0, 5, 0x1E, 1);
    Text8_ClearRegion();
    gEwramData->text8ColumnPixelOffset += 7;
    gEwramData->text8PixelX += 7;
    Text8_PutChar(0x80);
    Text8_PutChar(0x81);
    gEwramData->text8ColumnPixelOffset += 8;
    gEwramData->text8PixelX += 8;
    gEwramData->text8ColumnPixelOffset += 7;
    gEwramData->text8PixelX += 7;
    Text8_PutChar(0x82);
    Text8_PutChar(0x83);
    gEwramData->text8ColumnPixelOffset += 8;
    gEwramData->text8PixelX += 8;
    gEwramData->text8ColumnPixelOffset += 6;
    gEwramData->text8PixelX += 6;
    Text8_PutChar(0x86);
    Text8_PutChar(0x87);
    gEwramData->text8ColumnPixelOffset += 7;
    gEwramData->text8PixelX += 7;
    gEwramData->text8ColumnPixelOffset += 6;
    gEwramData->text8PixelX += 6;
    Text8_PutChar(0x84);
    Text8_PutChar(0x85);
    gEwramData->text8ColumnPixelOffset += 7;
    gEwramData->text8PixelX += 7;
    for (e = 0; e < Options_ExtraButtons(); e++)
        Icon_Draw(e);
    Font_Take();
    for (r = 0; r < CFG_ROWS; r++) {
        Row_Begin(r, CFG_ROWS);
        if (r < GAME_ROWS) {
            Row_Tiles(CFG_LABEL_X * 8, 0x359 + (unsigned)r * 16, r == 1 ? CFG_LABEL_W - 1 : CFG_LABEL_W);
        } else {
            const char *label = r == CFG_RED_SOUL ? "RED SOUL" : "FILTER";
            Row_Text(CFG_LABEL_X * 8 + (CFG_LABEL_W * 8 - Font_Width(label)) / 2, label);
        }
        if (sCfgChoice[r] >= 0)
            Row_Tiles(ICON_X * 8, Icon_Tile(sCfgChoice[r]), 3);
        else
            Row_Text(Value_X("NONE"), "NONE");
        Row_Arrows(ARROW_LEFT_X, ARROW_RIGHT_X);
        Row_Show(r, CFG_ROWS, 0, ARROW_LEFT_X, ARROW_RIGHT_X);
    }
}

void ButtonConfigMenu_DrawSprites(void *unusedMenu)
{
    (void)unusedMenu;
    Cursor_Draw();
    MenuPageTitle_Update(&gEwramData->entityData[20]);
}

void ButtonConfigMenu_Redraw(struct EwramData_EntityData *entity)
{
    ButtonConfigMenu_Draw(entity);
    Row_SetCursor(CFG_CURSOR_X, sCfgSel, CFG_ROWS);
}

void ButtonConfigMenu_Open(struct EwramData_EntityData *menu)
{
    const u16 *bindings = &gEwramData->playerStatus.attackButton;
    s32 j;

    for (j = 0; j < 4; j++)
        sCfgChoice[j] = Config_ButtonOf(bindings[sButtonConfigChoiceSlots[j]]);
    sCfgChoice[CFG_RED_SOUL] = gOptions.redSoul < Config_Buttons() ? gOptions.redSoul : -1;
    sCfgChoice[CFG_FILTER] = gOptions.switchFilter < Config_Buttons() ? gOptions.switchFilter : -1;
    sCfgSel = 0;
    menu->state = 0;
    menu->subState = 0;
    menu->stage = 0;
    MenuPage_Reset(menu);
    menu->ext.buttonConfigPage.error = 3;
    for (j = 0; j <= 2; j++)
        HudMap_WriteTilesWide(5, j + 0xF, j * 0x20 + 0x3200, 0x18);
    Text12_SetRegion(0, 0, 0x20, 2);
    MenuText_ClearAndPrint(0x352);
    menu->ext.buttonConfigPage.error = 0;
    menu->ext.buttonConfigPage.active = 1;
    Frame_ClearArrows();
    ButtonConfigMenu_Redraw(menu);
    ButtonConfigMenu_DrawSprites(menu);
    MenuPageTitle_Create(&gEwramData->entityData[20], 0x24);
}

/* As the game's: B or START confirm (rejecting a button chosen twice; START
 * stays on the page), up/down move, right/A and left change the row's
 * button, SELECT restores the defaults. The game's actions get their
 * buttons in playerStatus (the extra ones as key bits, options.c); which
 * are extra, and the buttons of the port's rows, go to the port's options. */
s32 ButtonConfigMenu_Update(struct EwramData_EntityData *page)
{
    u16 *buttons = &gEwramData->playerStatus.attackButton;
    u16 repeated = gEwramData->inputData.repeatedInput, new = gEwramData->inputData.newInput;
    s32 ret = (new & 0xA) ? -1 : 0;
    int step = 0, r;

    if (page->ext.buttonConfigPage.error && (new & ~0xA)) {
        Config_PrintHelp();
        page->ext.buttonConfigPage.error = 0;
    }
    if (ret) {
        unsigned used = 0, key;
        int dup = 0;
        for (r = 0; r < CFG_ROWS; r++) {
            if (sCfgChoice[r] < 0)
                continue;
            key = Options_ButtonKey(sCfgChoice[r]);
            dup |= (used & key) != 0;
            used |= key;
        }
        if (dup) {
            PlaySong(SE_MENU_DENIED);
            MenuText_ClearAndPrint(0x353);
            page->ext.buttonConfigPage.error = 1;
            ret = 0;
        } else {
            for (r = 0; r < 4; r++) {
                int slot = sButtonConfigChoiceSlots[r], b = sCfgChoice[r];
                buttons[slot] = (u16)Options_ButtonKey(b);
                gOptions.bindExtra[slot] = b >= 4 ? b - 4 : -1;
            }
            gOptions.redSoul = sCfgChoice[CFG_RED_SOUL];
            gOptions.switchFilter = sCfgChoice[CFG_FILTER];
            PlaySong(SE_MENU_BACK);
            Options_Save();
            page->ext.buttonConfigPage.active = 0;
            if (new & 8)
                ret = 0;
        }
    } else if (repeated & 0xC0) {
        PlaySong(SE_MENU_CURSOR);
        sCfgSel = Wrap(sCfgSel + (repeated & 0x40 ? -1 : 1), CFG_ROWS);
        if (!page->ext.buttonConfigPage.error)
            Config_PrintHelp();
    } else if (repeated & 0x11) {
        step = 1;
    } else if (repeated & 0x20) {
        step = -1;
    } else if (new & 4) {
        PlaySong(SE_MENU_CONFIRM);
        for (r = 0; r < 4; r++)
            sCfgChoice[r] = sButtonConfigDefaultChoices[sButtonConfigChoiceSlots[r]];
        sCfgChoice[CFG_RED_SOUL] = sCfgChoice[CFG_FILTER] = -1;
    }
    if (step) {
        int lo = sCfgSel >= GAME_ROWS ? -1 : 0;    /* NONE */
        PlaySong(SE_MENU_CONFIRM);
        sCfgChoice[sCfgSel] = lo + Wrap(sCfgChoice[sCfgSel] - lo + step, Config_Buttons() - lo);
    }
    page->ext.buttonConfigPage.selection = (u8)(sCfgSel & 3);
    if (repeated || new)
        ButtonConfigMenu_Redraw(page);
    ButtonConfigMenu_DrawSprites(page);
    if (ret)
        MenuPageTitle_Delete(&gEwramData->entityData[20]);
    return ret;
}

/* ---- the pause menu (PauseMenu_Update with eight entries) ---- */

s32 PauseMenu_Update(struct GameState *gameState)
{
    struct EwramData_EntityData *ent = &gEwramData->entityData[18];
    s32 ret = 0;
    s32 repeated = gEwramData->inputData.repeatedInput;
    s32 new = gEwramData->inputData.newInput;
    s8 *page = &gEwramData->pauseMenuPage;

    switch (gameState->subModeStep) {
    case 0:
    case 1:
        gEwramData->bgControlMinWriteLevel = gEwramData->unusedWriteLevel = 3;
        if ((u16)(gDisplayRegisters.bldY += 3) <= 0xF)
            break;
        gDisplayRegisters.bldY = 0x10;
        Tiles_Clear(ROW_TILES, MAX_ROWS * 2 * ROW_W);   /* (the page just left; the screen is black) */
        PauseMenu_LoadGraphics();
        PauseMenu_DrawStatusPage(gameState);
        gameState->subModeStep = 2;
        ent->stage = 0;
        ent->subState = 0;
        ent->state = 0;
        List_SetCursor();
        Cursor_Draw();
        break;
    case 2:
        if ((s16)(gDisplayRegisters.bldY -= 3) <= 0) {
            gameState->subModeStep = 3;
            gDisplayRegisters.bldY = 0;
        }
        Cursor_Draw();
        break;
    case 3:
        if (repeated & 2) {
            PlaySong(SE_MENU_BACK);
            gameState->subModeStep = 7;
        } else if (new & 1) {
            PlaySong(SE_MENU_SELECT);
            if (*page == PAGE_SAVE) {
                gameState->subModeStep = 6;
                sPauseMenuPageOpenFuncs[*page](ent);
            } else {
                gameState->subModeStep = 4;
            }
        } else if (repeated & 0xC0) {
            PlaySong(SE_MENU_CURSOR);
            *page = (s8)Wrap(*page + (repeated & 0x40 ? -1 : 1), PAGES);
            List_SetCursor();
            List_Draw();
            List_PrintHelp();
        }
        Cursor_Draw();
        break;
    case 4:
        if ((u16)(gDisplayRegisters.bldY += 3) <= 0xF)
            break;
        List_Clear();
        if (*page == PAGE_OPTIONS) {
            BgMap_Setup(1, sPauseMenuBgMaps[PAGE_CONFIG + 1], 0, 0);
            HudMap_ClearAll();
            OptionsPage_Open(ent);
        } else {
            if (*page != PAGE_ENEMY) {
                BgMap_Setup(1, sPauseMenuBgMaps[*page + 1], 0, 0);
                HudMap_ClearAll();
            }
            sPauseMenuPageOpenFuncs[*page](ent);
        }
        gameState->subModeStep = 5;
        gDisplayRegisters.bldY = 0x10;
        break;
    case 5:
        if ((s16)(gDisplayRegisters.bldY -= 3) <= 0) {
            gameState->subModeStep = 6;
            gDisplayRegisters.bldY = 0;
        }
        if (*page == 0)
            SoulTypeSelector_Update((struct SoulTypeIcons *)&gEwramData->entityData[21]);
        else
            Cursor_Draw();
        break;
    case 6:
        if (*page == PAGE_OPTIONS ? OptionsPage_Update(ent) : sPauseMenuPageUpdateFuncs[*page](ent))
            gameState->subModeStep = *page == PAGE_SAVE ? 3 : 1;
        break;
    case 7:
        if ((u16)(gDisplayRegisters.bldY += 3) <= 0xF)
            break;
        List_Clear();
        PauseMenu_Exit();
        Entity_UpdateAll();
        gDisplayRegisters.bldY = 0;
        gDisplayRegisters.bldCnt |= 0x3F00;
        Sound_ReplayTrackedWithVolume();
        gEwramData->startPauseEnabled = 1;
        gEwramData->paused = 0;
        gEwramData->bgControlMinWriteLevel = gEwramData->unusedWriteLevel = 0;
        ret = 1;
        break;
    }
    if (*page >= 1 && *page <= 2) {
        MenuItemIcon_Draw();
        MenuSlotIcons_Draw();
    }
    return ret;
}
