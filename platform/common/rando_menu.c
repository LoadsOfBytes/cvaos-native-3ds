/* The title menu's additions: the port's version, and the randomizer's menu:
 * RANDOMIZER as the second entry of the title menu
 * (GAME START / RANDOMIZER / SOUL TRADE); it opens GAME START's main menu
 * with the RANDOMIZER page (seed and settings) in place of its choice, then
 * Select Data, where a file holding a game can be overwritten by the new one.
 *
 * The title entries are pre-drawn word sprites (sTitleMenuFrames); there is
 * none for RANDOMIZER. Its letters (N, I, Z drawn in the style of the
 * others) are put into free OBJ tiles (1008-1017, the last row of the 2D
 * tile map) and three free OAM entries (125-127) at the frame boundary,
 * after the game's copy of its OAM (Rando_FrameOverlay, frame.c): an
 * ordinary sprite of the picture, with the menu's palettes 11 (lit) and 12,
 * colour 15 the body and 12 the edge as in the game's entries.
 *
 * TitleScreenMenu_Update and TitleScreenMenu_Draw (game_modes.c) are
 * replaced (overrides.txt) by the versions below: the same, with the extra
 * row in the main list. The entity's cursor stays the game's entry (the
 * title screen picks the next game mode from it): RANDOMIZER is entry 0,
 * GAME START's main menu, with the menu mode flag set. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rando.h"
#include "options.h"
#include "structs/ewram.h"
#include "gba/keys.h"
#include "constants/songs.h"
#include "platform.h"
#include "dev.h"
#include "version.h"

extern u8 sTitleMenuFrames[];
s32 Sprite_Draw(struct EwramData_EntityData *entity);
s32 Mod(s32 a, s32 b);
void PlaySong(u16 song);

static int sDisp;        /* the row of the cursor, RANDOMIZER counted */
static int sMenuMode;    /* RANDOMIZER chosen: the next new game is a randomizer one */
static char sSeed[9];    /* the page's seed word (A .. Z) */
static int sWordX, sWordY, sWordLit;    /* the RANDOMIZER word */
static int sTitleFrames;                /* > 0: the title menu is shown: the word and the version drawn */
#define WORD_HIDDEN 1000                /* sWordX: not in the list shown */

/* ---- the RANDOMIZER word ---- */

static const char *const sLetters[][7] = {
    { "R", "#####.", "##..##", "##..##", "#####.", "##..##", "##..##" },
    { "A", ".####.", "##..##", "##..##", "######", "##..##", "##..##" },
    { "N", "##..##", "###.##", "######", "##.###", "##..##", "##..##" },
    { "D", "#####.", "##..##", "##..##", "##..##", "##..##", "#####." },
    { "O", ".####.", "##..##", "##..##", "##..##", "##..##", ".####." },
    { "M", "##...##", "###.###", "##.#.##", "##...##", "##...##", "##...##" },
    { "I", "####", ".##.", ".##.", ".##.", ".##.", "####" },
    { "Z", "######", "...##.", "..##..", ".##...", "##....", "######" },
    { "E", "#####", "##...", "#####", "##...", "##...", "#####" },
};

#define WORD_W 80
#define WORD_TILE 1008
static u8 sWord[8][WORD_W];   /* colour indices */
static int sWordWidth;

static void BuildWord(void)
{
    static const char word[] = "RANDOMIZER";
    u8 ink[8][WORD_W];
    int x = 1, i, r, c, dx, dy;
    memset(ink, 0, sizeof(ink));
    memset(sWord, 0, sizeof(sWord));
    for (i = 0; word[i]; i++) {
        unsigned k;
        for (k = 0; k < sizeof(sLetters) / sizeof(sLetters[0]); k++)
            if (sLetters[k][0][0] == word[i])
                break;
        for (r = 0; r < 6; r++)
            for (c = 0; sLetters[k][1 + r][c]; c++)
                if (sLetters[k][1 + r][c] == '#')
                    ink[1 + r][x + c] = 1;
        x += (int)strlen(sLetters[k][1]) + 1;
    }
    sWordWidth = x;   /* the last gap is the right edge column */
    for (r = 0; r < 8; r++)
        for (c = 0; c < WORD_W; c++) {
            if (ink[r][c]) {
                sWord[r][c] = 15;
                continue;
            }
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++)
                    if ((dx == 0) != (dy == 0) && r + dy >= 0 && r + dy < 8 && c + dx >= 0 && c + dx < WORD_W
                        && ink[r + dy][c + dx])
                        sWord[r][c] = 12;
        }
}

