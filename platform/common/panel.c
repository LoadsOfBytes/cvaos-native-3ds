/* The panel screen's own pictures in the dual layout, in the style of
 * Dawn of Sorrow: during play the panel shows the castle map, live, or
 * the bestiary page of the enemy hit last; SELECT switches between them
 * (the game does not get SELECT during play, so its own map screen stays
 * closed). Julius has no bestiary and Boss Rush no map: only the other one
 * is shown there, the logo in Julius' Boss Rush. Outside the game the panel
 * shows the title logo. The warp room's map, where the player picks the
 * destination, is the game's own picture shown on the panel (Panel_ShowsGame).
 *
 * The map is the game's map screen (MapScreen_DrawMap and
 * MapScreen_UpdatePlayerMarker in menu/map_screen.c) drawn again into
 * memory of the platform's own: the same cells, edges, colours, completion
 * text and blinking marker, at the same positions, updated whenever the
 * visited cells, the map items or the broken walls change and as the
 * player moves. The game's VRAM, registers and state are only read.
 *
 * The picture is 240x160 GBA colours; the backend converts the changed
 * part (Panel_TakeChanges). */
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "dev.h"
#include "screens.h"
#include "panel.h"
#include "bestiary_page.h"
#include "gba.h"
#include "gba/keys.h"
#include "structs/ewram.h"
#include "structs/entity_template.h"
#include "constants/main.h"
#include "constants/areas.h"
#include "constants/castle_map.h"
#include "constants/item_ids.h"
#include "data/castle_map.h"
#include "data/graphics.h"
#include "data/debug_font.h"

/* game functions that only read the state */
s32 GetAreaFromMapPosition(s32 xOffset, s32 yOffset);
s16 GetEntityRoomXPositionInteger(struct EwramData_EntityData *entity);
s16 GetEntityRoomYPositionInteger(struct EwramData_EntityData *entity);
s32 GameFlag_GetMask(s32 flag);
s32 GameFlag_FindMapCoordinate(s32 x, s32 y);
s32 Map_GetCompletionTenths(struct GameState *gameState, s32 unused);
extern u8 sMapScreenExcludedCells[][2];
uint16_t Sqrt(uint32_t num);    /* BIOS (bios.c) */

/* in-game sub-modes (GameModeInGameUpdate): normal play, the warp room's
 * choice of destination (WarpMenu_Update, menu/map_screen.c) */
#define SUBMODE_PLAY 1
#define SUBMODE_WARP 7

uint16_t gPanelPictures[PANEL_PICTURES][GBA_W * GBA_H];

#define MAP_PICTURE gPanelPictures[PANEL_MAP]

static int sMode = PANEL_MAP;
static int sChanges[PANEL_PICTURES][4];    /* changes not taken yet: x0, y0, x1, y1 */
static unsigned sPrevKeys;
static int sLastEnemy = -1;

static void Changed(int pic, int x0, int y0, int x1, int y1)
{
    int *c = sChanges[pic];

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > GBA_W) x1 = GBA_W;
    if (y1 > GBA_H) y1 = GBA_H;
    if (x0 >= x1 || y0 >= y1)
        return;
    if (c[0] >= c[2]) {
        c[0] = x0, c[1] = y0, c[2] = x1, c[3] = y1;
    } else {
        if (x0 < c[0]) c[0] = x0;
        if (y0 < c[1]) c[1] = y0;
        if (x1 > c[2]) c[2] = x1;
        if (y1 > c[3]) c[3] = y1;
    }
}

int Panel_TakeChanges(int pic, int *x0, int *y0, int *x1, int *y1)
{
    int *c = sChanges[pic];

    if (c[0] >= c[2])
        return 0;
    *x0 = c[0], *y0 = c[1], *x1 = c[2], *y1 = c[3];
    c[0] = c[2] = 0;
    return 1;
}


static int GameStateValid(void)
{
    return (uintptr_t)gEwramData >= 0x02000000 && (uintptr_t)gEwramData < 0x02040000;
}

static int InPlay(void)
{
    return GameStateValid() && gEwramData->gameMode == GAME_MODE_IN_GAME
           && gEwramData->gameState.subMode == SUBMODE_PLAY;
}

