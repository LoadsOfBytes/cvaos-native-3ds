/* GBA display state -> scene. The only part of the scene code that knows
 * the GBA display hardware. Not supported, as the game does not use them:
 * mosaic, bitmap modes; a window's right edge past the screen is the screen
 * edge.
 *
 * Palettes and sprites are read whole every frame (1 KB and 1 KB). Tile
 * graphics and layer maps are persistent in the scene: VRAM is compared
 * with the scene's own copy in 32-byte blocks and only the tiles and map
 * cells of changed blocks are decoded again; a layer whose setup (kind,
 * tile base, map base, size, colour mode) changed is decoded whole.
 *
 * VRAM, OAM and palette RAM are read once at the start of the frame: the
 * game's H-blank DMA writes only display registers (scroll, window 1,
 * affine parameters). Registers are read line by line: V-count interrupt at
 * the start of the line, the line, then the line's H-blank DMA. */
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "dev.h"
#include "scene.h"

#ifndef GBA_IO_BASE
#define GBA_IO_BASE 0x04000000u
#define GBA_PAL_BASE 0x05000000u
#define GBA_VRAM_BASE 0x06000000u
#define GBA_OAM_BASE 0x07000000u
#endif

#define REG16(o) (*(volatile uint16_t *)(GBA_IO_BASE + (o)))
#define REG32(o) (*(volatile uint32_t *)(GBA_IO_BASE + (o)))
#define VRAM ((const uint8_t *)GBA_VRAM_BASE)
#define PAL ((const uint16_t *)GBA_PAL_BASE)
#define OAM ((const uint16_t *)GBA_OAM_BASE)

#define VRAM_SIZE 0x18000u
#define OBJ_BASE 0x10000u   /* sprite tiles (both tile modes the game uses) */
#define NUM_BLOCKS (VRAM_SIZE / 32)
#define VRAM_PAGE_BLOCKS (0x1000 / 32)     /* blocks per page of Platform_VramWrites */

void Platform_HBlankDma(int line);
unsigned Platform_HBlankDmaRefWrites(void);
int Platform_HasHBlankDma(void);
void VcountInterrupt(void);

static uint8_t Vram8(const uint8_t *v, uint32_t a)
{
    return a < VRAM_SIZE ? v[a] : 0;
}

static uint16_t Vram16(const uint8_t *v, uint32_t a)
{
    return a + 1 < VRAM_SIZE ? (uint16_t)(v[a] | v[a + 1] << 8) : 0;
}

static int32_t SignExtend28(uint32_t v)
{
    return (int32_t)(v << 4) >> 4;
}

/* Layer kind of background bg in the BG mode of display control dispcnt,
 * whether the layer is displayed or not. */
static uint8_t ModeKind(uint16_t dispcnt, int bg)
{
    switch (dispcnt & 7) {
    case 0: return SCENE_LAYER_TILED;
    case 1: return bg < 2 ? SCENE_LAYER_TILED : bg == 2 ? SCENE_LAYER_AFFINE : SCENE_LAYER_OFF;
    case 2: return bg >= 2 ? SCENE_LAYER_AFFINE : SCENE_LAYER_OFF;
    default: return SCENE_LAYER_OFF;
    }
}

/* Layer kind of background bg for display control dispcnt: off unless
 * displayed. */
static uint8_t LayerKind(uint16_t dispcnt, int bg)
{
    return (dispcnt & (0x100 << bg)) ? ModeKind(dispcnt, bg) : SCENE_LAYER_OFF;
}

/* ---- tiles ---- */

/* 16-colour tile at VRAM offset a: 32 bytes, two pixels per byte, the
 * left one in the low nibble. Four bytes at a time (little-endian words):
 * the low and the high nibbles are interleaved into eight pixels. A room
 * change rewrites most of the tile memory, so this runs ~2000 times in one
 * frame. */
static void Decode16(uint8_t *dst, const uint8_t *v, uint32_t a)
{
    int i;
    if (a + 32 > VRAM_SIZE) {
        for (i = 0; i < 32; i++) {
            uint8_t b = Vram8(v, a + i);
            dst[i * 2] = b & 15;
            dst[i * 2 + 1] = b >> 4;
        }
        return;
    }
    for (i = 0; i < 32; i += 4) {
        uint32_t w, lo, hi, o[2];
        memcpy(&w, v + a + i, 4);
        lo = w & 0x0F0F0F0Fu;
        hi = (w >> 4) & 0x0F0F0F0Fu;
        o[0] = (lo & 0xFFu) | (hi & 0xFFu) << 8 | (lo & 0xFF00u) << 8 | (hi & 0xFF00u) << 16;
        o[1] = (lo >> 16 & 0xFFu) | (hi >> 16 & 0xFFu) << 8 | (lo >> 8 & 0xFF0000u) | (hi & 0xFF000000u);
        memcpy(dst + i * 2, o, 8);
    }
}

/* 256-colour tile at VRAM offset a: 64 bytes. */
static void Decode256(uint8_t *dst, const uint8_t *v, uint32_t a)
{
    int i;
    if (a + 64 <= VRAM_SIZE) {
        memcpy(dst, v + a, 64);
        return;
    }
    for (i = 0; i < 64; i++)
        dst[i] = Vram8(v, a + i);
}