/* ---- the RANDO tag on Select Data ----
 * Under the name in the summary panel of a slot with a randomizer record
 * (Rando_SlotTag from MainMenu_DrawSlotList, every frame the slot list is
 * shown): "RANDO" in the game's 8-pixel font (sText8Font, as the area
 * name under it), yellow with a dark shadow from the menu's OBJ palette 14
 * (colours 10, f8d040, and 1), in free OBJ tiles 976-979 and the free OAM
 * entry 127, priority 0 (over the panel). */

/* the game's tables (decomp/include/data/engine_data.h, not on the
 * platform's include path) */
extern struct { u8 sourceBitSkip, width, unused[2]; } sText8GlyphMetrics[];
extern u8 sText8Font[][0xA];

#define TAG_TILE 976
static int sTagX, sTagY, sTagFrames;

/* text in the game's 8-pixel font, in colours ink and shadow, into the OBJ
 * tiles from tile on (a row of n); returns its width */
static int DrawText8(const char *text, unsigned tile, int n, int ink, int shadow)
{
    u8 pix[8][8 * 8];
    u8 *vram = (u8 *)0x06010000;
    int x = 0, i, r, c;
    memset(pix, 0, sizeof(pix));
    for (; *text; text++) {
        int g = *text - 0x20;
        int skip = sText8GlyphMetrics[g].sourceBitSkip, w = sText8GlyphMetrics[g].width;
        for (r = 0; r < 8; r++) {
            u8 bits = (u8)(sText8Font[g][r] << skip);
            for (c = 0; c < w; c++)
                if ((bits >> (7 - c)) & 1 && x + c < 8 * n - 1 && r < 7) {
                    pix[r][x + c] = (u8)ink;
                    if (!pix[r + 1][x + c + 1])
                        pix[r + 1][x + c + 1] = (u8)shadow;
                }
        }
        x += w;
    }
    /* the renderer compares only the VRAM blocks marked written (dma.c) */
    Scene_VramMark(0x06010000 + 32 * tile, 32 * n);
    for (i = 0; i < n; i++)
        for (r = 0; r < 8; r++)
            for (c = 0; c < 8; c += 2)
                vram[32 * (tile + i) + 4 * r + c / 2] = (u8)(pix[r][8 * i + c] | pix[r][8 * i + c + 1] << 4);
    return x;
}

static void DrawTag(volatile u16 *oam)
{
    int x = DrawText8("RANDO", TAG_TILE, 4, 10, 1);
    if (oam[4 * 127] != 0 || (oam[4 * 127 + 1] & 0x1FF) != 0x1E0)
        return;   /* taken: the game uses it */
    oam[4 * 127] = (u16)(0x4000 | (sTagY & 0xFF));                       /* 32x8 */
    oam[4 * 127 + 1] = (u16)(0x4000 | ((sTagX - x / 2) & 0x1FF));
    oam[4 * 127 + 2] = (u16)(TAG_TILE | 0 << 10 | 14 << 12);
}

/* the slot list is drawn (MainMenu_DrawSlotList, replacements.txt): the
 * tag when the shown slot holds data with a randomizer record */
void Rando_SlotTag(struct EwramData_EntityData *entity)
{
    char word[9];
    if (entity->ext.mainMenu.slotEmpty || entity->ext.mainMenu.cursor >= 6
        || !Rando_SlotSeed(gEwramData->gameState.currentSaveSlot, word))
        return;
    sTagX = 176;
    sTagY = 47;
    sTagFrames = 2;
}

/* moves the game's OAM entries n places down so that the first n are in
 * front (a lower entry wins); 0 when the last n are taken (left out).
 * first: the tile of the overlay's own entry 0, to see an OAM already moved
 * (the game did not copy a new one this frame) */
static int OamMakeRoom(volatile u16 *oam, int n, u16 first)
{
    int i;
    for (i = 128 - n; i < 128; i++)
        if (oam[4 * i] != 0 || (oam[4 * i + 1] & 0x1FF) != 0x1E0)
            return 0;
    for (i = ((oam[2] & 0x3FF) == first) ? -1 : 127 - n; i >= 0; i--) {
        oam[4 * (i + n)] = oam[4 * i];
        oam[4 * (i + n) + 1] = oam[4 * i + 1];
        oam[4 * (i + n) + 2] = oam[4 * i + 2];
    }
    return 1;
}

/* The version at the right end above the copyright line: in the free OBJ
 * tiles 980-987, as two sprites. */
#define VERSION_TILE 980
#define VERSION_TILES 8
#define VERSION_RIGHT 233
#define VERSION_Y 141

/* the game was reset (SoftReset, bios.c): what was drawn over its menus goes */
void Rando_MenuReset(void)
{
    sTitleFrames = sTagFrames = 0;
}