/* Julius Mode has no pause menu, so no bestiary either, and the game records
 * no defeated enemies in it: every page would be the empty one. */
static int HasBestiary(void)
{
    return gEwramData->playerStatus.currentCharacter == 0;
}

/* Boss Rush is played outside the castle: its map has no cells. */
static int HasMap(void)
{
    return !gEwramData->gameState.bossRushMode;
}

/* From the frame in which the warp room opens its map (blacked out at
 * once, WarpMenu_Open) to the frame after it has faded out (the room's
 * graphics back; the frame that leaves the sub-mode shows the room again
 * or starts the jump): the game screen shows the last frame of play. */
int Panel_ShowsGame(void)
{
    return gScreenLayout.dual && GameStateValid() && gEwramData->gameMode == GAME_MODE_IN_GAME
           && gEwramData->gameState.subMode == SUBMODE_WARP;
}

/* In-game sub-modes that show the castle being played (GameModeInGameUpdate):
 * the fade in after loading (0), play (1, also while the area name banner or
 * a soul's message holds the game - the room stays on screen), the player's
 * death before the game over screen (2), the room transitions (3, 5) and the
 * warp jump's fade (8). Not: the map screen (4), the pause menu and its pages
 * (6), the warp room's map (7), the shop (9), the credits (10), link play. */
int Panel_InGameplay(void)
{
    if (!GameStateValid() || gEwramData->gameMode != GAME_MODE_IN_GAME)
        return 0;
    switch (gEwramData->gameState.subMode) {
    case 0: case 1: case 2: case 3: case 5: case 8:
        return 1;
    default:
        return 0;
    }
}

int Panel_BgScroll(int bg, int *mode, int *w, int *h)
{
    const struct BgLayerState *l;

    if (bg < 0 || bg > 3 || !GameStateValid() || gEwramData->gameMode != GAME_MODE_IN_GAME)
        return 0;
    l = &gEwramData->bgInfo[bg];
    *mode = l->scrollMode;
    *w = l->pixelWidth;
    *h = l->pixelHeight;
    return 1;
}

unsigned Panel_FilterKeys(unsigned keys)
{
    unsigned pressed = keys & ~sPrevKeys;

    sPrevKeys = keys;
    if (!gScreenLayout.dual || !InPlay())
        return keys;
    if ((keys & SOFT_RESET_KEYS) == SOFT_RESET_KEYS)
        return keys;            /* the game's reset (SoftReset, bios.c) */
    if ((pressed & KEY_SELECT) && HasBestiary() && HasMap()) {
        sMode = sMode == PANEL_MAP ? PANEL_BESTIARY : PANEL_MAP;
        Platform_Log("panel: %s", sMode == PANEL_MAP ? "map" : "bestiary");
    }
    return keys & ~KEY_SELECT;
}

void Panel_Reset(void)
{
    sMode = PANEL_MAP;
    sLastEnemy = -1;
}

void Platform_EnemyHit(int enemyId)
{
    sLastEnemy = enemyId;
}

/* ---- the map screen ----
 * BG0 of the map screen: tiles 0-0x2FF hold the map (cell (x, y) is 4x4
 * pixels of tile 0x22 + (x >> 1) + (y >> 1) * 32), tiles 0x300- the debug
 * font; the tilemap is tile n at position n, but for the completion text
 * in row 1; horizontal offset 2. */

#define MAP_FONT_TILE 0x300

static u16 sMapTiles[0x6000 / 2];
static u16 sMapText[6];                 /* tilemap row 1, columns 24-29 */
static u16 sMapBase[GBA_W * GBA_H];     /* the map without the marker */
static u16 sMapColours[16];
static struct MapCellBits sMapCells[2][40];     /* gameState.mapCells when drawn */
static u32 sMapFlags[8];                /* gameState.gameFlags, gameFlagsTail (broken walls) */
static u8 sMapItems[3];
static int sMapNoCells = -1;            /* Chaotic Realm or boss rush: no cells */
static int sMarkerX0, sMarkerY0, sMarkerX1, sMarkerY1;     /* marker area in the map picture */
static s32 sMarkerKey = -1;