/* Fingerprint of a 16-colour tile's 32 bytes: two independent 32-bit
 * hashes (a chance match of different bytes ~2^-64); *any = whether a
 * byte is not zero (a tile's bytes are zero exactly where its pixels are
 * colour 0). */
static uint64_t TileHash(const uint8_t *p, int *any)
{
    const uint32_t *w = (const uint32_t *)p;
    uint32_t a = 0x811C9DC5u, b = 0x27D4EB2Fu, o = 0;
    int i;
    for (i = 0; i < 8; i++) {
        uint32_t x = w[i];
        o |= x;
        a = (a ^ x) * 0x01000193u;
        a ^= a >> 15;
        b += x * 0x85EBCA77u;
        b = (b << 13 | b >> 19) * 0x9E3779B1u;
    }
    *any = o != 0;
    return (uint64_t)a << 32 | b;
}

/* The generation of a background tile captured again, from fingerprints:
 * unchanged if its bytes did not change (now == cur), the one before its
 * last change if it got those bytes back (now == prev; the two swap), else
 * a new one. A generation thus always means the same bytes of that tile,
 * and a renderer's converted cells stay valid across A -> B -> A: leaving
 * the pause menu loads 229 tiles again, 217 of them as they were. */
static uint16_t StableGen(uint16_t gen, uint16_t *prevGen, uint16_t *next, uint64_t *prev, int words,
                          const uint64_t *cur, const uint64_t *now)
{
    uint16_t g;
    int i, same = 1, back = 1;
    for (i = 0; i < words; i++) {
        same &= now[i] == cur[i];
        back &= now[i] == prev[i];
    }
    if (same)
        return gen;
    if (back) {
        g = *prevGen;
        *prevGen = gen;
        for (i = 0; i < words; i++)
            prev[i] = cur[i];
        return g;
    }
    for (i = 0; i < words; i++)
        prev[i] = cur[i];
    *prevGen = gen;
    return ++*next;
}

/* Decode every tile of every set that overlaps VRAM offsets [a, b). */
static void DecodeTiles(struct Scene *s, const uint8_t *v, uint32_t a, uint32_t b)
{
    uint32_t i;
    if (a < OBJ_BASE) {
        /* decoded later, by Scene_DecodeTiles (the GPU renderer reads
         * VRAM): a room change rewrites up to 64 KB of BG tiles */
        static uint64_t old[2048];      /* fingerprints before this run */
        uint32_t e = b < OBJ_BASE ? b : OBJ_BASE, lo = a / 32, hi = (e - 1) / 32;
        struct SceneTileHistory *h = &s->hist;
        uint8_t emptyChanged = 0;
        int any;

        s->bgTileGen++;
        gFrameStats.bgTiles += hi - lo + 1;
        for (i = lo; i <= hi; i++) {
            uint64_t now = TileHash(v + i * 32, &any);
            old[i] = h->hash16[i];
            s->gen16[i] = StableGen(s->gen16[i], &h->prevGen16[i], &h->nextGen16[i], &h->prevHash16[i], 1,
                                    &h->hash16[i], &now);
            h->hash16[i] = now;
            s->bgTilesCaptured[i / 32] |= 1u << (i % 32);
            if ((!any) != s->empty16[i])
                emptyChanged = 1;
            s->empty16[i] = (uint8_t)!any;
            s->bgPending[i / 32] |= 1u << (i % 32);
        }
        /* 256-colour tile i is 16-colour tiles 2i and 2i + 1 */
        for (i = lo / 2; i <= hi / 2; i++) {
            uint64_t cur[2], now[2];
            uint8_t z = s->empty16[2 * i] && s->empty16[2 * i + 1];
            int k;
            for (k = 0; k < 2; k++) {
                uint32_t j = 2 * i + k;
                cur[k] = j >= lo && j <= hi ? old[j] : h->hash16[j];
                now[k] = h->hash16[j];
            }
            s->gen256[i] = StableGen(s->gen256[i], &h->prevGen256[i], &h->nextGen256[i], h->prevHash256[i], 2,
                                     cur, now);
            if (z != s->empty256[i])
                emptyChanged = 1;
            s->empty256[i] = z;
        }
        s->emptyGen += emptyChanged;
    }
    if (b > OBJ_BASE) {
        uint32_t oa = (a > OBJ_BASE ? a : OBJ_BASE) - OBJ_BASE, ob = b - OBJ_BASE;
        uint32_t first = oa / 32 ? oa / 32 - 1 : 0, last = (ob - 1) / 32;
        /* decoded later (Scene_DecodeTiles, Scene_Obj256) */
        for (i = oa / 32; i <= (ob - 1) / 32; i++) {
            s->objPending16[i / 32] |= 1u << (i % 32);
            s->genObj16[i]++;
        }
        /* 256-colour sprite tiles are numbered in 32-byte steps and span 64 */
        if (last > 1023)
            last = 1023;
        for (i = first; i <= last; i++) {
            s->objPending256[i / 32] |= 1u << (i % 32);
            s->genObj256[i]++;
        }
    }
}