/* at the frame boundary, after the game's copy of its frame (frame.c) */
void Rando_FrameOverlay(void)
{
#ifdef CVAOS_DEV
    Rando_BookTestGive();
#endif
    if (sTagFrames > 0) {
        sTagFrames--;
        DrawTag((volatile u16 *)0x07000000);
    }

    struct {
        int x, y, palette;
        u16 tile, attr1;    /* 32x8, or 16x8 */
    } parts[5] = {
        { sWordX - sWordWidth / 2, sWordY, sWordLit ? 0xB : 0xC, WORD_TILE, 0x4000 },
        { sWordX - sWordWidth / 2 + 32, sWordY, sWordLit ? 0xB : 0xC, WORD_TILE + 4, 0x4000 },
        { sWordX - sWordWidth / 2 + 64, sWordY, sWordLit ? 0xB : 0xC, WORD_TILE + 8, 0 },
        { VERSION_RIGHT, VERSION_Y, 0xC, VERSION_TILE, 0x4000 },
        { VERSION_RIGHT + 32, VERSION_Y, 0xC, VERSION_TILE + 4, 0x4000 },
    };
    const int n = sizeof(parts) / sizeof(parts[0]);
    volatile u16 *oam = (volatile u16 *)0x07000000;
    int i, width;
    if (sTitleFrames <= 0)
        return;
    sTitleFrames--;
    {   /* the tiles every time: other screens may use them */
        u8 *vram = (u8 *)0x06010000;
        int t, r, c;
        BuildWord();
        Scene_VramMark(0x06010000 + 32 * WORD_TILE, 32 * (WORD_W / 8));
        for (t = 0; t < WORD_W / 8; t++)
            for (r = 0; r < 8; r++)
                for (c = 0; c < 8; c += 2)
                    vram[32 * (WORD_TILE + t) + 4 * r + c / 2] =
                        (u8)(sWord[r][8 * t + c] | sWord[r][8 * t + c + 1] << 4);
        width = DrawText8("v" CVAOS_VERSION_SHOWN, VERSION_TILE, VERSION_TILES, 15, 12);
        parts[3].x -= width;
        parts[4].x -= width;
    }
    /* in front: a lower OAM entry wins, and the logo's ring (64x64 sprites
     * after the menu's entries) covers the row. The game's entries move n
     * places down; the last n are free on the title screen (else these are
     * left out) */
    if (!OamMakeRoom(oam, n, WORD_TILE))
        return;
    for (i = 0; i < n; i++) {
        volatile u16 *e = oam + 4 * i;
        int hidden = parts[i].x < -32 || parts[i].x >= 240;
        e[0] = (u16)(hidden ? 0 : 0x4000 | (parts[i].y & 0xFF));
        e[1] = (u16)(hidden ? 0x1E0 : parts[i].attr1 | (parts[i].x & 0x1FF));
        e[2] = (u16)(parts[i].tile | 2 << 10 | parts[i].palette << 12);
    }
}

/* ---- the title menu ---- */

void Rando_TitleMenuCreated(void)
{
    sDisp = 0;
    sMenuMode = 0;
    sSeed[0] = 0;   /* a new random seed when the page opens */
}

/* the game's entry of row r of the list shown (-1: RANDOMIZER) */
static int RowEntry(struct EwramData_EntityData *entity, int r)
{
    if (entity->ext.titleMenu.first != 0)
        return entity->ext.titleMenu.first + r;
    return r == 0 ? 0 : r == 1 ? -1 : r - 1;
}

static int Rows(struct EwramData_EntityData *entity)
{
    return entity->ext.titleMenu.count + (entity->ext.titleMenu.first == 0);
}

void TitleScreenMenu_Draw(struct EwramData_EntityData *entity)
{
    s32 oldX = entity->posX.whole, oldY = entity->posY.whole;
    int rows = Rows(entity), r;
    entity->posX.part16.integer = 0x78;
    entity->posY.part16.integer = (s16)(0x8C - 4 * rows);
    sWordX = WORD_HIDDEN;
    sTitleFrames = 2;
    for (r = 0; r < rows; r++) {
        int i = RowEntry(entity, r);
        s32 x = (oldX + entity->ext.titleMenu.slideOffset) - (2 * entity->ext.titleMenu.slideOffset * (r & 1));
        if (i < 0) {
            sWordX = x >> 16;
            sWordY = entity->posY.part16.integer - 8;
            sWordLit = r == sDisp;
        } else {
            entity->animFrame = sTitleMenuFrames[i];
            entity->palette = r == sDisp ? 0xB : 0xC;
            entity->posX.whole = x;
            Sprite_Draw(entity);
        }
        entity->posY.part16.integer += 9;
    }
    entity->posX.whole = oldX;
    entity->posY.whole = oldY;
}