static u16 *CellTileAddress(s32 tile, s32 x, s32 y)
{
    return sMapTiles + ((tile + 0x22) << 4) + ((y & 1) << 3) + (x & 1);
}

/* MapScreen_DrawCellTopEdge */
static void DrawCellTopEdge(s32 x, s32 y, s32 color, s32 border, s32 edge)
{
    s32 current, pattern = 0, tile;
    u16 *pixel;

    if (sMapCellRoomInfo[(y << 6) + x] == MAP_CELL_EMPTY)
        color = 0;
    tile = (x >> 1) + ((y >> 1) << 5);
    edge >>= 2;
    if (edge == MAP_EDGE_BREAKABLE_WALL)
        edge = GameFlag_GetMask(GameFlag_FindMapCoordinate(x, y)) ? MAP_EDGE_DOOR : MAP_EDGE_WALL;
    switch (edge) {
    case MAP_EDGE_OPEN:
        pattern = (color << 4) | (color << 8) | (color << 12);
        break;
    case MAP_EDGE_DOOR:
        pattern = 0xBBB0;
        break;
    case MAP_EDGE_WALL:
        pattern = (border << 4) | (border << 8) | (border << 12);
        break;
    }
    pixel = CellTileAddress(tile, x, y);
    current = *pixel & 0xF;
    if (current == border || (edge & 2))
        *pixel = pattern | border;
    else
        *pixel = pattern | current;
    if (edge & 2) {
        tile = ((x + 1) >> 1) + ((y >> 1) << 5);
        pixel = CellTileAddress(tile, x + 1, y);
        *pixel = (*pixel & 0xFFF0) | border;
    }
}

/* MapScreen_DrawCellLeftEdge */
static void DrawCellLeftEdge(s32 x, s32 y, s32 color, s32 border, s32 edge)
{
    s32 current, value, i, tile, below;
    u16 *pixel;

    if (sMapCellRoomInfo[(y << 6) + x] == MAP_CELL_EMPTY)
        color = 0;
    edge &= 3;
    if (edge == MAP_EDGE_BREAKABLE_WALL)
        edge = GameFlag_GetMask(GameFlag_FindMapCoordinate(x, -y)) ? MAP_EDGE_DOOR : MAP_EDGE_WALL;
    tile = (x >> 1) + ((y >> 1) << 5);
    pixel = CellTileAddress(tile, x, y);
    for (i = 0; i < 4; i++) {
        current = *pixel & 0xF;
        if (edge == MAP_EDGE_DOOR)
            value = 0xB;
        else if (i == 0)
            value = (edge & 2) || current == 5 ? border : color;
        else if (i == 2)
            value = edge == MAP_EDGE_WALL ? border : color;
        else
            value = (edge & 2) ? border : color;
        if (current != border)
            *pixel = (*pixel & 0xFFF0) | value;
        pixel += 2;
    }
    tile = (x >> 1) + (((y + 1) >> 1) << 5);
    pixel = CellTileAddress(tile, x, y + 1);
    below = *pixel & 0xF;
    if (below)
        value = below == 5 || below == 1 ? border : color;
    else
        value = (edge & 2) ? border : color;
    *pixel = (*pixel & 0xFFF0) | value;
}

static s32 CellEdges(s32 x, s32 y, int low)
{
    s32 edges = sMapCellEdges[(y << 5) + (x >> 1)];
    return low ? edges & 0xF : edges >> 4;
}

/* MapScreen_DrawCell */
static void DrawCell(s32 x, s32 y, s32 color)
{
    s32 border = color == 4 ? 5 : 1, i, fill;
    u16 *pixels = CellTileAddress((x >> 1) + ((y >> 1) << 5), x, y);

    fill = color | (color << 4) | (color << 8) | (color << 12);
    for (i = 1; i < 4; i++)
        pixels[i * 2] = fill;
    DrawCellTopEdge(x, y, color, border, CellEdges(x, y, x & 1));
    DrawCellLeftEdge(x, y, color, border, CellEdges(x, y, x & 1));
    DrawCellTopEdge(x, y + 1, color, border, CellEdges(x, y + 1, x & 1));
    /* the left edge of the cell to the right: the other nibble of the byte of x + 1 */
    {
        s32 edges = sMapCellEdges[((x + 1) >> 1) + (y << 5)];
        DrawCellLeftEdge(x + 1, y, color, border, !(x & 1) ? edges & 0xF : edges >> 4);
    }
}

