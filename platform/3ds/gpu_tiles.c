/* 3DS GPU renderer (gpu.c): the textures - the atlases of background
 * tiles and sprites, the palettes, the conversion of GBA tiles into
 * texture tiles, and which cells of a layer are brought up to date. */
#include "gpu_internal.h"

/* ---- textures ---- */

/* Morton order inside an 8x8 texture tile: index -> x, y */
uint8_t gMx[64], gMy[64];
/* compared as two words (CheckCell) */
typedef char CellKeyIsTwoWords[sizeof(struct CellKey) == 8 ? 1 : -1];

struct GpuLayer gLayers[4];

static void ListReset(struct GpuLayer *g)
{
    memset(g->head, 0xFF, sizeof(g->head));
    memset(g->ltile, 0xFF, sizeof(g->ltile));
}

static void ListUnlink(struct GpuLayer *g, int ki)
{
    int p = g->lprev[ki], n = g->lnext[ki];
    if (g->ltile[ki] == 0xFFFF)
        return;
    if (p >= 0)
        g->lnext[p] = (int16_t)n;
    else
        g->head[g->ltile[ki]] = (int16_t)n;
    if (n >= 0)
        g->lprev[n] = (int16_t)p;
    g->ltile[ki] = 0xFFFF;
}

static void ListLink(struct GpuLayer *g, int ki, unsigned t)
{
    int h = g->head[t];
    g->lprev[ki] = -1;
    g->lnext[ki] = (int16_t)h;
    if (h >= 0)
        g->lprev[h] = (int16_t)ki;
    g->head[t] = (int16_t)ki;
    g->ltile[ki] = (uint16_t)t;
}

/* Rows of tiled layer bg whose sRowMask (non-empty cells) is current:
 * kept across frames, cleared only for modified map rows or when empty-tile
 * state changes (sRowEmptyGen). */
uint64_t gRowOk[4];
static uint32_t sRowEmptyGen[4];
#define ATLAS_TILES (ATLAS / 8)     /* tiles per atlas row */

C3D_Tex gBgAtlas;    /* tiled layer bg: quadrant (bg & 1, bg >> 1) */
C3D_Tex gObjAtlas;   /* sprite i: slot i (64x64, column i & 15, row i >> 4) */

struct SpriteKey {
    uint16_t tile, row, col, pal, gen, pgen;
    uint8_t w, h, c256, valid;
};

C3D_Tex gSpriteTex[128];                         /* affine sprites without an atlas slot */
/* [target][index]: target 0 sprite atlas slot i, 1 own texture of sprite i,
 * 2 affine slot j of the sprite atlas */
static struct SpriteKey sSpriteKeys[3][128];
static uint8_t sSpriteExtW[3][128], sSpriteExtH[3][128];    /* cells written */
int8_t gAffSlotOf[128];      /* sprite -> affine slot, -1 none */
int16_t gAffOwner[AFF_SLOTS];   /* slot -> sprite, -1 free */
int gAffInit, gAffAtlas = -1;    /* CVAOS_AFF_ATLAS=0: only own textures */
unsigned long gStatAffOwn;   /* affine sprites drawn from an own texture (no slot) */
C3D_Tex gDummyTex;   /* unit 2 when no own texture is needed */

static uint16_t *SlotCell(int slot, int cx, int cy)
{
    return AtlasTile(&gObjAtlas, (slot & 15) * 8 + cx, (slot >> 4) * 8 + cy);
}

/* ---- palettes and per-colour change history ---- */

uint16_t gConvPal[512];      /* RGBA5551 of the scene palettes */
uint16_t gLastPal[512];
uint16_t gBgAllGen;
static uint16_t sBankGen[32], sObjAllGen;

static uint16_t Rgba5551(uint16_t c)
{
    return (uint16_t)(((c & 31) << 11) | (((c >> 5) & 31) << 6) | (((c >> 10) & 31) << 1) | 1);
}

/* Palettes for tile conversion, colour index 0 transparent: [0] for
 * 16-colour tiles (the first colour of every bank), [1] for 256-colour
 * tiles (only the first colour of the BG and the sprite palette). */
static uint16_t sTexPal[2][512];

/* Palette animation shortcut: GBA rooms often animate a few colours of a
 * bank (water, torches). Each bank records which colours changed over its
 * last PAL_HIST generations and each 4bpp tile caches the colour mask it
 * uses, so unaffected cells and sprites skip reconversion (index 0 is
 * always transparent). */
#define PAL_HIST 16

static uint16_t sBankChanged[32][PAL_HIST];     /* [bank][generation % PAL_HIST]: colours changed */
static uint16_t sUsedBg16[2048], sUsedObj16[1024];
static uint32_t sUsedBg16Gen[2048], sUsedObj16Gen[1024];    /* tile generation + 1 of the mask, 0 none */
unsigned long gStatPalSkipped;   /* conversions a palette change did not need */
unsigned long gStatDark;        /* frames black whatever the layers hold (FrameDark) */
unsigned long gStatDarkCells;   /* cells they converted ahead */

/* The colours (bit c = colour index c) a 16-colour tile uses, from its 32
 * bytes in VRAM (tiles are decoded only for the software renderer, see
 * Scene_DecodeTiles). */
static uint16_t RawColours(const uint8_t *v)
{
    uint32_t m = 0;
    int k;
    for (k = 0; k < 32; k++)
        m |= 1u << (v[k] & 15) | 1u << (v[k] >> 4);
    return (uint16_t)m;
}

static uint16_t UsedBg16(const struct Scene *s, unsigned t)
{
    if (sUsedBg16Gen[t] != s->gen16[t] + 1u) {
        sUsedBg16[t] = RawColours(s->src.vram + t * 32u);
        sUsedBg16Gen[t] = s->gen16[t] + 1u;
    }
    return sUsedBg16[t];
}

static uint16_t UsedObj16(const struct Scene *s, unsigned t)
{
    if (sUsedObj16Gen[t] != s->genObj16[t] + 1u) {
        /* sprite tiles too are decoded only for the software renderer */
        sUsedObj16[t] = RawColours(s->src.vram + 0x10000u + t * 32u);
        sUsedObj16Gen[t] = s->genObj16[t] + 1u;
    }
    return sUsedObj16[t];
}

/* Whether colours in used of bank b changed after its generation gen
 * (unknown, so yes, for generations no longer remembered). */
static int PalHits(int b, uint16_t gen, uint16_t used)
{
    uint16_t n = (uint16_t)(sBankGen[b] - gen), m = 0, g;
    if (n >= PAL_HIST)
        return 1;
    for (g = 1; g <= n; g++)
        m |= sBankChanged[b][(uint16_t)(gen + g) % PAL_HIST];
    return (m & used & 0xFFFEu) != 0;
}