void TitleScreenMenu_Update(struct EwramData_EntityData *entity)
{
    int rows;
    if (!entity->ext.titleMenu.confirmed) {
        switch (entity->ext.titleMenu.slidePhase) {
        case 1:
            entity->ext.titleMenu.slideOffset += 0x180000;
            if (entity->ext.titleMenu.slideOffset > 0x9FFFFF) {
                if (entity->ext.titleMenu.first == 0) {
                    entity->ext.titleMenu.first = 3;
                    entity->ext.titleMenu.count = entity->ext.titleMenu.extraCount;
                } else {
                    entity->ext.titleMenu.first = 0;
                    entity->ext.titleMenu.count = 3;
                }
                entity->ext.titleMenu.cursor = 0;
                sDisp = 0;
                entity->ext.titleMenu.slidePhase += 1;
            }
            break;
        case 2:
            entity->ext.titleMenu.slideOffset -= 0x100000;
            if (entity->ext.titleMenu.slideOffset <= 0) {
                entity->ext.titleMenu.slideOffset = 0;
                entity->ext.titleMenu.slidePhase = 0;
                entity->ext.titleMenu.sliding = 0;
            }
            break;
        }
        rows = Rows(entity);
        if (gEwramData->inputData.repeatedInput & KEY_DOWN)
            sDisp = Mod(sDisp + 1, rows);
        else if (gEwramData->inputData.repeatedInput & KEY_UP) {
            sDisp -= 1;
            if (sDisp < 0)
                sDisp = rows - 1;
        }
        if (sDisp >= rows)
            sDisp = 0;
        {
            int i = RowEntry(entity, sDisp);
            entity->ext.titleMenu.cursor = (i < 0 ? 0 : i) - entity->ext.titleMenu.first;
            sMenuMode = i < 0;
        }
    }
}

/* ---- the RANDOMIZER page ----
 * RANDOMIZER on the title opens the main menu (GAME START's) in the menu
 * mode; there the page below takes the place of the Select Data / Copy Data
 * / Delete Data choice, in the screen's own style:
 *
 *         [torch]  R A N D O M I Z E R  [torch]
 *   +--------------------------------------------+
 *   | >  Seed            ECLIPSED                |
 *   |    Enemy drops     Shuffled                |
 *   |    Enemy souls     Shuffled                |
 *   |    Begin                                   |
 *   +--------------------------------------------+
 *   | what the row does (the message window)     |
 *   +--------------------------------------------+
 *
 * Up / down pick a row, A or left / right change a setting, A on Seed
 * types a seed (up / down a letter, left / right the place, A done),
 * SELECT draws a random one, START (or A on Begin) goes on to Select Data,
 * B back to the title. The settings are the port's (gOptions, kept in its
 * options file); the seed goes with the new game into its randomizer
 * record.
 *
 * Built from the choice screen's own parts (MainMenu_SetupMessageWindow,
 * replacements.txt):
 * - BG1 (map 29): the banner box of Select Data, widened, and a window
 *   framed with the message window's tiles; BG2 (map 30): their darkened
 *   fills (blended over the castle, BG3).
 * - BG0 (map 28): the rows in the game's 12-pixel font (Text12), drawn to
 *   VRAM 0xC000-0xDFFF (BG0 tiles 0x200-0x2FF), which the main menu
 *   leaves empty; the message window's text stays at 0x8000.
 * - Sprites (MainMenu_Draw, replacements.txt): the torches, the title in
 *   the name entry's letters and the hand cursor. */

#define PAGE_CANVAS 0x0600C000u
#define PAGE_TILE 0x200
#define BANNER_X0 5    /* the banner box, BG1 tiles */
#define BANNER_X1 24
#define WIN_Y0 5       /* the window, BG1 tile rows */
#define WIN_Y1 13
#define CANVAS_Y 48    /* the screen line of canvas line 0 */
#define CANVAS_X 8     /* the screen column of canvas column 0 */
#define LABEL_X 22     /* canvas pixels */
#define VALUE_X 118
#define ROW_Y(r) (1 + 13 * (r))
#define SEED_CELL 7    /* the seed's letters, one per cell */

enum { ROW_SEED, ROW_DROPS, ROW_SOULS, ROW_BEGIN, PAGE_ROWS };

static int sPage, sPageRow, sEdit, sEditPos;
static char sEditBuf[8];   /* the seed being typed, 0 = blank */