static int CellNotExcluded(s32 x, s32 y)
{
    s32 i;
    for (i = 0; sMapScreenExcludedCells[i][0] != 0; i++)
        if (x == sMapScreenExcludedCells[i][0] && y == sMapScreenExcludedCells[i][1])
            return 0;
    return 1;
}

/* The player's place in the room. The pause menu and the shop set BG 1's
 * scroll to 0 for their own pages and put the room's back when they close:
 * meanwhile the last place of play stays. */
static s16 sPlayerRoomX, sPlayerRoomY;

static void TakePlayerPlace(int first)
{
    struct EwramData_EntityData *player = gEwramData->playerState.player;

    if (!first && !Panel_InGameplay())
        return;
    sPlayerRoomX = GetEntityRoomXPositionInteger(player);
    sPlayerRoomY = GetEntityRoomYPositionInteger(player);
}

static int PlayerArea(void)
{
    return GetAreaFromMapPosition(sPlayerRoomX, sPlayerRoomY);
}

/* MapScreen_DrawMap: the cells and the completion text. */
static void DrawMapTiles(int noCells)
{
    struct GameState *gameState = &gEwramData->gameState;
    const u8 *inventory = gEwramData->playerStatus.itemInventory;
    s32 i, j, tenths, value, k;

    memset(sMapTiles, 0, sizeof(sMapTiles));
    /* Map_DrawCompletion: "ddd.d%", unused leading digits are tile 0x20 */
    tenths = Map_GetCompletionTenths(gameState, gameState->mapVariant);
    value = tenths / 10;
    for (k = 2; k >= 0; k--) {
        sMapText[k] = (k == 2 || value) ? MAP_FONT_TILE + '0' + value % 10 : 0x20;
        value /= 10;
    }
    sMapText[3] = MAP_FONT_TILE + '.';
    sMapText[4] = MAP_FONT_TILE + '0' + tenths % 10;
    sMapText[5] = MAP_FONT_TILE + '%';
    if (noCells)
        return;

    for (i = 0; i < 35; i++) {
        for (j = 0; j < 64; j++) {
            s32 cell = sMapCellRoomInfo[j + (i << 6)], area;
            if (cell == MAP_CELL_EMPTY)
                continue;
            area = MAP_CELL_AREA(cell);
            if (gameState->mapCells[j >> 5][i].visited & (1 << (j & 0x1F))) {
                DrawCell(j, i, 4);
            } else if (CellNotExcluded(j, i)
                       && ((inventory[ITEM_ID_CASTLE_MAP_1] && (area == AREA_CORRIDOR || area == AREA_CHAPEL))
                           || (inventory[ITEM_ID_CASTLE_MAP_2] && area == AREA_DANCE_HALL)
                           || (inventory[ITEM_ID_CASTLE_MAP_3] && area == AREA_GARDEN))) {
                DrawCell(j, i, 4);
            }
        }
    }
    for (i = 0; i < 35; i++) {
        for (j = 0; j < 64; j++) {
            s32 cell = sMapCellRoomInfo[(i << 6) + j];
            if (cell == MAP_CELL_EMPTY)
                continue;
            if (gameState->mapCells[j >> 5][i].visitedThisRun & (1 << (j & 0x1F)))
                DrawCell(j, i, (cell & MAP_CELL_SAVE) ? 2 : (cell & MAP_CELL_WARP) ? 3 : 9);
        }
    }
}

/* BG0 (no blending) in [x0, x1) x [y0, y1) into sMapBase and the map picture
 * (the marker is drawn again afterwards). */