void UpdatePalettes(const struct Scene *s)
{
    int b, i;
    for (b = 0; b < 32; b++) {
        const uint16_t *p = b < 16 ? s->bgPal + b * 16 : s->objPal + (b - 16) * 16;
        uint16_t changed = 0;
        if (!memcmp(p, gLastPal + b * 16, 32))
            continue;
        for (i = 0; i < 16; i++)
            if (p[i] != gLastPal[b * 16 + i])
                changed |= (uint16_t)(1u << i);
        sBankChanged[b][(uint16_t)(sBankGen[b] + 1) % PAL_HIST] = changed;
        memcpy(gLastPal + b * 16, p, 32);
        for (i = 0; i < 16; i++)
            gConvPal[b * 16 + i] = sTexPal[0][b * 16 + i] = sTexPal[1][b * 16 + i] = Rgba5551(p[i]);
        sTexPal[0][b * 16] = 0;
        if (b == 0 || b == 16)
            sTexPal[1][b * 16] = 0;
        sBankGen[b]++;
        if (b < 16)
            gBgAllGen++;
        else
            sObjAllGen++;
    }
}

/* ---- tile conversion ----
 * Each 8x8 tile converts into 64 Morton-ordered RGBA5551 texels. Pairs of
 * horizontally adjacent pixels share one byte in 4bpp VRAM and adjacent
 * Morton slots (2p, 2p+1), so 4bpp tiles decode as 32 pairs through per-bank
 * 256-entry lookup tables (normal and H-flipped), rebuilt when the bank
 * changes. 8bpp tiles decode in pairs from raw VRAM bytes. */
#define OBJ_VRAM 0x10000u       /* sprite tiles in the scene's copy of VRAM */

uint32_t gTcFrame;           /* frame number */
unsigned long gStatTiles;    /* tiles converted (cells and sprite cells) */
/* what made layers check cells again, and the cells checked / converted:
 * whole layers (set up again or not following every capture), cells
 * dropped for a new map entry or tile, layers scanned for new tiles */
unsigned long gStatPalChange, gStatTileChange, gStatMapChange, gStatChecked, gStatConverted;
unsigned long gStatMapCells, gStatTileCells, gStatTileScans;
/* the same for the last frame alone (long-frame log), and layer textures
 * re-dimensioned in it */
unsigned long gLastChecked, gLastConverted, gLastTiles, gLastResized;
unsigned long gLayerChecked[4], gLayerConverted[4];   /* this frame, per layer (long-frame log) */

static uint8_t sPairSrc[4][32];     /* [flip][pair]: source byte of a 16-colour tile */
static uint8_t sPair256[4][32];     /* [flip][pair]: lower source pixel of the pair (256 colours) */
uint32_t (*gPairLut)[2][256];    /* [bank][swapped][byte]: two texels */
static uint32_t sPairLutGen[32];        /* bank generation + 1 the table holds, 0 none */

void InitPairs(void)
{
    int f, p;
    for (f = 0; f < 4; f++)
        for (p = 0; p < 32; p++) {
            int x = gMx[2 * p], y = gMy[2 * p];         /* x even */
            int sy = (f & 2) ? 7 - y : y;
            int sx = (f & 1) ? 6 - x : x;               /* the pair's left source pixel */
            sPairSrc[f][p] = (uint8_t)(sy * 4 + sx / 2);
            sPair256[f][p] = (uint8_t)(sy * 8 + sx);
        }
}

static const uint32_t *PairLut(int bank, int swapped)
{
    if (sPairLutGen[bank] != sBankGen[bank] + 1u) {
        const uint16_t *pal = sTexPal[0] + bank * 16;
        uint32_t (*t)[256] = gPairLut[bank];
        int b;
        for (b = 0; b < 256; b++) {
            t[0][b] = pal[b & 15] | (uint32_t)pal[b >> 4] << 16;
            t[1][b] = pal[b >> 4] | (uint32_t)pal[b & 15] << 16;
        }
        sPairLutGen[bank] = sBankGen[bank] + 1u;
    }
    return gPairLut[bank][swapped];
}

/* ---- LA8 index-tile conversion ----
 * Palette-independent LA8 texels (index << 8 | alpha) for GPU LUT lookup
 * (gpu_palette.c). A single 1 KiB bank-0 pair table stays inside the Old 3DS
 * 16 KiB L1 cache; the bank nibble is merged via bitmask OR (non-zero texels
 * have 0xFF in the low byte, so (pair << 8) masks active texels). */
int gPalLut;                 /* BG atlas holds index textures */
/* Lighting bound state and GPU pass savings toggle (gGpuSave: skips lighting
 * on alpha-only passes W/A/Y1, omits plain backdrop draws over clear colour,
 * and merges B2/Y2 draws when all visible layers are second targets). */
int gLightOn, gGpuSave = 1;
unsigned gLightFrames;
/* byte -> two texels of bank 0 (low nibble in the low half); [1] the halves
 * swapped (a horizontal flip, for tiles_arm.S) */
static uint32_t sIdxPairs[2][256];
static uint16_t sIdx256[256];

static uint16_t IndexTexel(int index, int colour)
{
    return colour ? (uint16_t)(index << 8 | 0xFF) : 0;
}

void InitIndexTables(void)
{
    int b;
    for (b = 0; b < 256; b++) {
        sIdxPairs[0][b] = IndexTexel(b & 15, b & 15) | (uint32_t)IndexTexel(b >> 4, b >> 4) << 16;
        sIdxPairs[1][b] = sIdxPairs[0][b] >> 16 | sIdxPairs[0][b] << 16;
        sIdx256[b] = IndexTexel(b, b);
    }
}

#ifdef __arm__
/* Hand-scheduled ARMv6 tile decoders (tiles_arm.S); verified at start-up by
 * CheckConvertIdx16. */
void Idx16Tile3ds(uint32_t *dst, const uint8_t *src, uint32_t bankFlip, const uint32_t lut[2][256]);
void Pair16Tile3ds(uint32_t *dst, const uint8_t *src, int flip, const uint32_t *lut);
#else
/* Reference C 4bpp index-tile decoders (used on non-ARM builds). */
#define MORTON_X(k) (((k) & 1) | (((k) >> 1) & 2) | (((k) >> 2) & 4))
#define MORTON_Y(k) ((((k) >> 1) & 1) | (((k) >> 2) & 2) | (((k) >> 3) & 4))
#define PAIR_SRC(f, p) ((((f) & 2) ? 7 - MORTON_Y(2 * (p)) : MORTON_Y(2 * (p))) * 4 \
                        + ((((f) & 1) ? 6 - MORTON_X(2 * (p)) : MORTON_X(2 * (p))) >> 1))