const uint8_t *Scene_Obj256(struct Scene *s, unsigned t)
{
    if (s->objPending256[t / 32] >> (t % 32) & 1) {
        s->objPending256[t / 32] &= ~(1u << (t % 32));
        Decode256(s->tiles.obj256[t], s->src.vram, OBJ_BASE + t * 32);
    }
    return s->tiles.obj256[t];
}

/* ---- layer maps ---- */

/* Decode map cell i (row by row) of affine layer l, set up for cnt. */
static void AffineCell(struct SceneLayer *l, const uint8_t *v, uint16_t cnt, uint32_t i)
{
    uint32_t charBase = ((cnt >> 2) & 3) * 0x4000u;
    uint32_t screenBase = ((cnt >> 8) & 0x1F) * 0x800u;

    l->map[i].tile = (uint16_t)(charBase / 64 + Vram8(v, screenBase + i));
    l->map[i].pal = 0;
    l->map[i].flip = 0;
}

/* Decode n map entries of a row of tiled layer l (set up for cnt) to
 * cells out: the entries are consecutive in one screen block. A whole map
 * row by row is much faster than cell by cell (a room load sets up three or
 * four layers of up to 2048 cells). */
static void TiledRun(const struct SceneLayer *l, uint16_t cnt, const uint16_t *row, struct SceneTileRef *out,
                     uint32_t n)
{
    uint32_t charBase = ((cnt >> 2) & 3) * 0x4000u;
    uint32_t first = l->c256 ? charBase / 64 : charBase / 32, limit = l->c256 ? 1024 : 2048, k;

    for (k = 0; k < n; k++) {
        uint32_t e = row[k], tile = first + (e & 0x3FF);
        out[k].tile = tile < limit ? (uint16_t)tile : SCENE_NO_TILE;
        out[k].pal = (uint8_t)(e >> 12);
        out[k].flip = (uint8_t)((e >> 10) & 3);
    }
}

/* The map row ty of screen block column bx of a tiled layer (size from
 * BGxCNT): its 32 entries. Maps lie below 0x11000, inside VRAM. */
static const uint16_t *TiledRow(const uint8_t *v, uint16_t cnt, uint32_t bx, uint32_t ty)
{
    uint32_t screenBase = ((cnt >> 8) & 0x1F) * 0x800u, size = cnt >> 14, block = bx;
    if (ty >= 32)
        block += size == 3 ? 2 : 1;
    return (const uint16_t *)(v + screenBase + block * 0x800 + (ty & 31) * 64);
}

/* Set up layer l for BGxCNT cnt and kind and decode its whole map. */
static void Layer(struct SceneLayer *l, const uint8_t *v, uint16_t cnt, uint8_t kind)
{
    uint32_t size = cnt >> 14, i, n, x, y;

    l->kind = kind;
    l->prio = cnt & 3;
    l->wrap = (cnt & 0x2000) != 0;
    if (kind == SCENE_LAYER_TILED) {
        l->c256 = (cnt & 0x80) != 0;
        l->w = (size & 1) ? 512 : 256;
        l->h = (size & 2) ? 512 : 256;
    } else if (kind == SCENE_LAYER_AFFINE) {
        l->c256 = 1;
        l->w = (uint16_t)(128 << size);
        l->h = l->w;
    } else {
        return;
    }
    if (kind == SCENE_LAYER_AFFINE) {
        n = (uint32_t)(l->w / 8) * (l->h / 8);
        for (i = 0; i < n; i++)
            AffineCell(l, v, cnt, i);
        return;
    }
    for (y = 0; y < l->h / 8u; y++)
        for (x = 0; x < l->w / 8u; x += 32)
            TiledRun(l, cnt, TiledRow(v, cnt, x / 32, y), &l->map[y * (l->w / 8u) + x], 32);
}

/* Bytes of map memory of a layer, from its map base. */
static uint32_t MapBytes(uint8_t kind, uint16_t cnt)
{
    uint32_t size = cnt >> 14;
    if (kind == SCENE_LAYER_AFFINE) {
        uint32_t cw = 16u << size;
        return cw * cw;
    }
    return size == 0 ? 0x800 : size == 3 ? 0x2000 : 0x1000;
}

/* Note map cell i of layer bg as decoded again by this capture. */
static void MarkCell(struct Scene *s, int bg, uint32_t i)
{
    uint32_t w = i / 32;
    s->mapCells[bg][w] |= 1u << (i % 32);
    if (w < s->mapCellsLo[bg])
        s->mapCellsLo[bg] = (uint16_t)w;
    if (w >= s->mapCellsHi[bg])
        s->mapCellsHi[bg] = (uint16_t)(w + 1);
}