static void RenderMap(int x0, int y0, int x1, int y1)
{
    const u8 *pal = sMapScreenBgPalette;
    int x, y, i;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > GBA_W) x1 = GBA_W;
    if (y1 > GBA_H) y1 = GBA_H;
    for (i = 0; i < 16; i++)
        sMapColours[i] = (u16)(pal[4 + 2 * i] | pal[5 + 2 * i] << 8);
    for (y = y0; y < y1; y++) {
        u16 *base = sMapBase + y * GBA_W, *pic = MAP_PICTURE + y * GBA_W;
        int row = y >> 3;

        /* a tile row (8 pixels, 4 bits each) at a time */
        for (x = x0; x < x1;) {
            int bx = (x + 2) & 255, col = bx >> 3, tile = row * 32 + col, b;
            const u8 *data;
            u32 bits;

            if (row == 1 && col >= 24 && col < 30)
                tile = sMapText[col - 24];
            data = (tile >= MAP_FONT_TILE ? sDebugFontTiles + (tile - MAP_FONT_TILE) * 32
                                          : (const u8 *)sMapTiles + tile * 32) + (y & 7) * 4;
            bits = (u32)data[0] | (u32)data[1] << 8 | (u32)data[2] << 16 | (u32)data[3] << 24;
            for (b = bx & 7; b < 8 && x < x1; b++, x++)
                base[x] = pic[x] = sMapColours[bits >> (b * 4) & 15];
        }
    }
    Changed(PANEL_MAP, x0, y0, x1, y1);
}

static u16 Brighten(u16 c, int evy)
{
    int r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
    r += (31 - r) * evy >> 4;
    g += (31 - g) * evy >> 4;
    b += (31 - b) * evy >> 4;
    return (u16)(r | g << 5 | b << 10);
}

/* MapScreen_UpdatePlayerMarker: window 1 is a circle around the player's
 * cell, brightened by BLDY inside; it shrinks and brightens every 4
 * frames. Draws the marker over the base picture. */
static void UpdateMarker(int redraw)
{
    struct GameState *gameState = &gEwramData->gameState;
    s32 cx = 0, cy = 0, radius = 0, evy = 0, key = 0, phase, top, bottom, line, y;

    if (PlayerArea() != AREA_REALM && !gEwramData->gameState.bossRushMode) {
        cx = (gameState->roomMapXPos + (sPlayerRoomX >> 8) + 4) * 4;
        cy = ((gameState->roomMapYPos + (sPlayerRoomY >> 8) + 2) * 4) + 2;
        /* the game's frame has counted itself already (AgbMain) */
        phase = (u16)(gEwramData->frameCounter - 1) >> 2;
        radius = 0x10 - (phase & 0xF);
        if ((gameState->mapVariant == 1 && gameState->roomMapFlag) || (gameState->mapVariant == 3 && !gameState->roomMapFlag))
            evy = 0;
        else
            evy = (phase & 0xF) + 1;
        key = 1 | (cx & 0x3FF) << 1 | (cy & 0x3FF) << 11 | radius << 21 | evy << 26;
    }
    if (!redraw && key == sMarkerKey)
        return;
    /* the old marker goes */
    for (y = sMarkerY0; y < sMarkerY1; y++)
        memcpy(MAP_PICTURE + y * GBA_W + sMarkerX0, sMapBase + y * GBA_W + sMarkerX0,
               (size_t)(sMarkerX1 - sMarkerX0) * 2);
    Changed(PANEL_MAP, sMarkerX0, sMarkerY0, sMarkerX1, sMarkerY1);
    sMarkerKey = key;
    sMarkerX0 = sMarkerY0 = sMarkerX1 = sMarkerY1 = 0;
    if (!key || !evy)
        return;
    /* Window1_SetCircle */
    top = cy - radius < 0 ? 0 : cy - radius;
    bottom = cy + radius + 1 > GBA_H ? GBA_H : cy + radius + 1;
    if (evy > 16)
        evy = 16;
    sMarkerX0 = GBA_W, sMarkerX1 = 0;
    for (line = top; line < bottom; line++) {
        u16 half = (u16)(Sqrt((uint32_t)((radius * radius) - ((cy - line) * (cy - line))) << 8) >> 4);
        s32 left = cx - half < 0 ? 0 : cx - half, right = cx + half + 1 > GBA_W ? GBA_W : cx + half + 1, x;
        for (x = left; x < right; x++)
            MAP_PICTURE[line * GBA_W + x] = Brighten(sMapBase[line * GBA_W + x], evy);
        if (left < sMarkerX0) sMarkerX0 = left;
        if (right > sMarkerX1) sMarkerX1 = right;
    }
    if (sMarkerX0 >= sMarkerX1) {
        sMarkerX0 = sMarkerX1 = 0;
        return;
    }
    sMarkerY0 = top, sMarkerY1 = bottom;
    Changed(PANEL_MAP, sMarkerX0, sMarkerY0, sMarkerX1, sMarkerY1);
}