static inline __attribute__((always_inline)) uint32_t IdxPair(uint32_t t, uint32_t bank2, int swap)
{
    if (swap)
        t = t >> 16 | t << 16;
    return t | (bank2 & (t << 8));
}

#define IDX_PAIR(f, p) IdxPair(lut[src[PAIR_SRC(f, p)]], bank2, (f) & 1)
#define IDX_PAIRS8(f, p) do { \
        uint32_t a0 = IDX_PAIR(f, p), a1 = IDX_PAIR(f, p + 1), a2 = IDX_PAIR(f, p + 2), a3 = IDX_PAIR(f, p + 3); \
        uint32_t a4 = IDX_PAIR(f, p + 4), a5 = IDX_PAIR(f, p + 5), a6 = IDX_PAIR(f, p + 6), a7 = IDX_PAIR(f, p + 7); \
        d[p] = a0; d[p + 1] = a1; d[p + 2] = a2; d[p + 3] = a3; \
        d[p + 4] = a4; d[p + 5] = a5; d[p + 6] = a6; d[p + 7] = a7; \
    } while (0)
#define DEF_CONVERT_IDX16(f) \
    static __attribute__((noinline)) void ConvertIdx16_##f(uint32_t *restrict d, const uint8_t *restrict src, uint32_t bank2) \
    { \
        const uint32_t *lut = sIdxPairs[0]; \
        IDX_PAIRS8(f, 0); \
        IDX_PAIRS8(f, 8); \
        IDX_PAIRS8(f, 16); \
        IDX_PAIRS8(f, 24); \
    }
DEF_CONVERT_IDX16(0)
DEF_CONVERT_IDX16(1)
DEF_CONVERT_IDX16(2)
DEF_CONVERT_IDX16(3)
#endif

static void ConvertIdx16(uint16_t *dst, const uint8_t *src, int bank, int flip)
{
    uint32_t bank2 = (uint32_t)bank << 12 | (uint32_t)bank << 28;
#ifdef __arm__
    Idx16Tile3ds((uint32_t *)dst, src, bank2 | (uint32_t)(flip & 3), sIdxPairs);
#else
    switch (flip & 3) {
    case 0: ConvertIdx16_0((uint32_t *)dst, src, bank2); break;
    case 1: ConvertIdx16_1((uint32_t *)dst, src, bank2); break;
    case 2: ConvertIdx16_2((uint32_t *)dst, src, bank2); break;
    default: ConvertIdx16_3((uint32_t *)dst, src, bank2); break;
    }
#endif
    gStatTiles++;
}

/* Start-up check of ConvertIdx16 against the texel definition (every bank
 * and flip, tiles of every byte value); 0 when it matches. */
int CheckConvertIdx16(void)
{
    uint8_t src[32];
    uint16_t out[64];
    int bank, f, t, p, bad = 0;
    for (t = 0; t < 8; t++) {
        for (p = 0; p < 32; p++)
            src[p] = (uint8_t)(t * 32 + p * 7 + t);
        for (bank = 0; bank < 16; bank++)
            for (f = 0; f < 4; f++) {
                ConvertIdx16(out, src, bank, f);
                for (p = 0; p < 32; p++) {
                    int b = src[sPairSrc[f][p]], l = b & 15, h = b >> 4;
                    uint16_t lo = IndexTexel(bank * 16 + l, l), hi = IndexTexel(bank * 16 + h, h);
                    if (out[2 * p] != ((f & 1) ? hi : lo) || out[2 * p + 1] != ((f & 1) ? lo : hi))
                        bad++;
                }
            }
    }
    gStatTiles = 0;
    return bad;
}

/* 16-colour tile (32 bytes of VRAM) through a pair table (in order for
 * flip & 1 clear, swapped for set). */
static void Convert16(uint16_t *dst, const uint8_t *src, const uint32_t *lut, int flip)
{
    uint32_t *d = (uint32_t *)dst;
#ifdef __arm__
    Pair16Tile3ds(d, src, flip & 3, lut);
#else
    const uint8_t *o = sPairSrc[flip];
    int p;
    for (p = 0; p < 32; p += 4) {
        d[p] = lut[src[o[p]]];
        d[p + 1] = lut[src[o[p + 1]]];
        d[p + 2] = lut[src[o[p + 2]]];
        d[p + 3] = lut[src[o[p + 3]]];
    }
#endif
    gStatTiles++;
}

/* 256-colour tile (64 indices, row by row: VRAM or a decoded sprite tile)
 * through lut (256 entries). */
static void Convert256(uint16_t *dst, const uint8_t *src, const uint16_t *lut, int flip)
{
    const uint8_t *o = sPair256[flip];
    uint32_t *d = (uint32_t *)dst;
    int p;
    if (flip & 1) {
        for (p = 0; p < 32; p++)
            d[p] = lut[src[o[p] + 1]] | (uint32_t)lut[src[o[p]]] << 16;
    } else {
        for (p = 0; p < 32; p++)
            d[p] = lut[src[o[p]]] | (uint32_t)lut[src[o[p] + 1]] << 16;
    }
    gStatTiles++;
}