/* Re-decode the cells of layer bg stored at map offsets [a, a + 32). */
static void Cells(struct Scene *s, int bg, const uint8_t *v, uint16_t cnt, uint32_t a)
{
    struct SceneLayer *l = &s->layers[bg];
    uint32_t size, block, bx, by, e, tx, ty, i;

    if (l->kind == SCENE_LAYER_AFFINE) {
        for (e = a; e < a + 32; e++) {
            AffineCell(l, v, cnt, e);
            MarkCell(s, bg, e);
        }
        return;
    }
    size = cnt >> 14;
    block = a / 0x800;
    switch (size) {
    case 1: bx = block; by = 0; break;
    case 2: bx = 0; by = block; break;
    case 3: bx = block & 1; by = block >> 1; break;
    default: bx = 0; by = 0; break;
    }
    /* the 16 entries of a block are half of one map row */
    e = (a % 0x800) / 2;
    tx = bx * 32 + e % 32;
    ty = by * 32 + e / 32;
    i = ty * (l->w / 8u) + tx;
    TiledRun(l, cnt, TiledRow(v, cnt, bx, ty) + e % 32, &l->map[i], 16);
    s->mapCells[bg][i / 32] |= 0xFFFFu << (i % 32);
    if (i / 32 < s->mapCellsLo[bg])
        s->mapCellsLo[bg] = (uint16_t)(i / 32);
    if (i / 32 >= s->mapCellsHi[bg])
        s->mapCellsHi[bg] = (uint16_t)(i / 32 + 1);
}

/* ---- sprites ---- */

static const uint8_t sObjSize[3][4][2] = {
    { {8, 8}, {16, 16}, {32, 32}, {64, 64} },
    { {16, 8}, {32, 8}, {32, 16}, {64, 32} },
    { {8, 16}, {8, 32}, {16, 32}, {32, 64} },
};

/* 128 OAM entries -> visible sprites in entry order. map1d: tiles of a
 * sprite are consecutive (otherwise rows of a 32-tile wide sheet). */
static int DecodeSprites(const uint16_t *e, int map1d, struct SceneSprite *out)
{
    int i, n = 0;
    for (i = 0; i < 128; i++) {
        uint16_t a0 = e[i * 4], a1 = e[i * 4 + 1], a2 = e[i * 4 + 2];
        int affine = (a0 >> 8) & 1, dbl = (a0 >> 9) & 1;
        int mode = (a0 >> 10) & 3, c256 = (a0 >> 13) & 1, shape = a0 >> 14;
        int w, h, x, y;
        struct SceneSprite *s = &out[n];

        if (!affine && dbl)
            continue;               /* disabled */
        if (shape == 3 || mode == 3)
            continue;
        w = sObjSize[shape][a1 >> 14][0];
        h = sObjSize[shape][a1 >> 14][1];
        y = a0 & 0xFF;
        if (y >= 160)
            y -= 256;
        x = a1 & 0x1FF;
        if (x >= 240)
            x -= 512;
        s->x = (int16_t)x;
        s->y = (int16_t)y;
        s->w = (uint8_t)w;
        s->h = (uint8_t)h;
        s->boxW = (uint8_t)(affine && dbl ? w * 2 : w);
        s->boxH = (uint8_t)(affine && dbl ? h * 2 : h);
        s->affine = (uint8_t)affine;
        if (affine) {
            int g = ((a1 >> 9) & 0x1F) * 16;
            s->m[0] = (int16_t)e[g + 3];
            s->m[1] = (int16_t)e[g + 7];
            s->m[2] = (int16_t)e[g + 11];
            s->m[3] = (int16_t)e[g + 15];
        } else {
            s->m[0] = 256; s->m[1] = 0; s->m[2] = 0; s->m[3] = 256;
        }
        s->hflip = !affine && (a1 & 0x1000);
        s->vflip = !affine && (a1 & 0x2000);
        s->prio = (a2 >> 10) & 3;
        s->mode = (uint8_t)mode;
        s->c256 = (uint8_t)c256;
        s->pal = (uint8_t)(a2 >> 12);
        s->tile = a2 & 0x3FF;
        s->row = c256 ? (map1d ? w / 4 : 32) : (map1d ? w / 8 : 32);
        s->col = c256 ? 2 : 1;
        n++;
    }
    return n;
}

/* ---- lines ---- */

static void WindowSpan(struct SceneWinSpan *s, int on, uint16_t h, uint16_t v, int y)
{
    int x1 = h >> 8, x2 = h & 0xFF, y1 = v >> 8, y2 = v & 0xFF, iny;

    memset(s, 0, sizeof(*s));
    if (!on)
        return;
    iny = y1 <= y2 ? (y >= y1 && y < y2) : (y >= y1 || y < y2);
    if (!iny)
        return;
    s->on = 1;
    if (x1 <= x2) {
        s->a0 = (uint16_t)x1;
        s->a1 = (uint16_t)(x2 > 240 ? 240 : x2);
    } else {
        s->a0 = (uint16_t)x1;
        s->a1 = 240;
        s->b1 = (uint16_t)x2;
    }
}

static uint8_t Min16(int v)
{
    return (uint8_t)(v > 16 ? 16 : v);
}

/* Line y from the display registers (after the line's V-count interrupt,
 * before its H-blank DMA); steps the affine reference points aff[bg - 2]
 * to the next line. */