u32 Text_GetLocalizedEntry(s32 index);
void Text_SetTileBuffer(void *buffer);
void Text_SetForegroundColor(s32 color);
void Text12_SetRegion(u16 left, u16 top, u16 width, u16 height);
void Text12_SetCursor(u16 column, u16 row);
void Text12_SetPixelCursor(u16 pixelX, u16 row);
void Text12_ClearRegion(void);
s32 Text12_PutChar(u16 ch);
s32 Text12_Print(void *text, s32 index);
s32 Anim_Update(struct EwramData_EntityData *entity);
void MainMenu_ShowSlotInfo(struct EwramData_EntityData *entity, s32 slot);
s32 SaveData_DeleteSlot(s32 saveSlot);
s32 SaveData_ClearSlotInSram(s32 saveSlot);
/* SaveMenu_AttachLanguageSprite of main_menu.c (replacements.txt) */
void Rando_MenuSprite(struct EwramData_EntityData *entity, s32 sprite);

/* a random seed of 8 letters. The randomness: the host's clock (seconds and
 * processor time; the GBA has none), the game's frame counter (when the
 * player pressed) and a count of the draws, mixed by FNV-1a. */
#include <time.h>
static void RandomSeed(void)
{
    static unsigned sDraws;
    unsigned long long h = 14695981039346656037ull;
    unsigned long long v[4];
    int i, k;
    v[0] = (unsigned long long)time(NULL);
    v[1] = (unsigned long long)clock();
    v[2] = gEwramData->frameCounter;
    v[3] = ++sDraws;
    for (i = 0; i < 4; i++)
        for (k = 0; k < 8; k++)
            h = (h ^ ((v[i] >> (8 * k)) & 0xFF)) * 1099511628211ull;
    for (i = 0; i < 8; i++) {
        h ^= h >> 29;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 32;
        sSeed[i] = (char)('A' + h % 26);
    }
    sSeed[8] = 0;
}

/* the hand's bob: -3 up to 4, then 3 down to -4, a step every two frames
 * (SaveMenuCursorOffset of main_menu.c) */
static int Bob(u32 frame)
{
    s32 phase = frame >> 1;
    return (phase & 8) ? -((phase & 7) - 3) : (phase & 7) - 3;
}

/* ---- the page's BG maps ---- */

#define MAP(sb) ((volatile u16 *)(uintptr_t)(0x06000000u + 0x800u * (sb)))
#define HF 0x400
#define VF 0x800

static void PageMaps(void)
{
    volatile u16 *bg0 = MAP(28), *bg1 = MAP(29), *bg2 = MAP(30);
    int x, y;
    /* the choice's three banners out */
    for (y = 0; y <= WIN_Y1; y++)
        for (x = 0; x < 32; x++)
            bg1[32 * y + x] = bg2[32 * y + x] = 0;
    /* the banner: Select Data's box (palette 14), its middle repeated */
    for (x = BANNER_X0; x <= BANNER_X1; x++) {
        int l = x - BANNER_X0, r = BANNER_X1 - x, m = l < r ? l : r, f = l > r ? HF : 0;
        static const u16 top[3] = { 0x2BC, 0x2BD, 0x2DA }, bottom[3] = { 0x2EC, 0x2ED, 0x2EA };
        bg1[32 * 1 + x] = (u16)(0xE000 | f | (m < 3 ? top[m] : 0x2DB));
        bg1[32 * 4 + x] = (u16)(0xE000 | f | (m < 3 ? bottom[m] : 0x2EB));
        if (m < 2) {
            bg1[32 * 2 + x] = (u16)(0xE000 | f | (0x2CC + m));
            bg1[32 * 3 + x] = (u16)(0xE000 | f | (0x2DC + m));
        } else
            bg2[32 * 2 + x] = bg2[32 * 3 + x] = 0x4000 | 0x24F;
    }
    /* the window: the message window's frame (palette 2) and fill (4) */
    for (y = WIN_Y0; y <= WIN_Y1; y++)
        for (x = 1; x <= 28; x++) {
            int edge = x == 1 || x == 28, f = x == 28 ? HF : 0;
            if (y == WIN_Y0 || y == WIN_Y1) {
                int v = y == WIN_Y1 ? VF : 0;
                bg1[32 * y + x] = (u16)(0x2000 | v | f | (edge ? 0x21D : 0x24E));
                bg2[32 * y + x] = (u16)(0x4000 | v | f | (edge ? 0x28F : 0x28E));
                continue;
            }
            if (edge)
                bg1[32 * y + x] = (u16)(0x2000 | f | (y == WIN_Y0 + 1 ? 0x21E : y == WIN_Y1 - 1 ? VF | 0x21E : 0x21F));
            bg2[32 * y + x] = 0x4000 | 0x24F;
        }
    /* the rows: canvas tile rows 0-6 on screen rows 6-12, columns 1-28 */
    for (y = 0; y < 7; y++)
        for (x = 0; x < 28; x++)
            bg0[32 * (CANVAS_Y / 8 + y) + CANVAS_X / 8 + x] = (u16)(0xC000 | (PAGE_TILE + 32 * y + x));
}