/* Screen position of map cell (x, y): tile 0x22 is at (16, 8), offset 2. */
#define CELL_SCREEN_X(x) ((x) * 4 + 14)
#define CELL_SCREEN_Y(y) ((y) * 4 + 8)
/* The map is drawn again when what it shows changes: all of it for a new
 * map item, a broken wall, the Chaotic Realm or the first time in a game,
 * otherwise only around the cells visited since (a cell draws into its
 * neighbours' edges) and the completion text. Kept up to date during play
 * also while the bestiary is shown. */
static int sMapDrawn;

static void UpdateMap(void)
{
    struct GameState *gameState = &gEwramData->gameState;
    const u8 *inventory = gEwramData->playerStatus.itemInventory;
    int redraw = !sMapDrawn, noCells, x0 = 64, y0 = 40, x1 = -1, y1 = -1, h, y;

    TakePlayerPlace(redraw);
    noCells = PlayerArea() == AREA_REALM || gameState->bossRushMode;
    if (redraw || noCells != sMapNoCells || memcmp(sMapItems, inventory + ITEM_ID_CASTLE_MAP_1, 3)
        || memcmp(sMapFlags, gameState->gameFlags, sizeof(sMapFlags))) {
        x0 = 0, y0 = 0, x1 = 63, y1 = 39;
    } else if (memcmp(sMapCells, gameState->mapCells, sizeof(sMapCells))) {
        for (h = 0; h < 2; h++) {
            for (y = 0; y < 40; y++) {
                u32 d = (sMapCells[h][y].visited ^ gameState->mapCells[h][y].visited)
                        | (sMapCells[h][y].visitedThisRun ^ gameState->mapCells[h][y].visitedThisRun);
                if (!d)
                    continue;
                if (h * 32 + __builtin_ctz(d) < x0) x0 = h * 32 + __builtin_ctz(d);
                if (h * 32 + 31 - __builtin_clz(d) > x1) x1 = h * 32 + 31 - __builtin_clz(d);
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    if (x1 >= 0) {
        u16 text[6];
        memcpy(sMapCells, gameState->mapCells, sizeof(sMapCells));
        memcpy(sMapFlags, gameState->gameFlags, sizeof(sMapFlags));
        memcpy(sMapItems, inventory + ITEM_ID_CASTLE_MAP_1, 3);
        sMapNoCells = noCells;
        memcpy(text, sMapText, sizeof(text));
        DrawMapTiles(noCells);
        if (x0 == 0 && y0 == 0 && x1 == 63 && y1 == 39)
            RenderMap(0, 0, GBA_W, GBA_H);
        else
            RenderMap(CELL_SCREEN_X(x0) - 4, CELL_SCREEN_Y(y0) - 4, CELL_SCREEN_X(x1) + 8, CELL_SCREEN_Y(y1) + 8);
        if (memcmp(text, sMapText, sizeof(text)))
            RenderMap(24 * 8 - 2, 8, 30 * 8 - 2, 16);
        redraw = 1;
    }
    sMapDrawn = 1;
    UpdateMarker(redraw);
}

/* ---- the title logo ----
 * The title screen with its menu (GameModeTitleScreenUpdate, stage 8):
 * the logo and the moon are backgrounds, the shade around the moon, the
 * menu and the copyright line are sprites. Rendered without the menu and
 * the copyright once the background palette has faded in from white (32
 * frames of the 600-frame idle timer), whether the intro played or was
 * skipped; if the menu is left sooner, from the first frame of the fade
 * out (stage 9, still unfaded). The software renderer draws it a few lines
 * per frame (gfx.c), starting the frame after the scene is copied
 * (Gfx_PictureStart decodes the BG tiles, which is not cheap); it is the same
 * on every visit, so it is taken once. The fade out lasts 33 frames (BLDY
 * reaches 16 at timer 32), so the same 10 lines per frame finish in time
 * there too: 32 lines per frame on top of the start cost a V-blank on a New
 * 3DS (8.7 ms in one frame, A pressed on the title menu before it had faded
 * in). */

#define TITLE_STAGE_MENU 8
#define TITLE_STAGE_LEAVE 9
#define TITLE_IDLE_FRAMES 600
#define TITLE_FADE_FRAMES 40
#define TITLE_MENU_TOP 120     /* the menu and the copyright line: sprites from line 124 */
#define LOGO_LINES 10          /* lines per frame (16 frames) */

int Gfx_PictureStart(uint16_t *pic, int spriteLimit);
int Gfx_PictureStep(int lines);

static int sLogoValid, sLogoUnderWay, sLogoTried, sLogoLine;

static void TakeLogo(void)
{
    int stage, r, n = LOGO_LINES;

    if (sLogoValid)
        return;
    if (gEwramData->gameMode != GAME_MODE_TITLE_SCREEN) {
        sLogoTried = 0;
        sLogoUnderWay = 0;
        return;
    }
    stage = gEwramData->gameModeUpdateStage;
    if (!sLogoUnderWay) {
        if (sLogoTried)
            return;
        if (!(stage == TITLE_STAGE_MENU && gEwramData->gameModeTimer <= TITLE_IDLE_FRAMES - TITLE_FADE_FRAMES)
            && !(stage == TITLE_STAGE_LEAVE && gEwramData->gameModeTimer <= 1))
            return;
        sLogoTried = 1;     /* one try per visit */
        if (!Gfx_PictureStart(gPanelPictures[PANEL_LOGO], TITLE_MENU_TOP))
            return;
        sLogoUnderWay = 1;
        sLogoLine = 0;
        return;     /* the first lines next frame, not on top of the start */
    }
    r = Gfx_PictureStep(n);
    if (r >= 0) {
        /* its texture follows line by line (shown once finished) */
        Changed(PANEL_LOGO, 0, sLogoLine, GBA_W, sLogoLine + n);
        sLogoLine += n;
    }
    if (r) {
        sLogoUnderWay = 0;
        sLogoValid = r > 0;
    }
}

/* ---- the bestiary ----
 * The page of the enemy hit last, as the game's own bestiary shows it
 * (bestiary_page.c), made in the CPU's idle time; made again when what it
 * shows of the game's state changes (struct Page: a drop found, the soul
 * taken). An enemy not defeated yet (the game shows no page for it) and no
 * enemy hit yet: the empty page with a question mark where the picture of
 * the enemy would be. */

/* the picture's window of the page (its inside) */
#define PREVIEW_X0 18
#define PREVIEW_Y0 21
#define PREVIEW_X1 112
#define PREVIEW_Y1 91
#define PREVIEW_SCALE 4

s32 Bestiary_IsEnemyDefeated(s32 id);
u8 SoulInventory_GetSoulTotal(s32 soulType, s32 soulIndex);
const struct EntityTemplate *Rando_Enemy(s32 id);  /* the seed's drops and souls */

/* What a page shows. */
struct Page {
    int enemy;              /* -1: the empty page */
    int drops[2], soul;     /* the enemy's, in this game */
    int found;              /* 1, 2: the drops found, 4: the soul owned */
};

static struct Page sShown = { -2 }, sMaking = { -2 };
static u16 sPicture[GBA_W * GBA_H];     /* the page being made */

/* 5x7 cells (the debug font of the map has no question mark), white with a
 * black outline, centred in the preview window. */
static void DrawQuestionMark(u16 *pic)
{
    static const char *const glyph[7] = { ".###.", "#...#", "....#", "...#.", "..#..", ".....", "..#.." };
    const int scale = PREVIEW_SCALE;
    int x0 = (PREVIEW_X0 + PREVIEW_X1 - 5 * scale) / 2, y0 = (PREVIEW_Y0 + PREVIEW_Y1 - 7 * scale) / 2, x, y, dx, dy;

    for (y = -1; y <= 7 * scale; y++)
        for (x = -1; x <= 5 * scale; x++) {
            int on = 0, near = 0;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int gx = x + dx, gy = y + dy, set = gx >= 0 && gy >= 0 && gx < 5 * scale && gy < 7 * scale
                        && glyph[gy / scale][gx / scale] == '#';
                    if (set && !dx && !dy)
                        on = 1;
                    near |= set;
                }
            if (on)
                pic[(y0 + y) * GBA_W + x0 + x] = 0x7FFF;
            else if (near)
                pic[(y0 + y) * GBA_W + x0 + x] = 0;
        }
}

/* The page to show now. */
static struct Page WantedPage(void)
{
    const struct PlayerStatus *ps = &gEwramData->playerStatus;
    const struct EntityTemplate *e;
    struct Page p = { -1 };

    if (sLastEnemy < 0 && Dev_Env("CVAOS_PANEL_ENEMY"))
        sLastEnemy = atoi(Dev_Env("CVAOS_PANEL_ENEMY"));    /* testing without a fight */
    if (sLastEnemy < 0 || sLastEnemy >= BESTIARY_ENEMIES
        || (!Bestiary_IsEnemyDefeated(sLastEnemy) && !Dev_Env("CVAOS_PANEL_FORCE")))
        return p;
    p.enemy = sLastEnemy;
    e = Rando_Enemy(p.enemy);
    p.drops[0] = e->dropItem0;
    p.drops[1] = e->dropItem1;
    p.soul = e->soulType << 8 | e->soulIndex;
    p.found = (ps->enemyDropFlags[0][p.enemy >> 5] >> (p.enemy & 31) & 1)
              | (ps->enemyDropFlags[1][p.enemy >> 5] >> (p.enemy & 31) & 1) << 1
              | (e->soulIndex && SoulInventory_GetSoulTotal(e->soulType, e->soulIndex - 1)) << 2;
    return p;
}

static int SamePage(const struct Page *a, const struct Page *b)
{
    return !memcmp(a, b, sizeof(*a));       /* (ints only: no padding) */
}

void Panel_Idle(int timed, uint64_t deadline)
{
    struct Page want;

    if (!gScreenLayout.dual || !InPlay() || !HasBestiary())
        return;
    want = WantedPage();
    if (BestiaryPage_Busy() ? !SamePage(&want, &sMaking) : !SamePage(&want, &sShown)) {
        sMaking = want;
        BestiaryPage_Start(want.enemy, sPicture);
    }
    if (!BestiaryPage_Step(timed, deadline))
        return;
    if (sMaking.enemy < 0)
        DrawQuestionMark(sPicture);
    memcpy(gPanelPictures[PANEL_BESTIARY], sPicture, sizeof(sPicture));
    Changed(PANEL_BESTIARY, 0, 0, GBA_W, GBA_H);
    sShown = sMaking;
}

/* The first frames of a game (a save loaded, a new game, back from the game
 * over screen) keep the logo: the first one also loads the room - its whole
 * layers converted, its graphics decompressed - and the panel's first map
 * and bestiary pictures (drawn whole and uploaded whole) on top of it cost
 * a V-blank on a New 3DS (17.1 ms). The game fades in from black then. */
#define PLAY_START_FRAMES 2
static int sPlayStartWait;

int Panel_Update(void)
{
    if (!GameStateValid())
        return -1;
    TakeLogo();
    if (gEwramData->gameMode != GAME_MODE_IN_GAME || !gEwramData->playerState.player) {
        sMapDrawn = 0;      /* a new game: the map again */
        sPlayStartWait = PLAY_START_FRAMES;
        return sLogoValid ? PANEL_LOGO : -1;
    }
    if (sPlayStartWait > 0) {
        sPlayStartWait--;
        return sLogoValid ? PANEL_LOGO : -1;
    }
    UpdateMap();
    if (HasBestiary() && HasMap())
        return sMode;
    if (HasBestiary())
        return PANEL_BESTIARY;
    return HasMap() ? PANEL_MAP : sLogoValid ? PANEL_LOGO : -1;
}