static void DecodeLine(int32_t aff[2][2], const uint8_t kinds[4], struct SceneLine *l, int y)
{
    uint16_t dispcnt = REG16(0x00), winin = REG16(0x48), winout = REG16(0x4A);
    uint16_t bldcnt = REG16(0x50), bldalpha = REG16(0x52);
    int bg, w;

    memset(l, 0, sizeof(*l));
    l->blank = (dispcnt & 0x80) != 0;
    l->spritesOn = (dispcnt & 0x1000) != 0;
    for (bg = 0; bg < 4; bg++) {
        struct SceneLineLayer *ll = &l->layers[bg];
        ll->on = LayerKind(dispcnt, bg) != SCENE_LAYER_OFF && kinds[bg] != SCENE_LAYER_OFF;
        ll->sx = REG16(0x10 + bg * 4) & 0x1FF;
        ll->sy = REG16(0x12 + bg * 4) & 0x1FF;
        if (bg >= 2) {
            int i = bg - 2, o = i * 0x10;
            ll->ox = aff[i][0];
            ll->oy = aff[i][1];
            ll->dx = (int16_t)REG16(0x20 + o);
            ll->dy = (int16_t)REG16(0x24 + o);
        }
    }

    l->windows = (dispcnt & 0xE000) != 0;
    l->winOut = winout & 0x3F;
    l->winSprite = (winout >> 8) & 0x3F;
    l->spriteWinOn = (dispcnt & 0x8000) != 0;
    for (w = 0; w < 2; w++) {
        WindowSpan(&l->win[w], dispcnt & (0x2000 << w), REG16(0x40 + w * 2), REG16(0x44 + w * 2), y);
        l->winIn[w] = (winin >> (w * 8)) & 0x3F;
    }

    l->blend = (bldcnt >> 6) & 3;
    l->target1 = bldcnt & 0x3F;
    l->target2 = (bldcnt >> 8) & 0x3F;
    l->eva = Min16(bldalpha & 31);
    l->evb = Min16((bldalpha >> 8) & 31);
    l->evy = Min16(REG16(0x54) & 31);

    for (w = 0; w < 2; w++) {
        aff[w][0] += (int16_t)REG16(0x22 + w * 0x10);
        aff[w][1] += (int16_t)REG16(0x26 + w * 0x10);
    }
}

/* Line y as DecodeLine gives it when the display registers are those of
 * line prev: only the windows' vertical extent and the affine reference
 * points depend on the line. Most frames have no effect by line, and
 * decoding 160 lines cost ~0.5 ms a frame at Old 3DS speed. */
static void RepeatLine(int32_t aff[2][2], struct SceneLine *l, const struct SceneLine *prev, int y)
{
    uint16_t dispcnt = REG16(0x00);
    int w;

    *l = *prev;
    for (w = 0; w < 2; w++)
        WindowSpan(&l->win[w], dispcnt & (0x2000 << w), REG16(0x40 + w * 2), REG16(0x44 + w * 2), y);
    for (w = 0; w < 2; w++) {
        l->layers[2 + w].ox = aff[w][0];
        l->layers[2 + w].oy = aff[w][1];
        aff[w][0] += (int16_t)REG16(0x22 + w * 0x10);
        aff[w][1] += (int16_t)REG16(0x26 + w * 0x10);
    }
}

/* The GBA reloads a layer's internal affine reference point whenever its
 * BGxX / BGxY register is written, also during the picture: the next line
 * starts from the value written, not from the stepped one. BG2 perspective
 * effects (BgEffect_Bg2Perspective: an H-blank DMA of PA..BG2Y every line)
 * rely on it. bits: bit 0 BG2X, 1 BG2Y, 2 BG3X, 3 BG3Y. */
static void ReloadRef(int32_t aff[2][2], unsigned bits)
{
    int i;

    for (i = 0; i < 4; i++)
        if (bits >> i & 1)
            aff[i >> 1][i & 1] = SignExtend28(REG32(0x28 + (i >> 1) * 0x10 + (i & 1) * 4));
}

/* The reference point registers now, for RefChanged. */
static void RefSnap(uint32_t ref[4])
{
    int i;

    for (i = 0; i < 4; i++)
        ref[i] = REG32(0x28 + (i >> 1) * 0x10 + (i & 1) * 4);
}

/* Which of them code wrote since RefSnap (an interrupt handler; a write of
 * the value already there is not seen). */
static unsigned RefChanged(const uint32_t ref[4])
{
    unsigned bits = 0;
    int i;

    for (i = 0; i < 4; i++)
        if (REG32(0x28 + (i >> 1) * 0x10 + (i & 1) * 4) != ref[i])
            bits |= 1u << i;
    return bits;
}

/* After line y is decoded (its reference points stepped to line y + 1):
 * the per-line callback and the H-blank DMA, and the reference points they
 * wrote reloaded for line y + 1. */
static void LineEnd(int32_t aff[2][2], void (*perLine)(int y), int y)
{
    if (perLine) {
        uint32_t ref[4];
        RefSnap(ref);
        perLine(y);
        ReloadRef(aff, RefChanged(ref));
    }
    Platform_HBlankDma(y);
    ReloadRef(aff, Platform_HBlankDmaRefWrites());
}

/* ---- frame ---- */