/* ---- the page's text ---- */

static void Put(int x, int y, const char *s, int color)
{
    Text_SetForegroundColor(color);
    Text12_SetPixelCursor((u16)x, 0);
    gEwramData->text12PixelY = (u16)y;
    for (; *s; s++)
        Text12_PutChar((u8)*s);
}

/* the message window's two lines (its text stays at VRAM 0x8000) */
static void Message(const char *line1, const char *line2)
{
    Text_SetForegroundColor(8);
    Text12_SetRegion(0, 1, 0x25, 3);
    Text12_ClearRegion();
    Text12_SetCursor(0, 1);
    for (; *line1; line1++)
        Text12_PutChar((u8)*line1);
    Text12_SetCursor(0, 2);
    for (; *line2; line2++)
        Text12_PutChar((u8)*line2);
    Text12_SetCursor(0, 1);
}

static void PageText(void)
{
    static const char *const sLabel[PAGE_ROWS] = { "Seed", "Enemy drops", "Enemy souls", "Begin" };
    void *messageCanvas = gEwramData->textTileBuffer;
    int r, i, on;
    Text_SetTileBuffer((void *)(uintptr_t)PAGE_CANVAS);
    memset((void *)(uintptr_t)PAGE_CANVAS, 0, 0x2000);
    Text12_SetRegion(0, 0, 0x29, 0x14);
    for (r = 0; r < PAGE_ROWS; r++)
        Put(LABEL_X, ROW_Y(r), sLabel[r], r == sPageRow ? 8 : 0xA);
    /* the seed, a letter per cell; while typed, its blanks and the place,
     * white and blinking */
    for (i = 0; i < 8; i++) {
        char c[2] = { sEdit ? sEditBuf[i] : sSeed[i], 0 };
        int color = 4;
        if (!sEdit && !c[0])
            break;
        if (!c[0]) {
            c[0] = '_';
            color = 0xA;
        }
        if (sEdit && i == sEditPos) {
            if (gEwramData->frameCounter & 8)
                continue;
            color = 8;
        }
        Put(VALUE_X + SEED_CELL * i, ROW_Y(ROW_SEED), c, color);
    }
    for (r = ROW_DROPS; r <= ROW_SOULS; r++) {
        on = r == ROW_DROPS ? gOptions.randoDrops : gOptions.randoSouls;
        Put(VALUE_X, ROW_Y(r), on ? "Shuffled" : "Vanilla", r == sPageRow ? 8 : 0xA);
    }
    Scene_VramMark(PAGE_CANVAS, 0x2000);
    Text_SetTileBuffer(messageCanvas);

    if (sEdit)
        Message("Up/Down: a letter.  Left/Right: the place.", "A: done.  SELECT: a random seed.");
    else if (sPageRow == ROW_SEED)
        Message("A: type a seed.  SELECT: a random one.", "The same seed makes the same castle.");
    else if (sPageRow == ROW_DROPS)
        Message(gOptions.randoDrops ? "Each enemy drops another enemy's items." : "Enemies drop their usual items.",
                gOptions.randoDrops ? "A rare drop stays rare." : "");
    else if (sPageRow == ROW_SOULS)
        Message(gOptions.randoSouls ? "Enemies hold the souls in a new order." : "Enemies hold their usual souls.",
                gOptions.randoSouls ? "Needed souls stay easy to get." : "");
    else
        Message("Choose a file for the new game.", "Room items are always shuffled.");
}

/* the main menu set up its choice screen (MainMenu_SetupMessageWindow,
 * replacements.txt): the page in its place in the menu mode */
void Rando_PageSetup(void)
{
    sPage = sMenuMode;
    if (!sPage)
        return;
    if (!sSeed[0])
        RandomSeed();
    sEdit = 0;
    PageMaps();
    PageText();
}

/* the page's sprites (MainMenu_Draw in the choice state, replacements.txt):
 * 1 when drawn in place of the choice */