void InitTexFmt(C3D_Tex *t, int w, int h, int wrap, GPU_TEXCOLOR fmt)
{
    if (!C3D_TexInit(t, (u16)w, (u16)h, fmt))
        Platform_Fatal("gpu: cannot allocate a %dx%d texture", w, h);
    C3D_TexSetFilter(t, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(t, wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER, wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER);
    t->border = 0;
    memset(t->data, 0, (size_t)w * h * 2);
    CacheStore(t->data, (size_t)w * h * 2);
}

void InitTex(C3D_Tex *t, int w, int h, int wrap)
{
    InitTexFmt(t, w, h, wrap, GPU_RGBA5551);
}

/* Whether layer l's texture has the palette applied (else: indices). */
static int Baked(const struct SceneLayer *l)
{
    return !gPalLut || l->kind == SCENE_LAYER_AFFINE;
}

/* log2 of the cells per map row (map widths are powers of two; the ARM11
 * has no divide instruction, and this runs for every visible cell) */
static int RowShift(const struct SceneLayer *l)
{
    return __builtin_ctz((unsigned)l->w) - 3;
}

/* Texture tile of layer bg's map cell i, and its key index. */
static uint16_t *CellTile(const struct SceneLayer *l, struct GpuLayer *g, int bg, int i, int *key)
{
    int sh = RowShift(l), cx = i & ((1 << sh) - 1), cy = i >> sh;
    if (g->own) {
        *key = i;
        return (uint16_t *)g->tex.data + i * 64;
    }
    *key = (cy + g->rowOff) * 64 + cx;
    return AtlasTile(&gBgAtlas, (bg & 1) * 64 + cx, (bg >> 1) * 64 + g->rowOff + cy);
}

/* Zero an empty 8x8 texture tile (128 bytes) in 16 inline STRD stores,
 * avoiding memset call overhead on hot cell updates. */
static inline __attribute__((always_inline)) void ClearTile(uint16_t *dst)
{
#ifdef __arm__
    uint64_t z = 0;
    __asm__ volatile("strd %1, %H1, [%0]\n\tstrd %1, %H1, [%0, #8]\n\tstrd %1, %H1, [%0, #16]\n\t"
                     "strd %1, %H1, [%0, #24]\n\tstrd %1, %H1, [%0, #32]\n\tstrd %1, %H1, [%0, #40]\n\t"
                     "strd %1, %H1, [%0, #48]\n\tstrd %1, %H1, [%0, #56]\n\tstrd %1, %H1, [%0, #64]\n\t"
                     "strd %1, %H1, [%0, #72]\n\tstrd %1, %H1, [%0, #80]\n\tstrd %1, %H1, [%0, #88]\n\t"
                     "strd %1, %H1, [%0, #96]\n\tstrd %1, %H1, [%0, #104]\n\tstrd %1, %H1, [%0, #112]\n\t"
                     "strd %1, %H1, [%0, #120]"
                     : : "r"(dst), "r"(z) : "memory");
#else
    memset(dst, 0, 128);
#endif
}

/* Convert map cell i of layer l into its texture tile dst. */
static void ConvertCell(const struct Scene *s, const struct SceneLayer *l, int i, uint16_t *dst)
{
    const struct SceneTileRef c = l->map[i];

    if (c.tile == SCENE_NO_TILE) {
        ClearTile(dst);
        return;
    }
    if (!Baked(l)) {
        if (l->c256)
            Convert256(dst, s->src.vram + c.tile * 64u, sIdx256, c.flip);
        else
            ConvertIdx16(dst, s->src.vram + c.tile * 32u, c.pal, c.flip);
    } else if (l->c256) {
        Convert256(dst, s->src.vram + c.tile * 64u, sTexPal[1], c.flip);
    } else {
        Convert16(dst, s->src.vram + c.tile * 32u, PairLut(c.pal, c.flip & 1), c.flip);
    }
}

/* Bring texture tile dst (key ki: CellTile) of map cell i up to date
 * (marks it valid); returns 1 if it was converted. */
static int CheckCell(const struct Scene *s, const struct SceneLayer *l, struct GpuLayer *g, int i, int ki,
                     uint16_t *dst)
{
    const struct SceneTileRef *c = &l->map[i];
    struct CellKey k;
    uint32_t a[2], b[2];

    g->valid[ki >> 5] |= 1u << (ki & 31);
    gStatChecked++;
    k.tile = c->tile;
    k.pal = c->pal;
    k.flip = c->flip;
    if (c->tile == SCENE_NO_TILE) {
        k.tgen = 0;
        k.pgen = 0;
        k.pal = 0;
        k.flip = 0;
    } else {
        unsigned t = l->c256 ? c->tile * 2u : c->tile;
        g->usedTiles[t >> 5] |= (l->c256 ? 3u : 1u) << (t & 31);
        k.tgen = l->c256 ? s->gen256[c->tile] : s->gen16[c->tile];
        k.pgen = !Baked(l) ? 0 : l->c256 ? gBgAllGen : sBankGen[c->pal];
    }
    if (g->lists && g->ltile[ki] != k.tile) {
        ListUnlink(g, ki);
        if (k.tile != SCENE_NO_TILE)
            ListLink(g, ki, k.tile);
    }
    memcpy(a, &k, sizeof(a));
    memcpy(b, &g->keys[ki], sizeof(b));
    if (a[0] == b[0] && a[1] == b[1])
        return 0;
    if (Baked(l) && !l->c256 && k.tile != SCENE_NO_TILE && k.tile == g->keys[ki].tile
        && k.tgen == g->keys[ki].tgen && k.pal == g->keys[ki].pal && k.flip == g->keys[ki].flip
        && !PalHits(k.pal, g->keys[ki].pgen, UsedBg16(s, k.tile))) {
        g->keys[ki].pgen = k.pgen;  /* a palette change that left the cell's colours alone */
        gStatPalSkipped++;
        return 0;
    }
    g->keys[ki] = k;
    ConvertCell(s, l, i, dst);
    gStatConverted++;
    return 1;
}

/* CheckCell for index textures (not Baked: the key has no palette
 * generation, no palette shortcut), the key built and compared as its two
 * words: what a room load does for every visible cell (~2500). The layer's
 * constants come in as arguments (ConvertSpan reads them once): with
 * -fno-strict-aliasing every store here could change them, and GCC read
 * them again after each. The callers count gStatChecked and
 * gStatConverted. */
typedef char CellKeyWords[offsetof(struct CellKey, pgen) == 4 && offsetof(struct CellKey, pal) == 6
                          && offsetof(struct CellKey, flip) == 7 && offsetof(struct GpuLayer, keys) % 4 == 0
                          ? 1 : -1];

static inline __attribute__((always_inline)) int CheckIdxCell(struct GpuLayer *g, const uint8_t *vram,
                                                              const uint16_t *gen, int c256, int lists,
                                                              uint32_t *valid, uint32_t *used, uint32_t *keys,
                                                              const struct SceneTileRef *c, int ki, uint16_t *dst)
{
    unsigned tile = c->tile, pal = c->pal, flip = c->flip;
    uint32_t w0, w1, *key = keys + 2 * ki;

    valid[ki >> 5] |= 1u << (ki & 31);
    if (tile == SCENE_NO_TILE) {
        w0 = tile;
        w1 = 0;
    } else {
        if (c256)
            used[(tile * 2u) >> 5] |= 3u << ((tile * 2u) & 31);
        else
            used[tile >> 5] |= 1u << (tile & 31);
        w0 = tile | (uint32_t)gen[tile] << 16;
        w1 = pal << 16 | flip << 24;
    }
    if (lists && g->ltile[ki] != tile) {
        ListUnlink(g, ki);
        if (tile != SCENE_NO_TILE)
            ListLink(g, ki, tile);
    }
    if (key[0] == w0 && key[1] == w1)
        return 0;
    key[0] = w0;
    key[1] = w1;
    if (tile == SCENE_NO_TILE)
        ClearTile(dst);
    else if (c256)
        Convert256(dst, vram + tile * 64u, sIdx256, (int)flip);
    else
        ConvertIdx16(dst, vram + tile * 32u, (int)pal, (int)flip);
    return 1;
}

/* ---- dirty cell invalidation and dual atlas halves ---- */

/* Whether texture tile ki (CellTile) must be checked: not since the map or
 * the tiles changed, or (palette applied) its palette bank changed since it
 * was converted. */
static int Stale(const struct SceneLayer *l, const struct GpuLayer *g, int ki)
{
    const struct CellKey *k = &g->keys[ki];
    if (!((g->valid[ki >> 5] >> (ki & 31)) & 1))
        return 1;
    if (!Baked(l) || k->tile == SCENE_NO_TILE || k->pgen == (l->c256 ? gBgAllGen : sBankGen[k->pal]))
        return 0;
    gStatPalChange++;
    return 1;
}

/* Clear the valid bits of the map cells the last capture decoded again
 * (scene bit i = map cell i; a tiled layer's key is cy * 64 + cx);
 * returns how many were set. */
static int DropMapCells(const struct Scene *s, const struct SceneLayer *l, struct GpuLayer *g, int bg)
{
    const uint32_t *cells = s->mapCells[bg];
    int w, n = 0, wide = g->own || l->w / 8 == 64;

    for (w = s->mapCellsLo[bg]; w < s->mapCellsHi[bg]; w++) {
        /* 32 cells per map row: map word w is row w, key word 2w */
        uint32_t *v = &g->valid[(wide ? w : w * 2) + g->rowOff * 2];
        n += __builtin_popcount(*v & cells[w]);
        *v &= ~cells[w];
        if (cells[w] && !g->own)
            gRowOk[bg] &= ~(1ull << (w * 32 / (l->w / 8)));
    }
    gStatMapCells += (unsigned long)n;
    return n;
}

static int DropHalfTiles(struct GpuLayer *g, int h, const uint32_t *mask);

/* Clear the valid bits of the cells that show a tile the last capture
 * captured again; only the valid cells are looked at, and only when the
 * layer has used one of those tiles at all. Returns how many were set. */
static int DropTileCells(const struct Scene *s, const struct SceneLayer *l, struct GpuLayer *g)
{
    const uint32_t *captured = s->bgTilesCaptured;
    uint32_t hit = 0;
    int w, n = 0, cw = l->w / 8, sh = RowShift(l), words = g->own ? (cw * (l->h / 8) + 31) / 32 : (l->h / 8) * 2;

    for (w = 0; w < 2048 / 32; w++)
        hit |= g->usedTiles[w] & captured[w];
    if (!hit)
        return 0;
    gStatTileScans++;
    if (g->lists && g->halved) {
        /* only the half in use: the other one catches up when used again */
        n = DropHalfTiles(g, g->rowOff ? 1 : 0, captured);
        gStatTileCells += (unsigned long)n;
        return n;
    }
    if (g->lists) {
        for (w = 0; w < 2048 / 32; w++) {
            uint32_t m;
            for (m = g->usedTiles[w] & captured[w]; m; m &= m - 1) {
                int ki;
                for (ki = g->head[w * 32 + __builtin_ctz(m)]; ki >= 0; ki = g->lnext[ki])
                    if ((g->valid[ki >> 5] >> (ki & 31)) & 1) {
                        g->valid[ki >> 5] &= ~(1u << (ki & 31));
                        n++;
                    }
            }
        }
        gStatTileCells += (unsigned long)n;
        return n;
    }
    for (w = 0; w < words; w++) {
        uint32_t m, drop = 0;
        int base;
        if (g->own) {
            base = w * 32;
        } else {
            if ((w & 1) * 32 >= cw)
                continue;   /* a 32-cell wide map has no second key word */
            base = ((w >> 1) << sh) + (w & 1) * 32;
        }
        for (m = g->valid[w + g->rowOff * 2]; m; m &= m - 1) {
            int b = __builtin_ctz(m);
            unsigned t = l->map[base + b].tile;
            if (t == SCENE_NO_TILE)
                continue;
            if (l->c256)
                t *= 2;     /* tiles 2t and 2t + 1: one bit pair */
            if ((captured[t >> 5] >> (t & 31)) & (l->c256 ? 3u : 1u))
                drop |= 1u << b;
        }
        n += __builtin_popcount(drop);
        g->valid[w + g->rowOff * 2] &= ~drop;
    }
    gStatTileCells += (unsigned long)n;
    return n;
}

/* What a layer is set up as (kind and BGxCNT without priority, mosaic and
 * wrapping), never 0. */
static uint32_t LayerSetup(const struct Scene *s, int bg)
{
    return 1u << 24 | (uint32_t)s->src.layerKind[bg] << 16 | s->src.layerCnt[bg];
}

static int sHalves = -1, sTileLists = -1;    /* CVAOS_ATLAS_HALVES=0, CVAOS_TILE_LISTS=0: off */

/* Clear the valid bits of half h's cells whose map entries lie in the
 * blocks of BG VRAM set in mask (bit b: 32-byte block b, 16 entries, half
 * a map row); returns how many were set. setup[h] is a tiled map at most
 * 512x256: one or two screen blocks side by side. */
static int DropHalfMap(struct GpuLayer *g, int h, const uint32_t *mask)
{
    uint16_t cnt = (uint16_t)g->setup[h];
    int w0 = ((cnt >> 8) & 31) * (0x800 / 32) / 32, nw = (cnt >> 14) & 1 ? 4 : 2, w, n = 0;

    for (w = 0; w < nw && w0 + w < 2048 / 32; w++) {
        uint32_t m;
        for (m = mask[w0 + w]; m; m &= m - 1) {
            int j = w * 32 + __builtin_ctz(m), e = j % 64 * 16;
            int ki = (e / 32 + h * 32) * 64 + j / 64 * 32 + e % 32;
            n += __builtin_popcount(g->valid[ki >> 5] & (0xFFFFu << (ki & 31)));
            g->valid[ki >> 5] &= ~(0xFFFFu << (ki & 31));
        }
    }
    return n;
}

/* Clear the valid bits of half h's cells listed under the tiles set in
 * mask (16-colour numbering); returns how many were set. */
static int DropHalfTiles(struct GpuLayer *g, int h, const uint32_t *mask)
{
    int w, n = 0;

    for (w = 0; w < 2048 / 32; w++) {
        uint32_t m;
        for (m = mask[w] & g->usedTiles[w]; m; m &= m - 1) {
            int ki;
            for (ki = g->head[w * 32 + __builtin_ctz(m)]; ki >= 0; ki = g->lnext[ki])
                if ((ki >> 11) == h && ((g->valid[ki >> 5] >> (ki & 31)) & 1)) {
                    g->valid[ki >> 5] &= ~(1u << (ki & 31));
                    n++;
                }
        }
    }
    return n;
}

/* Half h used again: drop its cells whose tile or map entry block has
 * another generation than when it was left (seen[h]); returns how many. */
static int CatchUp(const struct Scene *s, struct GpuLayer *g, int h)
{
    uint32_t changed[2048 / 32];
    const uint16_t *now = s->gen16, *was = g->seen[h];
    int i, n;

    memset(changed, 0, sizeof(changed));
    for (i = 0; i < 2048; i++)
        if (now[i] != was[i])
            changed[i >> 5] |= 1u << (i & 31);
    n = DropHalfMap(g, h, changed) + DropHalfTiles(g, h, changed);
    memcpy(g->seen[h], s->gen16, sizeof(g->seen[h]));
    return n;
}

/* The half in use followed this capture (its cells were dropped): its
 * seen[] takes the generations of the blocks captured. */
static void SeenCaptured(const struct Scene *s, struct GpuLayer *g)
{
    uint16_t *seen = g->seen[g->rowOff ? 1 : 0];
    int w;

    for (w = 0; w < 2048 / 32; w++) {
        uint32_t m;
        for (m = s->bgTilesCaptured[w]; m; m &= m - 1) {
            int b = w * 32 + __builtin_ctz(m);
            seen[b] = s->gen16[b];
        }
    }
}

static void ResetCells(struct GpuLayer *g)
{
    memset(g->valid, 0, sizeof(g->valid));
    memset(g->usedTiles, 0, sizeof(g->usedTiles));
    ListReset(g);
    g->resumable[0] = g->resumable[1] = 0;
}

/* A tiled layer set up again: which half of its atlas quadrant it uses
 * (rowOff) and whether it keeps tile lists. A map up to 256 pixels tall
 * goes to the half that holds its setup, else to the half not in use, so
 * that the present setup is kept; a taller map takes both. The keys still
 * say what every cell holds, so the cells of a setup coming back are only
 * checked.
 * followed: the layer saw every capture until this one, so this capture's
 * changes are all that is unknown about its cells. */
static void ChooseHalf(const struct Scene *s, const struct SceneLayer *l, struct GpuLayer *g, int bg, int followed)
{
    uint32_t key = LayerSetup(s, bg);
    int cur = g->rowOff ? 1 : 0, other = 1 - cur, listed = g->lists, halved = g->halved, resumed, dropped = 0;

    if (sHalves < 0) {
        sHalves = EnvOn("CVAOS_ATLAS_HALVES");
        sTileLists = EnvOn("CVAOS_TILE_LISTS");
        Platform_Log("gpu: atlas halves %s, tile lists %s", sHalves ? "on" : "off", sTileLists ? "on" : "off");
    }
    g->lists = sTileLists && !l->c256;
    g->halved = !l->c256 && l->h <= 256 && sHalves;
    if (!g->halved) {
        ResetCells(g);
        g->rowOff = 0;
        g->setup[0] = key;
        g->setup[1] = 0;
        return;
    }
    if (!followed || !listed || !g->lists || !halved || g->setup[cur] == key) {
        /* nothing to keep up to date from: the valid bits start over (the
         * keys still say what every cell holds) */
        ResetCells(g);
        if (g->setup[cur] != key) {
            cur = other;
            g->setup[cur] = key;    /* found there, or taking the half not in use */
            Platform_Log("gpu: bg%d half -> %d (start over: followed %d, lists %d/%d, halved %d)", bg, cur, followed,
                         listed, g->lists, halved);
        }
        g->rowOff = cur * 32;
        memcpy(g->seen[cur], s->gen16, sizeof(g->seen[cur]));
        return;
    }
    /* leaving half cur: it stays as of the last capture it followed (its
     * valid bits and seen[cur]); this capture reaches it with the rest
     * when it is used again (CatchUp) */
    resumed = g->setup[other] == key && g->resumable[other];
    if (resumed) {
        dropped = CatchUp(s, g, other);
    } else {
        memset(g->valid + other * 64, 0, 64 * sizeof(g->valid[0]));
        memcpy(g->seen[other], s->gen16, sizeof(g->seen[other]));
        g->setup[other] = key;
    }
    g->resumable[cur] = 1;
    g->resumable[other] = 0;
    g->rowOff = other * 32;
    if (resumed)
        Platform_Log("gpu: bg%d half %d -> %d (resumed, %d cells to check)", bg, cur, other, dropped);
    else
        Platform_Log("gpu: bg%d half %d -> %d (new)", bg, cur, other);
}

/* ---- layer preparation and visible-span conversion ---- */

/* what PrepareLayer did to each layer this frame: -2 off, -1 every cell,
 * else the cells it dropped (the log after dark frames) */
int gPrepInfo[4];

/* Layer texture setup for this frame (before the draws are recorded: they
 * use the texture's size and wrapping): storage, size, wrapping, and which
 * cells must be checked again. */
void PrepareLayer(const struct Scene *s, int bg)
{
    gPrepInfo[bg] = -2;
    const struct SceneLayer *l = &s->layers[bg];
    struct GpuLayer *g = &gLayers[bg];
    int own, whole = 0, dropped = 0, followed;

    if (l->kind == SCENE_LAYER_OFF)
        return;
    own = l->kind == SCENE_LAYER_AFFINE;
    followed = g->used && own == g->own && g->mapGen == s->mapGenBefore[bg] && g->tileGen == s->bgTileGenBefore;
    if (!g->used || own != g->own) {
        /* tiled <-> affine: the cells live elsewhere now */
        memset(g->keys, 0xFF, sizeof(g->keys));     /* no cell matches */
        g->own = own;
        g->used = 1;
        g->w = 0;
        g->lists = 0;       /* tiled: set up again below (ChooseHalf) */
        g->rowOff = 0;
        g->setup[0] = g->setup[1] = 0;
        g->halved = 0;
        g->resumable[0] = g->resumable[1] = 0;
    }
    if (g->w != l->w || g->h != l->h) {
        if (own) {
            /* The texture memory is allocated once, for a 512x512 map or
             * the largest map since, and only re-dimensioned when the map
             * size changes (a room change): allocating and clearing it
             * then cost milliseconds. Texture tile i stays at the same
             * place, so keys[i] still says what it holds. */
            size_t bytes = (size_t)l->w * l->h * 2;
            if (!g->alloc || bytes > g->cap) {
                int side = l->w > 512 || l->h > 512 ? (l->w > l->h ? l->w : l->h) : 512;
                if (g->alloc)
                    C3D_TexDelete(&g->tex);
                InitTex(&g->tex, side, side, 1);
                g->cap = (size_t)side * side * 2;
                g->alloc = 1;
                memset(g->keys, 0xFF, sizeof(g->keys));
            }
            g->tex.width = (u16)l->w;
            g->tex.height = (u16)l->h;
            g->tex.size = bytes;
        }
        /* atlas cells keep their place (key cy * 64 + cx) at any size */
        gLastResized++;
        g->w = l->w;
        g->h = l->h;
        whole = 1;
    }
    /* affine layers without wrapping are transparent outside the map */
    if (own)
        C3D_TexSetWrap(&g->tex, l->wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER, l->wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER);
    /* map cells or BG tiles changed: those cells are checked again
     * (palettes: Stale); every cell when the layer was set up again or
     * this layer missed a capture (its generation is not the one before
     * the last capture) */
    if (!whole && g->mapGen != s->mapGen[bg]) {
        if (g->mapGen != s->mapGenBefore[bg] || s->mapWhole[bg]) {
            gStatMapChange++;
            whole = 1;
        } else {
            dropped += DropMapCells(s, l, g, bg);
        }
    }
    if (!whole && g->tileGen != s->bgTileGen) {
        if (g->tileGen != s->bgTileGenBefore) {
            gStatTileChange++;
            whole = 1;
        } else {
            dropped += DropTileCells(s, l, g);
        }
    }
    if (whole && own) {
        memset(g->valid, 0, sizeof(g->valid));
        memset(g->usedTiles, 0, sizeof(g->usedTiles));
    } else if (whole) {
        ChooseHalf(s, l, g, bg, followed);
    } else if (g->halved && g->tileGen != s->bgTileGen) {
        SeenCaptured(s, g);
    }
    if (whole || sRowEmptyGen[bg] != s->emptyGen) {
        gRowOk[bg] = 0;
        sRowEmptyGen[bg] = s->emptyGen;
    }
    if (whole || dropped)
        g->fullGen = 0;
    g->mapGen = s->mapGen[bg];
    g->tileGen = s->bgTileGen;
    gPrepInfo[bg] = whole ? -1 : dropped;
}

/* Dark frames convert cells ahead of the frame that shows them, until this
 * system tick (0: no limit); see Platform_GpuRender. */
u64 gConvertUntil;

/* Bits col .. col + n - 1 (wrapping) of a map row of cw (32 or 64) cells. */
static uint64_t SpanMask(int col, int n, int cw)
{
    uint64_t base = n >= 64 ? ~0ull : (1ull << n) - 1, full = cw >= 64 ? ~0ull : (1ull << cw) - 1;
    return col ? ((base << col) | (base >> (cw - col))) & full : base & full;
}

/* Update cells [col, col + n) (wrapping) of tiled layer bg row. Index
 * textures skip valid cells directly using two 32-bit bitmask halves (avoiding
 * 64-bit ctz library calls on ARM11). */
static void ConvertSpan(const struct Scene *s, const struct SceneLayer *l, struct GpuLayer *g, int bg,
                        int row, int col, int n)
{
    int cw = l->w / 8, lo = -1, hi = -1, k, key0;
    uint16_t *tile0 = CellTile(l, g, bg, row * cw, &key0);

    if (!Baked(l)) {
        uint64_t want = SpanMask(col, n, cw);
        int kw = (row + g->rowOff) * 2, half;
        const struct SceneTileRef *map = l->map + row * cw;
        const uint8_t *vram = s->src.vram;
        int c256 = l->c256, lists = g->lists;
        const uint16_t *gen = c256 ? s->gen256 : s->gen16;
        uint32_t *valid = g->valid, *used = g->usedTiles, *keys = (uint32_t *)g->keys;
        unsigned long checked = 0, converted = 0;
        for (half = 0; half < 2; half++) {
            uint32_t need = (uint32_t)(want >> (32 * half)) & ~valid[kw + half];
            while (need) {
                int c = half * 32 + __builtin_ctz(need);
                need &= need - 1;
                checked++;
                if (CheckIdxCell(g, vram, gen, c256, lists, valid, used, keys, &map[c], key0 + c, tile0 + c * 64)) {
                    converted++;
                    if (lo < 0 || c < lo)
                        lo = c;
                    if (c > hi)
                        hi = c;
                }
            }
        }
        gStatChecked += checked;
        gStatConverted += converted;
    } else {
        for (k = 0; k < n; k++) {
            int c = (col + k) & (cw - 1);
            if (Stale(l, g, key0 + c) && CheckCell(s, l, g, row * cw + c, key0 + c, tile0 + c * 64)) {
                if (lo < 0 || c < lo)
                    lo = c;
                if (c > hi)
                    hi = c;
            }
        }
    }
    if (lo >= 0)
        MarkDirty(tile0 + lo * 64, (size_t)(hi - lo + 1) * 128);
}

/* Convert the cells of layer bg the frame shows that are out of date;
 * ahead (dark frames, after every layer's visible cells): the rest of its
 * map. */
void ConvertLayer(const struct Scene *s, int bg, int ahead)
{
    const struct SceneLayer *l = &s->layers[bg];
    struct GpuLayer *g = &gLayers[bg];
    int n, i, y, cw, span, lastRow = -1, lastCol = -1, firstRow = -1;

    if (l->kind == SCENE_LAYER_OFF)
        return;
    cw = l->w / 8;
    n = cw * (l->h / 8);
    if (l->kind == SCENE_LAYER_AFFINE) {
        /* what a rotated map shows is no rectangle of cells: all of them
         * (up to 16384), unless nothing changed since they all were */
        int lo = -1, hi = -1;
        if (g->fullGen == gBgAllGen + 1u || gConvertUntil || ahead)
            return;     /* not ahead of time: no row to stop at */
        for (i = 0; i < n; i++)     /* an own texture: key i, texture tile i (CellTile) */
            if (Stale(l, g, i) && CheckCell(s, l, g, i, i, (uint16_t *)g->tex.data + i * 64)) {
                if (lo < 0)
                    lo = i;
                hi = i;
            }
        if (lo >= 0)
            MarkDirty((uint16_t *)g->tex.data + lo * 64, (size_t)(hi - lo + 1) * 128);
        g->fullGen = gBgAllGen + 1u;
        return;
    }
    /* tiled: line y shows map row (sy + y) / 8, columns sx / 8 on (31
     * cells cover 240 pixels at any fine scroll); consecutive lines mostly
     * show the same cells. Dark frames convert the cells of layers not
     * displayed yet as well (the game turns them on in the first bright
     * frame), and then, while time is left, every other row of the map,
     * nearest to the visible ones first: the first bright frame may
     * scroll (a room load: 6 rows). */
    span = cw < W / 8 + 1 ? cw : W / 8 + 1;
    for (y = 0; y < H; y++) {
        const struct SceneLineLayer *ll = &s->lines[y].layers[bg];
        int row, col;

        if ((!ll->on && !gConvertUntil) || s->lines[y].blank)
            continue;
        row = ((ll->sy + y) & (l->h - 1)) >> 3;
        col = (ll->sx & (l->w - 1)) >> 3;
        if (row == lastRow && col == lastCol)
            continue;
        if (firstRow < 0)
            firstRow = row;
        lastRow = row;
        lastCol = col;
        if (ahead)
            break;
        if (gConvertUntil && svcGetSystemTick() > gConvertUntil)
            return;
        ConvertSpan(s, l, g, bg, row, col, span);
    }
    if (ahead && gConvertUntil && firstRow >= 0) {
        int rows = l->h / 8, d, mid = firstRow + H / 16;
        for (d = 0; d <= rows / 2; d++) {
            if (svcGetSystemTick() > gConvertUntil)
                return;
            ConvertSpan(s, l, g, bg, (mid + d) & (rows - 1), 0, cw);
            if (d && d < rows - d)
                ConvertSpan(s, l, g, bg, (mid - d) & (rows - 1), 0, cw);
        }
    }
}

/* ---- sprite textures and solid slots ---- */

/* Texture tile of cell (cx, cy) of sprite i: its atlas slot, or its own
 * 64x64 texture (aff). */
static uint16_t *SpriteCell(int target, int i, int cx, int cy)
{
    if (target == 2)
        return AtlasTile(&gObjAtlas, AffX(i) / 8 + cx, AffY(i) / 8 + cy);
    return target ? (uint16_t *)gSpriteTex[i].data + (cy * 8 + cx) * 64 : SlotCell(i, cx, cy);
}

void UpdateSprite(const struct Scene *s, int i)
{
    const struct SceneSprite *sp = &s->sprites[i];
    struct SpriteKey k;
    int aff = !sp->affine ? 0 : gAffSlotOf[i] >= 0 ? 2 : 1, ti = aff == 2 ? gAffSlotOf[i] : i;
    uint8_t *extW = &sSpriteExtW[aff][ti], *extH = &sSpriteExtH[aff][ti];
    int cw = sp->w / 8, ch = sp->h / 8, cx, cy, rows, cols;

    memset(&k, 0, sizeof(k));
    k.tile = sp->tile;
    k.row = sp->row;
    k.col = sp->col;
    k.pal = sp->c256 ? 0 : sp->pal;
    k.w = sp->w;
    k.h = sp->h;
    k.c256 = sp->c256;
    k.valid = 1;
    for (cy = 0; cy < ch; cy++)
        for (cx = 0; cx < cw; cx++) {
            int t = (sp->tile + cy * sp->row + cx * sp->col) & 0x3FF;
            k.gen = (uint16_t)(k.gen * 31 + (sp->c256 ? s->genObj256[t] : s->genObj16[t]));
        }
    k.pgen = sp->c256 ? sObjAllGen : sBankGen[16 + sp->pal];
    if (!memcmp(&k, &sSpriteKeys[aff][ti], sizeof(k)))
        return;
    if (!sp->c256 && sSpriteKeys[aff][ti].valid) {
        /* only the palette generation differs and none of the sprite's
         * colours changed: the texture stays */
        struct SpriteKey o = sSpriteKeys[aff][ti];
        o.pgen = k.pgen;
        if (!memcmp(&k, &o, sizeof(k))) {
            uint16_t used = 0;
            for (cy = 0; cy < ch; cy++)
                for (cx = 0; cx < cw; cx++)
                    used |= UsedObj16(s, (sp->tile + cy * sp->row + cx * sp->col) & 0x3FF);
            if (!PalHits(16 + sp->pal, sSpriteKeys[aff][ti].pgen, used)) {
                sSpriteKeys[aff][ti].pgen = k.pgen;
                gStatPalSkipped++;
                return;
            }
        }
    }
    sSpriteKeys[aff][ti] = k;

    /* clear cells the previous graphic used outside this one */
    rows = *extH > ch ? *extH : ch;
    cols = *extW > cw ? *extW : cw;
    for (cy = 0; cy < *extH; cy++)
        for (cx = 0; cx < *extW; cx++)
            if (cx >= cw || cy >= ch)
                ClearTile(SpriteCell(aff, ti, cx, cy));
    *extW = (uint8_t)cw;
    *extH = (uint8_t)ch;

    for (cy = 0; cy < ch; cy++)
        for (cx = 0; cx < cw; cx++) {
            int t = (sp->tile + cy * sp->row + cx * sp->col) & 0x3FF;
            if (sp->c256)
                /* decoded on first use (the scene itself is not const) */
                Convert256(SpriteCell(aff, ti, cx, cy), Scene_Obj256((struct Scene *)s, (unsigned)t),
                           sTexPal[1] + 256, 0);
            else
                Convert16(SpriteCell(aff, ti, cx, cy), s->src.vram + OBJ_VRAM + t * 32u, PairLut(16 + sp->pal, 0), 0);
        }
    /* Clean only the cells actually written (this graphic and any cleared
     * cells): in its own texture the rows in use; in an atlas (rows
     * ATLAS_TILES tiles = 16 KiB apart) one exact range per cell row so large
     * sprites do not force L2 cleaning across unrelated atlas slots. */
    if (aff == 1) {
        MarkDirty(gSpriteTex[i].data, (size_t)rows * 8 * 128);
    } else {
        for (cy = 0; cy < rows; cy++)
            MarkDirty(SpriteCell(aff, ti, 0, cy), (size_t)cols * 128);
    }
}

/* Fill atlas slot's first tile with colour c. */
void FillSolid(int slot, uint16_t c)
{
    uint16_t *t = SlotCell(slot, 0, 0);
    int i;
    if (t[0] == c && t[63] == c)
        return;
    for (i = 0; i < 64; i++)
        t[i] = c;
    MarkDirty(t, 128);
}