static uint32_t sDirty[NUM_BLOCKS / 32];

#define DIRTY(c) (sDirty[(c) / 32] & (1u << ((c) % 32)))

/* Which VRAM a capture compares with the scene's copy (comparing all 96 KB
 * cost ~0.9 ms every frame at Old 3DS speed). Written VRAM is known from
 * three sources:
 * - the 32-byte blocks the platform copies wrote (DMA, CpuSet, LZ77:
 *   Scene_VramMark);
 * - pages the game's text drawing wrote itself: a rule in replacements.txt
 *   makes its functions call Scene_VramDirect;
 * - the pages of map memory the game uses, 0xE000-0xFFFF, always: dozens
 *   of HUD and menu functions write map entries there themselves.
 * The writers were found by catching every VRAM write in eight test
 * scenarios. Every frame one more page is compared as
 * well, in turn: a writer not found would show at most 24 frames late.
 * CVAOS_VRAMMARK=1 (default): only these are compared; =2: all, and
 * changes outside them are logged (the check for writers not found); 0:
 * all. */
#define ALWAYS_PAGES 0xC000u       /* pages 14 and 15 */
static uint32_t sMarks[NUM_BLOCKS / 32];
static uint32_t sDirectPages, sRollPage;
static int sMarkMode = -1;

int Scene_VramDirect(unsigned pages)
{
    sDirectPages |= pages;
    return 0;
}

void Scene_VramMark(uintptr_t addr, uint32_t len)
{
    uint32_t a, b, w;

    if (!len || addr >= GBA_VRAM_BASE + VRAM_SIZE || addr + len <= GBA_VRAM_BASE)
        return;
    a = addr < GBA_VRAM_BASE ? 0 : (uint32_t)(addr - GBA_VRAM_BASE) / 32;
    b = addr + len - GBA_VRAM_BASE >= VRAM_SIZE ? NUM_BLOCKS : (uint32_t)(addr + len - GBA_VRAM_BASE + 31) / 32;
    /* blocks [a, b) */
    if (a / 32 == (b - 1) / 32) {
        sMarks[a / 32] |= (~0u >> (32 - (b - a))) << (a % 32);
        return;
    }
    sMarks[a / 32] |= ~0u << (a % 32);
    for (w = a / 32 + 1; w < (b - 1) / 32; w++)
        sMarks[w] = ~0u;
    sMarks[(b - 1) / 32] |= ~0u >> (31 - (b - 1) % 32);
}

static int MarkMode(void)
{
    if (sMarkMode < 0) {
        const char *e = Dev_Env("CVAOS_VRAMMARK");
        sMarkMode = e && *e >= '0' && *e <= '2' ? *e - '0' : 1;
        Platform_Log("scene: VRAM compare %s", sMarkMode == 1 ? "of marked blocks only"
                                              : sMarkMode == 2 ? "of all blocks, unmarked changes logged"
                                                               : "of all blocks");
    }
    return sMarkMode;
}

/* CVAOS_VRAMMARK=2: changed block b was not known to be written. */
static void Unmarked(uint32_t b)
{
    static unsigned long logged, total, lastFrame = ~0ul, frameCount;
    total++;
    if (gPlatformFrame != lastFrame) {
        lastFrame = gPlatformFrame;
        frameCount = 0;
    }
    if (frameCount++ < 4 && logged++ < 400)
        Platform_Log("scene: unmarked VRAM change at 0x%05x (%lu so far)", (unsigned)b * 32, total);
}

/* Mark the 32-byte blocks where VRAM differs from the scene's copy, and
 * update the copy. Where the platform tracks writes to VRAM, only the
 * written pages are compared. */