int Rando_PageDraw(struct EwramData_EntityData *entity)
{
    static const char word[] = "RANDOMIZER";
    int i, x;
    if (!sPage)
        return 0;
    /* the maps every frame: coming back from Select Data the game sets up
     * the choice's maps after the message window (game mode stage 0x48) */
    PageMaps();
    /* the torches at the banner's ends (as MainMenu_DrawSelectionMarkers
     * at Select Data's box) */
    Rando_MenuSprite(entity, 5);
    entity->animFrame = entity->ext.mainMenu.baseFrame;
    Anim_Update(entity);
    entity->posX.part16.integer = 8 * BANNER_X0 + 7;
    entity->posY.part16.integer = 0x18;
    Sprite_Draw(entity);
    entity->posX.part16.integer = 8 * (BANNER_X1 + 1) - 7;
    Sprite_Draw(entity);
    /* the title in the name entry's letters (A = 2 .. Z = 0x1B), 12 pixels
     * apart as there, the narrow I closer */
    Rando_MenuSprite(entity, 2);
    for (i = 0, x = 120 - 116 / 2; word[i]; i++) {
        int narrow = word[i] == 'I';
        entity->animFrame = (u8)(2 + word[i] - 'A');
        entity->posX.part16.integer = (s16)(x - 2 * narrow);
        entity->posY.part16.integer = 0x10;
        Sprite_Draw(entity);
        x += narrow ? 8 : 12;
    }
    /* the hand at the row */
    Rando_MenuSprite(entity, 0);
    entity->animFrame = 0x10;
    entity->posX.part16.integer = (s16)(CANVAS_X + 14 + Bob(gEwramData->frameCounter));
    entity->posY.part16.integer = (s16)(CANVAS_Y + ROW_Y(sPageRow) + 6);
    Sprite_Draw(entity);
    return 1;
}

/* the page's keys (MainMenu_HandleChoiceInput, replacements.txt): 1 when
 * the page took them; *result as the choice's (1 Select Data, -1 back to
 * the title) */
int Rando_PageInput(struct EwramData_EntityData *entity, s32 *result)
{
    u16 in = gEwramData->inputData.repeatedInput;
    int changed = 0;
    if (!sPage)
        return 0;
    *result = 0;
    if (in & KEY_SELECT) {
        RandomSeed();
        if (sEdit)
            memcpy(sEditBuf, sSeed, 8);
        PlaySong(SE_MENU_SELECT);
        changed = 1;
    } else if (sEdit) {
        if (in & (KEY_A | KEY_B | KEY_START)) {
            int n = 0;
            while (n < 8 && sEditBuf[n])
                n++;
            if (n) {   /* the letters up to the first blank */
                memcpy(sSeed, sEditBuf, (size_t)n);
                sSeed[n] = 0;
            }
            sEdit = 0;
            PlaySong(SE_MENU_SELECT);
            changed = 1;
        } else if (in & (KEY_UP | KEY_DOWN)) {   /* blank, A .. Z */
            int c = sEditBuf[sEditPos] ? sEditBuf[sEditPos] - 'A' + 1 : 0;
            c = (c + ((in & KEY_UP) ? 1 : 26)) % 27;
            sEditBuf[sEditPos] = (char)(c ? 'A' + c - 1 : 0);
            PlaySong(SE_MENU_CURSOR);
            changed = 1;
        } else if (in & (KEY_LEFT | KEY_RIGHT)) {
            int p = sEditPos + ((in & KEY_RIGHT) ? 1 : -1);
            if (p >= 0 && p < 8) {
                sEditPos = p;
                PlaySong(SE_MENU_CURSOR);
            }
        }
    } else if (in & KEY_B) {
        PlaySong(SE_MENU_BACK);
        *result = -1;
    } else if ((in & KEY_START) || (sPageRow == ROW_BEGIN && (in & KEY_A))) {
        PlaySong(SE_MENU_SELECT);
        entity->subState = 0;   /* GAME START's slot list */
        *result = 1;
    } else if (in & (KEY_UP | KEY_DOWN)) {
        sPageRow = (sPageRow + ((in & KEY_DOWN) ? 1 : PAGE_ROWS - 1)) % PAGE_ROWS;
        PlaySong(SE_MENU_CURSOR);
        changed = 1;
    } else if (sPageRow == ROW_SEED && (in & KEY_A)) {
        memset(sEditBuf, 0, sizeof(sEditBuf));
        memcpy(sEditBuf, sSeed, strlen(sSeed));
        sEdit = 1;
        sEditPos = 0;
        PlaySong(SE_MENU_SELECT);
        changed = 1;
    } else if ((sPageRow == ROW_DROPS || sPageRow == ROW_SOULS) && (in & (KEY_A | KEY_LEFT | KEY_RIGHT))) {
        int *v = sPageRow == ROW_DROPS ? &gOptions.randoDrops : &gOptions.randoSouls;
        *v = !*v;
        Options_Save();
        PlaySong(SE_MENU_CURSOR);
        changed = 1;
    }
    if (changed || sEdit)   /* (the blinking place every frame) */
        PageText();
    return 1;
}

/* ---- Select Data in the menu mode: a file that holds a game ----
 * A on it asks "Overwrite this game?" with YES / NO in the message window
 * (the game's own question of the difficulty: confirmOpen and its cursor,
 * drawn by MainMenu_DrawSlotList). YES deletes the file as Delete Data
 * does (both of its slots) and the same A then starts the new game on the
 * now empty slot; NO or B go back to the list. Loading a randomizer game
 * stays GAME START's. */