static void FindChanges(struct SceneSource *src)
{
    const uint32_t *v = (const uint32_t *)VRAM;
    uint32_t *c = (uint32_t *)src->vram;
    uint32_t b, pages;

    int mode = MarkMode();
    uint32_t marks[NUM_BLOCKS / 32], known, w;

    memcpy(marks, sMarks, sizeof(marks));
    memset(sMarks, 0, sizeof(sMarks));
    /* whole pages known written: their blocks count as marked */
    known = sDirectPages | ALWAYS_PAGES | 1u << sRollPage;
    sDirectPages = 0;
    sRollPage = sRollPage == VRAM_SIZE / 0x1000 - 1 ? 0 : sRollPage + 1;
    for (w = 0; w < NUM_BLOCKS / 32; w++)
        if (known >> (w * 32 / VRAM_PAGE_BLOCKS) & 1)
            marks[w] = ~0u;
    if (!src->valid) {
        memcpy(src->vram, VRAM, VRAM_SIZE);
        memset(sDirty, 0xFF, sizeof(sDirty));
        return;
    }
    if (!Platform_VramWrites(&pages))
        pages = ~0u;
    memset(sDirty, 0, sizeof(sDirty));
    if (mode == 1) {
        uint32_t m;
        for (w = 0; w < NUM_BLOCKS / 32; w++) {
            if (!marks[w])
                continue;
            v = (const uint32_t *)VRAM + w * 32 * 8;
            c = (uint32_t *)src->vram + w * 32 * 8;
            if (marks[w] == ~0u) {
                /* a whole word of blocks (1 KB), as in the full compare */
                for (b = 0; b < 32; b++, v += 8, c += 8) {
                    __builtin_prefetch(v + 32);
                    __builtin_prefetch(c + 32);
                    if (((v[0] ^ c[0]) | (v[1] ^ c[1]) | (v[2] ^ c[2]) | (v[3] ^ c[3]) |
                         (v[4] ^ c[4]) | (v[5] ^ c[5]) | (v[6] ^ c[6]) | (v[7] ^ c[7])) == 0)
                        continue;
                    memcpy(c, v, 32);
                    sDirty[w] |= 1u << b;
                }
                continue;
            }
            for (m = marks[w]; m; m &= m - 1) {
                b = (uint32_t)__builtin_ctz(m);
                if (memcmp(c + b * 8, v + b * 8, 32)) {
                    memcpy(c + b * 8, v + b * 8, 32);
                    sDirty[w] |= 1u << b;
                }
            }
        }
        return;
    }
    for (b = 0; b < NUM_BLOCKS; b++, v += 8, c += 8) {
        if (!(b % VRAM_PAGE_BLOCKS) && !(pages >> (b / VRAM_PAGE_BLOCKS) & 1)) {
            b += VRAM_PAGE_BLOCKS - 1;
            v += 8 * (VRAM_PAGE_BLOCKS - 1);
            c += 8 * (VRAM_PAGE_BLOCKS - 1);
            continue;
        }
        /* 128 bytes ahead: without an L2 cache (Old 3DS) this halves the
         * time of the 96 KB comparison */
        __builtin_prefetch(v + 32);
        __builtin_prefetch(c + 32);
        if (((v[0] ^ c[0]) | (v[1] ^ c[1]) | (v[2] ^ c[2]) | (v[3] ^ c[3]) |
             (v[4] ^ c[4]) | (v[5] ^ c[5]) | (v[6] ^ c[6]) | (v[7] ^ c[7])) == 0)
            continue;
        memcpy(c, v, 32);
        sDirty[b / 32] |= 1u << (b % 32);
        if (mode == 2 && !(marks[b / 32] >> (b % 32) & 1))
            Unmarked(b);
    }
}

void Scene_DecodeTiles(struct Scene *s)
{
    uint32_t w, i, m, pending;
    for (w = 0; w < sizeof(s->bgPending) / 4; w++) {
        pending = s->bgPending[w];
        s->bgPending[w] = 0;
        for (m = pending; m; m &= m - 1) {
            i = w * 32 + (uint32_t)__builtin_ctz(m);
            Decode16(s->tiles.bg16[i], s->src.vram, i * 32);
            /* a 256-colour tile spans two: decoded once */
            if (!(i & 1) || !(pending >> ((i - 1) % 32) & 1))
                Decode256(s->tiles.bg256[i / 2], s->src.vram, i / 2 * 64);
        }
    }
    for (w = 0; w < 1024 / 32; w++) {
        for (m = s->objPending16[w]; m; m &= m - 1) {
            i = w * 32 + (uint32_t)__builtin_ctz(m);
            Decode16(s->tiles.obj16[i], s->src.vram, OBJ_BASE + i * 32);
        }
        s->objPending16[w] = 0;
        for (m = s->objPending256[w]; m; m &= m - 1)
            Scene_Obj256(s, w * 32 + (uint32_t)__builtin_ctz(m));
    }
}

struct FrameStats gFrameStats;