static int sOverwrite;

int Rando_GameStart(struct EwramData_EntityData *entity, s32 *result)
{
    u16 in = gEwramData->inputData.repeatedInput;
    *result = 0;
    if (!sMenuMode) {
        sOverwrite = 0;
        return 0;
    }
    if (sOverwrite) {
        u8 cursor = entity->ext.mainMenu.confirmCursor;
        if ((in & KEY_B) || ((in & KEY_A) && cursor == 1)) {
            sOverwrite = 0;
            entity->ext.mainMenu.confirmOpen = 0;
            entity->ext.mainMenu.confirmCursor = 0;
            PlaySong(SE_MENU_BACK);
            MainMenu_ShowSlotInfo(entity, entity->ext.mainMenu.cursor);
            return 1;
        }
        if (in & KEY_A) {
            int slot = entity->ext.mainMenu.cursor & ~1;
            sOverwrite = 0;
            entity->ext.mainMenu.confirmOpen = 0;
            entity->ext.mainMenu.confirmCursor = 0;
            SaveData_DeleteSlot(slot);
            SaveData_ClearSlotInSram(slot + 1);
            entity->ext.mainMenu.savedSlots &= (u8) ~(3 << slot);
            entity->ext.mainMenu.cursor = (u8)slot;
            MainMenu_ShowSlotInfo(entity, slot);
            return 0;   /* the game takes this A on the empty slot */
        }
        if (in & (KEY_LEFT | KEY_RIGHT)) {
            u8 next = (in & KEY_RIGHT) ? 1 : 0;
            if (next != cursor) {
                entity->ext.mainMenu.confirmCursor = next;
                PlaySong(SE_MENU_CURSOR);
            }
        }
        return 1;
    }
    if ((in & KEY_A) && !entity->ext.mainMenu.slotEmpty && entity->ext.mainMenu.cursor < 6) {
        sOverwrite = 1;
        entity->ext.mainMenu.confirmOpen = 1;
        entity->ext.mainMenu.confirmCursor = 1;   /* NO first */
        PlaySong(SE_MENU_SELECT);
        Message("Overwrite this game with the new one?", "");
        Text12_SetPixelCursor(32, 2);
        Text12_Print((void *)(uintptr_t)Text_GetLocalizedEntry(0x34B), 0);   /* YES */
        Text12_SetPixelCursor(128, 2);
        Text12_Print((void *)(uintptr_t)Text_GetLocalizedEntry(0x34D), 0);   /* NO */
        Text12_SetCursor(0, 1);
        return 1;
    }
    return 0;
}

/* ---- the new game's seed ---- */

/* the name entry is done (MainMenu_UpdateNameEntry, replacements.txt): in
 * the menu mode the new game gets the page's seed and settings. The name codes
 * (JULIUS, NOUSE, NOSOUL) are ordinary names there (replacements.txt): Julius
 * finds no items, and without souls some seeds cannot be finished. */
void Rando_NameEntered(const u8 *name)
{
    uint64_t t0, t1, perMs = Platform_TicksPerMs();
    (void)name;
    if (!sMenuMode)
        return;
    gEwramData->playerStatus.currentCharacter = 0;   /* (the skipped code did it) */
    if (!sSeed[0])
        RandomSeed();
    t0 = Platform_Ticks();
    if (!Rando_Generate(sSeed, Rando_MenuOptions(), RANDO_VERSION))
        fprintf(stderr, "rando: no placement for seed %s\n", sSeed);
    t1 = Platform_Ticks();
    if (gRando.on && Dev_Env("CVAOS_RANDO_LOG"))
        fprintf(stderr, "rando: new game, seed %s, trio %d %d %d, drops %s, souls %s\n", sSeed, gRando.trio[0],
                gRando.trio[1], gRando.trio[2], gRando.drops ? "shuffled" : "vanilla",
                gRando.souls ? "shuffled" : "vanilla");
    Rando_WriteSpoiler();
    /* the log: what the new game's frame spent here */
    if (perMs)
        Platform_Log("rando: seed %s: placement %u us, spoiler log %u us", sSeed,
                     (unsigned)((t1 - t0) * 1000 / perMs), (unsigned)((Platform_Ticks() - t1) * 1000 / perMs));
}

/* RANDOMIZER chosen on the title screen (Select Data's message, rando_game.c) */
int Rando_MenuMode(void)
{
    return sMenuMode;
}

/* the page's seed (Select Data's message, rando_game.c) */
const char *Rando_MenuSeed(void)
{
    return sSeed;
}