void Scene_CaptureResources(struct Scene *s)
{
    struct SceneSource *src = &s->src;
    uint16_t dispcnt = REG16(0x00);
    uint16_t e[512];
    int bg;
    uint32_t c;
    uint64_t t0, t1;

    /* what the previous capture changed is forgotten */
    for (bg = 0; bg < 4; bg++) {
        if (s->mapCellsHi[bg] > s->mapCellsLo[bg])
            memset(s->mapCells[bg] + s->mapCellsLo[bg], 0, (s->mapCellsHi[bg] - s->mapCellsLo[bg]) * 4u);
        s->mapCellsLo[bg] = SCENE_MAP_MAX / 32;
        s->mapCellsHi[bg] = 0;
        s->mapWhole[bg] = 0;
        s->mapGenBefore[bg] = s->mapGen[bg];
    }
    if (s->bgTileGen != s->bgTileGenBefore)
        memset(s->bgTilesCaptured, 0, sizeof(s->bgTilesCaptured));
    s->bgTileGenBefore = s->bgTileGen;

    FindChanges(src);
    Platform_ProfileMark(PROF_CAPTURE_VRAM);
    t0 = Platform_Ticks();

    for (bg = 0; bg < 4; bg++) {
        uint16_t cnt = REG16(0x08 + bg * 2);
        /* a layer the game set up but does not display yet keeps its
         * kind (lines show it only where displayed, DecodeLine): the
         * game turns layers on in the first bright frame after a room
         * load, and a renderer can convert their cells in the dark frames
         * before; with the display bit in the kind, turning a layer on
         * set it up again from scratch */
        uint8_t kind = ModeKind(dispcnt, bg);
        uint16_t key = cnt & ~(3 | 0x40 | 0x2000);
        struct SceneLayer *l = &s->layers[bg];
        uint32_t base, end;

        if (!src->valid || kind != src->layerKind[bg] || key != src->layerCnt[bg]) {
            src->layerKind[bg] = kind;
            src->layerCnt[bg] = key;
            Layer(l, src->vram, cnt, kind);
            s->mapGen[bg]++;
            s->mapWhole[bg] = 1;
            continue;
        }
        l->prio = cnt & 3;
        l->wrap = (cnt & 0x2000) != 0;
        if (kind == SCENE_LAYER_OFF)
            continue;
        base = ((cnt >> 8) & 0x1F) * 0x800u;
        end = base + MapBytes(kind, cnt);
        if (end > VRAM_SIZE)
            end = VRAM_SIZE;
        for (c = base / 32; c < end / 32; c++)
            if (DIRTY(c)) {
                Cells(s, bg, src->vram, cnt, c * 32 - base);
                s->mapGen[bg]++;
            }
    }

    t1 = Platform_Ticks();
    gFrameStats.ticks[FS_RES_MAPS] += t1 - t0;
    t0 = t1;

    /* runs of changed blocks: a 256-colour tile spans two blocks and is
     * decoded once */
    for (c = 0; c < NUM_BLOCKS; c++)
        if (DIRTY(c)) {
            uint32_t e = c + 1;
            while (e < NUM_BLOCKS && DIRTY(e))
                e++;
            DecodeTiles(s, src->vram, c * 32, e * 32);
            c = e;
        }
    gFrameStats.ticks[FS_RES_TILES] += Platform_Ticks() - t0;

    memcpy(s->bgPal, PAL, sizeof(s->bgPal));
    memcpy(s->objPal, PAL + 256, sizeof(s->objPal));

    memcpy(e, OAM, sizeof(e));
    s->numSprites = DecodeSprites(e, (dispcnt & 0x40) != 0, s->sprites);
    src->valid = 1;
}

void Scene_Capture(struct Scene *s, void (*perLine)(int y))
{
    static int warned;
    int32_t aff[2][2];
    uint16_t dispcnt, bgcnt[4];
    uint8_t kinds[4];
    /* the display registers DecodeLine reads (0x00-0x55) as of the last
     * line it decoded */
    uint32_t regs[0x58 / 4], now[0x58 / 4];
    int y, bg;

    Scene_CaptureResources(s);
    Platform_ProfileMark(PROF_CAPTURE_RES);
    dispcnt = REG16(0x00);
    for (bg = 0; bg < 4; bg++) {
        bgcnt[bg] = REG16(0x08 + bg * 2);
        kinds[bg] = s->layers[bg].kind;
    }
    aff[0][0] = SignExtend28(REG32(0x28));
    aff[0][1] = SignExtend28(REG32(0x2C));
    aff[1][0] = SignExtend28(REG32(0x38));
    aff[1][1] = SignExtend28(REG32(0x3C));

    /* Most frames: no H-blank DMA, no V-count interrupt within the picture,
     * no per-line callback - nothing changes the display registers between
     * lines, so every line after the first is RepeatLine of the one before
     * (what the loop below finds by comparing the registers line by line:
     * 160 copies and compares of 88 bytes and DMA checks a frame). */
    if (!perLine && !Platform_HasHBlankDma()
        && !((REG16(0x04) & 0x20) && (REG16(0x200) & 4) && (REG16(0x04) >> 8) < SCENE_H)) {
        DecodeLine(aff, kinds, &s->lines[0], 0);
        for (y = 1; y < SCENE_H; y++)
            RepeatLine(aff, &s->lines[y], &s->lines[y - 1], y);
        return;
    }

    for (y = 0; y < SCENE_H; y++) {
        /* V-count match interrupt at the start of line y (the game uses it
         * to stop the H-blank DMA effect below a given line) */
        uint16_t dispstat = REG16(0x04);
        if ((dispstat & 0x20) && (REG16(0x200) & 4) && (dispstat >> 8) == y) {
            uint32_t ref[4];
            RefSnap(ref);
            VcountInterrupt();
            ReloadRef(aff, RefChanged(ref));
        }
        memcpy(now, (const void *)GBA_IO_BASE, sizeof(now));
        now[1] = 0;     /* DISPSTAT, VCOUNT: not read by DecodeLine */
        if (y > 0 && !memcmp(now, regs, sizeof(now))) {
            RepeatLine(aff, &s->lines[y], &s->lines[y - 1], y);
            LineEnd(aff, perLine, y);
            continue;
        }
        memcpy(regs, now, sizeof(now));
        if (!warned) {
            int changed = REG16(0x00) != dispcnt;
            for (bg = 0; bg < 4; bg++)
                changed |= REG16(0x08 + bg * 2) != bgcnt[bg];
            if (changed) {
                warned = 1;
                Platform_Log("scene: display control changed in the middle of a frame (line %d)", y);
            }
        }
        DecodeLine(aff, kinds, &s->lines[y], y);
        LineEnd(aff, perLine, y);
    }
}
