/* 3DS GPU renderer (gpu.c): composition - draw state and draw calls,
 * per-frame items and scanline regions, and depth/stencil passes
 * (W, P, A, B1, B2, X, Y1, Y2; overview in gpu.c). */
#include "gpu_internal.h"

/* ---- draw state and draw calls ----
 * The state of a draw call as one key: stencil test (function, reference,
 * mask, write mask), draw kind and its parameter (eva << 8 | evb, or evy),
 * pass B2's depth function + 1 (0: set by the pass); plus the texture on
 * unit 2. Draws in a row with the same state share one index list and one
 * draw call. */
#define KEY_STENCIL(k) ((uint32_t)(k))
#define KEY_KIND(k) ((int)((k) >> 32) & 15)
#define KEY_PARAM(k) ((uint32_t)((k) >> 36) & 0xFFFF)
#define KEY_EFFECT(k) ((uint32_t)((k) >> 32) & 0xFFFFF)
#define KEY_DEPTH(k) ((int)((k) >> 52) & 15)

uint64_t StencilKey(int ref, int mask, int write)
{
    /* test (stencil & mask) == (ref & mask), none without a mask */
    return (uint64_t)(mask ? GPU_EQUAL : GPU_ALWAYS) | (uint64_t)(ref & 0xFF) << 8 | (uint64_t)(mask & 0xFF) << 16
           | (uint64_t)(write & 0xFF) << 24;
}

uint64_t KindKey(int kind, const struct RegionKey *k)
{
    uint32_t param = kind == DRAW_BLEND ? (uint32_t)k->eva << 8 | k->evb
                   : kind == DRAW_BRIGHT || kind == DRAW_DARK ? k->evy : 0;
    return (uint64_t)kind << 32 | (uint64_t)param << 36;
}

static uint64_t DepthKey(GPU_TESTFUNC f)
{
    return (uint64_t)(f + 1) << 52;
}
unsigned long gStatSplit[SPLITS];

int gBatchFirst = -1;    /* first index of the pending draw call, -1 = none */
static uint64_t sCurKey;
int gCurValid;           /* sCurKey is citro3d's state */
C3D_Tex *gCurOwn;        /* the texture on unit 2 */

void Flush(int why)
{
    if (gBatchFirst >= 0 && gNumIdx > gBatchFirst) {
        C3D_DrawElements(GPU_TRIANGLES, gNumIdx - gBatchFirst, C3D_UNSIGNED_SHORT, gIdx + gBatchFirst);
        gDraws++;
        gStatSplit[why]++;
    }
    gBatchFirst = -1;
}

/* Texture combiner stage 3 (stages 0-2 select the texture unit) and
 * blending of a draw kind. */
void ApplyKind(int kind, uint32_t param)
{
    C3D_TexEnv *env = C3D_GetTexEnv(3);

    C3D_TexEnvInit(env);
    switch (kind) {
    case DRAW_BLEND: {
        uint32_t eva = param >> 8, evb = param & 0xFF;
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_CONSTANT, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        C3D_TexEnvColor(env, (evb * 255 / 16) << 24);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_SRC_ALPHA, GPU_ONE, GPU_ZERO);
        C3D_BlendingColor((eva * 255 / 16) << 24);
        return;
    }
    case DRAW_BRIGHT:
        C3D_TexEnvSrc(env, C3D_RGB, GPU_CONSTANT, GPU_PREVIOUS, GPU_CONSTANT);
        C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        C3D_TexEnvColor(env, 0x00FFFFFFu | (param * 255 / 16) << 24);
        break;
    case DRAW_DARK: {
        uint32_t g = (16 - param) * 255 / 16;
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        C3D_TexEnvColor(env, 0xFF000000u | g << 16 | g << 8 | g);
        break;
    }
    default:
        break;      /* the previous stage as it is */
    }
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
}

/* Texture combiner stages 0-2: the colour and alpha of the unit the vertex
 * selects, with exact operations only. (On the console an interpolation
 * with a selector of exactly 1.0 gives 255/256 of the texel: 255 -> 254,
 * 128 -> 127, measured; Azahar computes it exactly.) Units 0 and 1 give 0
 * where they are not selected (the vertex shader points them at their
 * transparent border, and with the palette lookup index 0 reads a black
 * entry), so their colours are simply added. Unit 2 may repeat its texture,
 * so its texel is cut away by subtracting 1 - its selector (primary blue,
 * exactly 0 or 1). Unit 0 gives the palette colour through the lighting
 * with index textures. */
void SceneTexEnv(void)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);

    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE2, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_ONE_MINUS_SRC_B, GPU_TEVOP_RGB_SRC_COLOR);
    C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_ONE_MINUS_SRC_B, GPU_TEVOP_A_SRC_ALPHA);
    C3D_TexEnvFunc(env, C3D_Both, GPU_SUBTRACT);
    env = C3D_GetTexEnv(1);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_ADD);
    env = C3D_GetTexEnv(2);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, gPalLut ? GPU_FRAGMENT_SECONDARY_COLOR : GPU_TEXTURE0,
                  GPU_PRIMARY_COLOR);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, GPU_TEXTURE0, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_ADD);
    C3D_TexBind(0, &gBgAtlas);
    C3D_TexBind(1, &gObjAtlas);
    C3D_TexBind(2, &gDummyTex);
    gCurOwn = &gDummyTex;
    C3D_LightEnvBind(gPalLut ? &gLightEnv : NULL);
    gLightOn = gPalLut;
}

/* The screens' combiner: stages 1 and 2 pass stage 0 on, no lighting. */
void PlainTexEnv(void)
{
    C3D_TexEnvInit(C3D_GetTexEnv(1));
    C3D_TexEnvInit(C3D_GetTexEnv(2));
    C3D_TexEnvInit(C3D_GetTexEnv(3));
    C3D_LightEnvBind(NULL);
    gLightOn = 0;
}

static void SetState(uint64_t key, C3D_Tex *own)
{
    int why;

    if (gCurValid && key == sCurKey && (!own || own == gCurOwn))
        return;
    why = !gCurValid ? SPLIT_PASS
        : KEY_STENCIL(key) != KEY_STENCIL(sCurKey) ? SPLIT_STENCIL
        : KEY_EFFECT(key) != KEY_EFFECT(sCurKey) ? SPLIT_KIND
        : KEY_DEPTH(key) != KEY_DEPTH(sCurKey) ? SPLIT_DEPTH : SPLIT_TEX;
    Flush(why);
    if (!gCurValid || KEY_STENCIL(key) != KEY_STENCIL(sCurKey))
        C3D_StencilTest(true, (GPU_TESTFUNC)(key & 0xFF), (int)(key >> 8 & 0xFF), (int)(key >> 16 & 0xFF),
                        (int)(key >> 24 & 0xFF));
    if (!gCurValid || KEY_EFFECT(key) != KEY_EFFECT(sCurKey))
        ApplyKind(KEY_KIND(key), KEY_PARAM(key));
    if (KEY_DEPTH(key) && (!gCurValid || KEY_DEPTH(key) != KEY_DEPTH(sCurKey)))
        C3D_DepthTest(true, (GPU_TESTFUNC)(KEY_DEPTH(key) - 1), GPU_WRITE_COLOR);
    if (own && own != gCurOwn) {
        C3D_TexBind(2, own);
        gCurOwn = own;
    }
    sCurKey = key;
    gCurValid = 1;
}
struct Geo gGeos[MAX_GEOS];
int gNumGeos;

/* Its triangles into the pending draw call's index list. */
static void AppendGeo(const struct Geo *g)
{
    uint16_t *p;
    int q, v = g->first;

    if (gNumIdx + g->quads * 6 > MAX_INDICES) {
        gOverflow = 1;
        return;
    }
    if (gBatchFirst < 0)
        gBatchFirst = gNumIdx;
    p = gIdx + gNumIdx;
    for (q = 0; q < g->quads; q++, v += 4, p += 6) {
        p[0] = (uint16_t)v;
        p[1] = (uint16_t)(v + 1);
        p[2] = (uint16_t)(v + 2);
        p[3] = (uint16_t)(v + 2);
        p[4] = (uint16_t)(v + 1);
        p[5] = (uint16_t)(v + 3);
    }
    gNumIdx += g->quads * 6;
}

/* A pass's draws: state, geometry, and the order they must keep (B1). */
struct DrawRec {
    uint64_t key;
    C3D_Tex *own;
    int geo, order;
};

#define MAX_DRAWS 16384
static struct DrawRec sDrawList[MAX_DRAWS];
int gNumDraws;

void AddDraw(uint64_t key, C3D_Tex *own, int geo, int order)
{
    if (gNumDraws == MAX_DRAWS) {
        gOverflow = 1;
        return;
    }
    sDrawList[gNumDraws].key = key;
    sDrawList[gNumDraws].own = own;
    sDrawList[gNumDraws].geo = geo;
    sDrawList[gNumDraws].order = order;
    gNumDraws++;
}

/* By order, then state (then geometry: a stable result). */
static int CmpDraw(const void *a, const void *b)
{
    const struct DrawRec *x = a, *y = b;
    if (x->order != y->order)
        return x->order < y->order ? -1 : 1;
    if (x->key != y->key)
        return x->key < y->key ? -1 : 1;
    if (x->own != y->own)
        return (uintptr_t)x->own < (uintptr_t)y->own ? -1 : 1;
    return x->geo < y->geo ? -1 : x->geo > y->geo;
}

/* Draw the pass's list. Draws with the same order value may go in any
 * order: they are sorted by state, and the group of an order value starts
 * with the state the previous group ended with, so they join its call. */
void EmitDraws(void)
{
    int a = 0, b, i;

    /* (often in order already - one region, the items listed in order: the
     * check costs a compare a draw; equal records are the same record) */
    for (i = 1; i < gNumDraws && CmpDraw(&sDrawList[i - 1], &sDrawList[i]) <= 0; i++)
        ;
    if (i < gNumDraws)
        qsort(sDrawList, (size_t)gNumDraws, sizeof(sDrawList[0]), CmpDraw);
    while (a < gNumDraws) {
        int start = a;
        for (b = a; b < gNumDraws && sDrawList[b].order == sDrawList[a].order; b++)
            ;
        if (gCurValid)
            for (i = a; i < b; i++)
                if (sDrawList[i].key == sCurKey && (!sDrawList[i].own || sDrawList[i].own == gCurOwn)) {
                    start = i;
                    break;
                }
        /* from start to b, then a to start */
        for (i = start; i < b; i++) {
            SetState(sDrawList[i].key, sDrawList[i].own);
            AppendGeo(&gGeos[sDrawList[i].geo]);
        }
        for (i = a; i < start; i++) {
            SetState(sDrawList[i].key, sDrawList[i].own);
            AppendGeo(&gGeos[sDrawList[i].geo]);
        }
        a = b;
    }
    gNumDraws = 0;
}

/* ---- items and scanline regions ---- */

struct Item gItems[6 + 128];
static int sNumItems;
static int sItemRank[6 + 128];      /* back-to-front position */

static int Visible(const struct Item *it, const struct RegionKey *k, const struct Variant *v)
{
    if (it->kind == ITEM_BACKDROP)
        return 1;
    if (it->kind == ITEM_BG)
        return k->layerOn[it->index] && (v->mask & it->bit);
    return k->spritesOn && (v->mask & 0x10);
}

static int CmpBackToFront(const void *a, const void *b)
{
    float za = gItems[*(const int *)a].z, zb = gItems[*(const int *)b].z;
    return za < zb ? -1 : za > zb;
}

static void BuildItems(const struct Scene *s)
{
    int bg, i, n = 0, order[6 + 128];
    /* front rank: priority p -> sprites at 6p, BG b at 6p + 1 + b; backdrop 24 */
    gItems[n].kind = ITEM_BACKDROP; gItems[n].index = 0; gItems[n].bit = 0x20;
    gItems[n].z = Z_BACKDROP;
    n++;
    for (bg = 0; bg < 4; bg++) {
        if (s->layers[bg].kind == SCENE_LAYER_OFF)
            continue;
        gItems[n].kind = ITEM_BG; gItems[n].index = (uint8_t)bg; gItems[n].bit = (uint8_t)(1 << bg);
        gItems[n].z = 1.0f - ((s->layers[bg].prio * 6 + 1 + bg) * 130 + 1) / 4096.0f;
        n++;
    }
    for (i = 0; i < s->numSprites; i++) {
        const struct SceneSprite *sp = &s->sprites[i];
        if (sp->mode == SCENE_SPRITE_WINDOW || !OnScreen(sp))
            continue;
        gItems[n].kind = ITEM_SPRITE; gItems[n].index = (uint8_t)i; gItems[n].bit = 0x10;
        gItems[n].z = 1.0f - (sp->prio * 6 * 130 + i + 1) / 4096.0f;
        n++;
    }
    sNumItems = n;
    for (i = 0; i < n; i++)
        order[i] = i;
    qsort(order, (size_t)n, sizeof(order[0]), CmpBackToFront);
    for (i = 0; i < n; i++)
        sItemRank[order[i]] = i;
}

/* Colour effect of item it as the top layer, apart from alpha blending. */
int TopKind(const struct Item *it, const struct Variant *v, const struct RegionKey *k)
{
    if ((v->mask & 0x20) && (k->target1 & it->bit)) {
        if (k->blend == SCENE_BLEND_BRIGHTEN)
            return DRAW_BRIGHT;
        if (k->blend == SCENE_BLEND_DARKEN)
            return DRAW_DARK;
    }
    return DRAW_PLAIN;
}

struct Region gRegions[H];

static int BuildRegions(const struct Scene *s)
{
    static uint8_t semi[H], win[H];
    struct RegionKey next;
    int n = 0, y0 = 0, i;

    /* Track scanlines covered by semi-transparent or window sprites so only
     * affected regions pay for multi-pass second-layer composition. */
    memset(semi, 0, sizeof(semi));
    memset(win, !gGpuSave, sizeof(win));
    for (i = 0; i < s->numSprites; i++) {
        const struct SceneSprite *sp = &s->sprites[i];
        int a = sp->y, b = sp->y + sp->boxH;
        if (sp->mode != SCENE_SPRITE_SEMI && sp->mode != SCENE_SPRITE_WINDOW)
            continue;
        if (a < 0)
            a = 0;
        if (b > H)
            b = H;
        if (a < b)
            memset((sp->mode == SCENE_SPRITE_SEMI ? semi : win) + a, 1, b - a);
    }
    MakeRegionKey(&s->lines[0], &gRegions[0].k);
    while (y0 < H) {
        struct Region *r = &gRegions[n];
        int y1 = y0 + 1;
        while (y1 < H) {
            MakeRegionKey(&s->lines[y1], &next);
            if (memcmp(&r->k, &next, sizeof(next)))
                break;
            if (semi[y1] != semi[y0] && r->k.spritesOn)
                break;
            y1++;
        }
        r->y0 = y0;
        r->y1 = y1;
        r->semi = semi[y0];
        if (!r->k.blank) {
            r->nv = MakeVariants(&s->lines[y0], r->var, memchr(win + y0, 1, (size_t)(y1 - y0)) != NULL);
            n++;
        }
        y0 = y1;
        if (y0 < H)
            gRegions[n].k = next;   /* key of the line that ended the run */
    }
    return n;
}

/* Whether region r needs the second layer: alpha blending (BLDCNT, or a
 * semi-transparent sprite on its lines). Otherwise a single pass (P) suffices. */
static int NeedsSecond(const struct Region *r)
{
    int j;

    if (r->k.blend == SCENE_BLEND_ALPHA && r->k.target1)
        for (j = 0; j < r->nv; j++)
            if (r->var[j].mask & 0x20)
                return 1;
    return r->k.spritesOn && r->semi;
}

/* Single-target alpha blending fast path: when only one BG layer is a first
 * target (no sprites/backdrop as target 1, no semi-transparent sprites),
 * pass X draws all other layers once, Y1 writes the target's depth where it
 * is in front, and Y2 blends the target over X's colour. Returns 1 for X/Y1/Y2,
 * -1 if no first target is visible (use P), or 0 for full A/B1/B2. */
static int TwoTarget(const struct Region *r)
{
    const struct RegionKey *k = &r->k;
    int j, i, t = -1;

    if (k->blend != SCENE_BLEND_ALPHA || (k->spritesOn && r->semi) || (k->target1 & 0x30))
        return 0;
    for (j = 0; j < r->nv; j++)
        for (i = 0; i < sNumItems; i++) {
            const struct Item *it = &gItems[i];
            if (it->kind != ITEM_BG || !(k->target1 & it->bit) || !Visible(it, k, &r->var[j]))
                continue;
            if (t >= 0 && t != i)
                return 0;
            t = i;
        }
    return t >= 0 ? 1 : -1;
}

/* ---- per-band geometry and pass listing ---- */

/* The lines geometry is built for (in two bands: a band's rows; else
 * all). Every item's quads keep to the lines they are built for (affine
 * sprites too: clipped to them before the polygon), with the texture
 * coordinates of the screen position - the same pixels as uncut. */
int gClipBands;
static int sGeoY0, sGeoY1 = H;

static void AddGeo(const struct Scene *s, const struct Item *it, int item, int sprite, int ri, int var, int x0,
                   int x1)
{
    int first = gNumVerts;
    int y0 = gRegions[ri].y0 > sGeoY0 ? gRegions[ri].y0 : sGeoY0;
    int y1 = gRegions[ri].y1 < sGeoY1 ? gRegions[ri].y1 : sGeoY1;

    unsigned long px = gStatPixels;

    if (y0 >= y1)
        return;
    ItemQuads(s, it, y0, y1, x0, x1);
    if (gNumVerts == first)
        return;
    if (gNumGeos == MAX_GEOS) {
        gOverflow = 1;
        return;
    }
    gGeos[gNumGeos].item = (int16_t)item;
    gGeos[gNumGeos].sprite = (int16_t)sprite;
    gGeos[gNumGeos].region = (int16_t)ri;
    gGeos[gNumGeos].var = (int16_t)var;
    gGeos[gNumGeos].first = first;
    gGeos[gNumGeos].quads = (gNumVerts - first) / 4;
    gGeos[gNumGeos].pixels = (unsigned)(gStatPixels - px);
    gNumGeos++;
}
const char *const gPixKind[PIX_KINDS] = { "BG0", "BG1", "BG2", "BG3", "sprites", "backdrop", "window" };
unsigned long long gPassPix[PASS_COUNT][PIX_KINDS];   /* [PASS_*] */

static void CountPassPixels(int pass)
{
    int i;

    for (i = 0; i < gNumDraws; i++) {
        const struct Geo *g = &gGeos[sDrawList[i].geo];
        const struct Item *it = g->item >= 0 ? &gItems[g->item] : NULL;
        int k = !it ? 6 : it->kind == ITEM_BG ? (it->index & 3) : it->kind == ITEM_SPRITE ? 4 : 5;
        gPassPix[pass][k] += g->pixels;
    }
}

/* Every item's geometry on every region and window part it shows in, and
 * the sprite-window sprites' (all passes draw from these). */
static void BuildGeometry(const struct Scene *s, int nr)
{
    int ri, j, i;

    gNumGeos = 0;
    for (ri = 0; ri < nr; ri++) {
        const struct Region *r = &gRegions[ri];
        for (j = 0; j < r->nv; j++)
            for (i = 0; i < sNumItems; i++)
                if (Visible(&gItems[i], &r->k, &r->var[j]))
                    AddGeo(s, &gItems[i], i, -1, ri, j, r->var[j].x0, r->var[j].x1);
    }
    for (i = 0; i < s->numSprites; i++) {
        struct Item it;
        if (s->sprites[i].mode != SCENE_SPRITE_WINDOW || !OnScreen(&s->sprites[i]))
            continue;
        it.kind = ITEM_SPRITE; it.index = (uint8_t)i; it.bit = 0x10; it.z = 0;
        for (ri = 0; ri < nr; ri++) {
            const struct RegionKey *k = &gRegions[ri].k;
            if (k->spriteWinOn && k->spritesOn && k->windows)
                AddGeo(s, &it, -1, i, ri, -1, 0, W);
        }
    }
}

void SetPass(int pass)
{
    int light = gPalLut && !(gGpuSave && (pass == PASS_W || pass == PASS_A || pass == PASS_Y1));

    Flush(SPLIT_PASS);
    gCurValid = 0;
    if (light != gLightOn) {
        C3D_LightEnvBind(light ? &gLightEnv : NULL);
        gLightOn = light;
    }
    switch (pass) {
    case PASS_W:
        C3D_DepthTest(false, GPU_ALWAYS, 0);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        break;
    case PASS_P:
        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
        break;
    case PASS_A:
    case PASS_Y1:
        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_DEPTH);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        break;
    case PASS_X:
        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        break;
    case PASS_B1:
        C3D_DepthTest(true, GPU_LESS, GPU_WRITE_COLOR);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        break;
    default:            /* B2, Y2: the depth test per draw */
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
        break;
    }
}

int gSceneGeos;          /* geometry records of the scene's items (the 3D underlay's follow) */

/* The draws of one pass into sDrawList. */
void ListPass(const struct Scene *s, int pass)
{
    int gi;

    for (gi = 0; gi < gSceneGeos; gi++) {
        const struct Geo *g = &gGeos[gi];
        const struct Region *r = &gRegions[g->region];
        const struct RegionKey *k = &r->k;
        const struct Item *it;
        const struct Variant *v;
        C3D_Tex *own;
        int sprite, backdrop;

        if (pass == PASS_W) {
            if (g->item < 0) {
                struct Item w;
                w.kind = ITEM_SPRITE; w.index = (uint8_t)g->sprite; w.bit = 0x10; w.z = 0;
                AddDraw(StencilKey(0x40, 0, 0x40) | KindKey(DRAW_PLAIN, k), ItemOwnTex(s, &w), gi, 0);
            }
            continue;
        }
        if (g->item < 0 || r->full != (pass == PASS_P ? 0 : pass >= PASS_X ? 2 : 1))
            continue;
        it = &gItems[g->item];
        v = &r->var[g->var];
        own = ItemOwnTex(s, it);
        sprite = it->kind == ITEM_SPRITE;
        backdrop = it->kind == ITEM_BACKDROP;
        switch (pass) {
        case PASS_X: {      /* all but the target, top by depth; stencil bit 0: its second-target bit differs
                             * from the backdrop's (the clear leaves 0: the backdrop is the second there) */
            int bd = (k->target2 & 0x20) ? 1 : 0;
            if (backdrop || (it->kind == ITEM_BG && (k->target1 & it->bit)))
                break;
            AddDraw(StencilKey(v->sRef | (((k->target2 & it->bit) ? 1 : 0) ^ bd), v->sMask, 0x01)
                    | KindKey(DRAW_PLAIN, k), own, gi, 0);
            break;
        }
        case PASS_Y1:       /* the target's depth where it is in front */
            if (it->kind == ITEM_BG && (k->target1 & it->bit))
                AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(DRAW_PLAIN, k), own, gi, 0);
            break;
        case PASS_Y2: {     /* the target where it is the top: blended where the second layer is a second target */
            int bd = (k->target2 & 0x20) ? 1 : 0;
            if (it->kind != ITEM_BG || !(k->target1 & it->bit))
                break;
            if (!(v->mask & 0x20))
                AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(DRAW_PLAIN, k) | DepthKey(GPU_EQUAL), own, gi, 0);
            else if (!((((v->mask & 0x1F) & ~it->bit) | 0x20) & ~k->target2))
                AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(DRAW_BLEND, k) | DepthKey(GPU_EQUAL), own, gi, 0);
            else {
                AddDraw(StencilKey(v->sRef | (bd ^ 1), v->sMask | 1, 0) | KindKey(DRAW_BLEND, k)
                        | DepthKey(GPU_EQUAL), own, gi, 0);
                AddDraw(StencilKey(v->sRef | bd, v->sMask | 1, 0) | KindKey(DRAW_PLAIN, k) | DepthKey(GPU_EQUAL),
                        own, gi, 0);
            }
            break;
        }
        case PASS_P: {      /* the top layer by depth, with brighten/darken */
            int kind = TopKind(it, v, k);
            if (backdrop && kind == DRAW_PLAIN)
                break;      /* the clear colour */
            AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(kind, k), own, gi, 0);
            break;
        }
        case PASS_A:        /* depth of the top layer; stencil bit 7 = top is a sprite, bit 0 = backdrop is a second target */
            if (backdrop)
                break;
            AddDraw(StencilKey(v->sRef | (sprite ? 0x80 : 0) | ((k->target2 & 0x20) ? 1 : 0), v->sMask, 0x81)
                    | KindKey(DRAW_PLAIN, k), own, gi, 0);
            break;
        case PASS_B1:       /* behind the top, back to front: the second layer, bit 0 = it is a second target */
            if (backdrop)
                break;
            AddDraw(StencilKey(v->sRef | ((k->target2 & it->bit) ? 1 : 0), v->sMask | (sprite ? 0x80 : 0), 0x01)
                    | KindKey(DRAW_PLAIN, k), own, gi, sItemRank[g->item]);
            break;
        default: {          /* B2: the top layer with its colour effect */
            int semi = sprite && s->sprites[it->index].mode == SCENE_SPRITE_SEMI;
            int blends = semi || ((v->mask & 0x20) && (k->target1 & it->bit) && k->blend == SCENE_BLEND_ALPHA);
            int fallback = TopKind(it, v, k);
            if (backdrop) {
                /* where it is the top, the second layer is the backdrop too */
                int kind = blends && (k->target2 & 0x20) ? DRAW_BLEND : fallback;
                if (kind == DRAW_PLAIN && gGpuSave)
                    break;      /* the clear colour there already */
                AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(kind, k) | DepthKey(GPU_GREATER), own, gi, 0);
            } else if (blends) {
                AddDraw(StencilKey(v->sRef | 1, v->sMask | 1, 0) | KindKey(DRAW_BLEND, k) | DepthKey(GPU_EQUAL),
                        own, gi, 0);
                /* where the second layer is no second target; none can be
                 * when every layer shown here (and the backdrop) is one */
                if (!gGpuSave || ((v->mask & 0x1F) | 0x20) & ~k->target2)
                    AddDraw(StencilKey(v->sRef, v->sMask | 1, 0) | KindKey(fallback, k) | DepthKey(GPU_EQUAL), own,
                            gi, 0);
            } else {
                AddDraw(StencilKey(v->sRef, v->sMask, 0) | KindKey(fallback, k) | DepthKey(GPU_EQUAL), own, gi, 0);
            }
            break;
        }
        }
    }
}

/* ---- scene submission ---- */

#ifdef CVAOS_DEV
/* CVAOS_GPUDEBUG=frame: log that frame's regions (what splits draws). */
static void DebugRegions(const struct Scene *s, int nr)
{
    static long sAt = -2;
    int ri, i, j;

    if (sAt == -2) {
        const char *e = Dev_Env("CVAOS_GPUDEBUG");
        sAt = e ? atol(e) : -1;
    }
    if (sAt < 0 || (long)gPlatformFrame != sAt)
        return;
    Platform_Log("gpu debug frame %lu: %d regions, %d items, %d sprites", gPlatformFrame, nr, sNumItems,
                 s->numSprites);
    for (ri = 0; ri < nr; ri++) {
        const struct Region *r = &gRegions[ri];
        char vars[200];
        int n = 0;
        for (j = 0; j < r->nv && n < (int)sizeof(vars) - 20; j++)
            n += snprintf(vars + n, sizeof(vars) - n, " [%d,%d) m%02x s%02x/%02x", r->var[j].x0, r->var[j].x1,
                          r->var[j].mask, r->var[j].sRef, r->var[j].sMask);
        Platform_Log("  lines %d-%d full %d blend %d t1 %02x t2 %02x ev %d/%d/%d win %d sprwin %d layers %d%d%d%d spr %d:%s",
                     r->y0, r->y1 - 1, r->full, r->k.blend, r->k.target1, r->k.target2, r->k.eva, r->k.evb,
                     r->k.evy, r->k.windows, r->k.spriteWinOn, r->k.layerOn[0], r->k.layerOn[1], r->k.layerOn[2],
                     r->k.layerOn[3], r->k.spritesOn, vars);
    }
    for (i = 0; i < s->numSprites; i++) {
        const struct SceneSprite *sp = &s->sprites[i];
        Platform_Log("  sprite %d: %dx%d at %d,%d box %dx%d mode %d prio %d affine %d", i, sp->w, sp->h, sp->x,
                     sp->y, sp->boxW, sp->boxH, sp->mode, sp->prio, sp->affine);
    }
    for (i = 0; i < 4; i++)
        Platform_Log("  layer %d: kind %d %dx%d prio %d c256 %d", i, s->layers[i].kind, s->layers[i].w,
                     s->layers[i].h, s->layers[i].prio, s->layers[i].c256);
}
#endif

u64 gSetupTicks[SETUP_PARTS];
unsigned long gSetupRegions, gSetupGeos;

/* Stereo depth by priority alone: gpu_stereo.c's fallback when BG1 (the
 * gameplay plane it anchors to) is off. */
float LayerDepth(int prio)
{
    static const float depth[4] = { 0, 0, 0.5f, 1.0f };
    return depth[prio & 3];
}

void BindVerts(struct Vtx *v)
{
    C3D_BufInfo *buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, v, sizeof(struct Vtx), 3, 0x210);
}

void DrawBlankLines(void)
{
    if (!gBlankGeo.quads)
        return;
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    ApplyKind(DRAW_PLAIN, 0);
    AppendGeo(&gBlankGeo);
    Flush(SPLIT_END);
}

void ScissorRows(int way, int r0, int r1)
{
    switch (way) {
    case SCISSOR_ROWS:
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, (u32)r0, RT, (u32)r1);
        break;
    case SCISSOR_ROWS_UP:
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, (u32)(RT - r1), RT, (u32)(RT - r0));
        break;
    case SCISSOR_COLUMNS:
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)r0, 0, (u32)r1, RT);
        break;
    default:
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)(RT - r1), 0, (u32)(RT - r0), RT);
        break;
    }
}

static void BandScissor(int band)
{
    ScissorRows(gScissorWay, band ? FILT_BAND_ROWS : 0, band ? RT : FILT_BAND_ROWS);
}

void RenderScene(const struct Scene *s)
{
    int y0, pass, ri, nr, band, nd, fulls;
    u64 t0 = svcGetSystemTick(), t1;

    BuildItems(s);
    t1 = svcGetSystemTick();
    gSetupTicks[SETUP_ITEMS] += t1 - t0;
    t0 = t1;
    {
        /* colour = backdrop (top layer when nothing else is there), depth
         * just below it, stencil 0 */
        uint16_t c = s->bgPal[0];
        uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        r = r << 3 | r >> 2;
        g = g << 3 | g >> 2;
        b = b << 3 | b >> 2;
        C3D_RenderTargetClear(gTarget, C3D_CLEAR_ALL, r << 24 | g << 16 | b << 8 | 0xFF, DEPTH_CLEAR);
        /* here too, before any vertex is written: a clear may split the frame */
        if (gStereo > 0)
            C3D_RenderTargetClear(gTargetR, C3D_CLEAR_ALL, r << 24 | g << 16 | b << 8 | 0xFF, DEPTH_CLEAR);
    }
    C3D_FrameDrawOn(gTarget);
    C3D_SetViewport(0, 0, RT, RT);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthMap(true, -1.0f, 0.0f);
    SceneTexEnv();
    gCurValid = 0;
    gBatchFirst = -1;
    t1 = svcGetSystemTick();
    gSetupTicks[SETUP_CLEAR] += t1 - t0;
    t0 = t1;

    nr = BuildRegions(s);
    t1 = svcGetSystemTick();
    gSetupTicks[SETUP_REGIONS] += t1 - t0;
    t0 = t1;
    fulls = 0;
    for (ri = 0; ri < nr; ri++) {
        struct Region *r = &gRegions[ri];
        r->full = NeedsSecond(r);
        if (r->full && gGpuSave) {
            int t = TwoTarget(r);
            r->full = t < 0 ? 0 : t ? 2 : 1;
        }
        fulls |= 1 << r->full;
    }
    t1 = svcGetSystemTick();
    gSetupTicks[SETUP_SECOND] += t1 - t0;
    t0 = t1;
#ifdef CVAOS_DEV
    DebugRegions(s, nr);
#endif
    gRotW = 0;
    if (gClipBands)
        sGeoY1 = FILT_BAND_ROWS;
    BuildGeometry(s, nr);
    sGeoY1 = H;
    gSceneGeos = gNumGeos;
    gUnderFirst = gNumGeos;
    if (gStereo > 0 && StereoMoved(s))
        StereoUnderlayBuild(s);
    gSetupTicks[SETUP_GEOMETRY] += svcGetSystemTick() - t0;
    gSetupRegions += (unsigned long)nr;
    gSetupGeos += (unsigned long)gNumGeos;
    Platform_ProfileMark(PROF_GPU_REGIONS);
    if (EXPERIMENT(GPU_EXP_NO_SCENE))
        return;
    if (EXPERIMENT(GPU_EXP_HALF_FILL))
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 0, RT / 2, RT);
    /* the enlargers: in two bands (FiltBandsRun), each read back once drawn */
    for (band = 0; band < (gBanded ? 2 : 1); band++) {
        if (gBanded) {
            BandScissor(band);
            if (band) {         /* the same draws again: their state from scratch */
                SceneTexEnv();
                gCurValid = 0;
                gBatchFirst = -1;
                if (gClipBands) {   /* band 1's own geometry */
                    t0 = svcGetSystemTick();
                    sGeoY0 = FILT_BAND_ROWS;
                    BuildGeometry(s, nr);
                    sGeoY0 = 0;
                    gSceneGeos = gNumGeos;
                    gSetupTicks[SETUP_GEOMETRY] += svcGetSystemTick() - t0;
                }
            }
        }
        for (pass = 0; pass < PASS_COUNT; pass++) {
            if (((pass == PASS_W || pass == PASS_A) && EXPERIMENT(GPU_EXP_NO_PASS_A))
                || (pass == PASS_B1 && EXPERIMENT(GPU_EXP_NO_PASS_B1))
                || (pass == PASS_B2 && EXPERIMENT(GPU_EXP_NO_PASS_B2)))
                continue;
            /* a pass draws only the geometry of regions of its kind
             * (ListPass: r->full); the sprite window pass that of none */
            if (pass != PASS_W && !(fulls >> (pass == PASS_P ? 0 : pass >= PASS_X ? 2 : 1) & 1))
                continue;
            ListPass(s, pass);
            if (!gNumDraws)
                continue;
            nd = gNumDraws;
            CountPassPixels(pass);
            SetPass(pass);
            EmitDraws();
            if (gPassTrace) {
                Flush(SPLIT_PASS);
                QueueLabel(gGpuSave * 32 + band * 16 + pass, nd);
            }
        }
        Flush(SPLIT_END);
        if (band) {
            DrawBlankLines();
        } else {
            /* forced blank lines: white */
            struct TexMap m = { 0, 0, (SLOT_WHITE & 15) * 64 + 4, 0, 0, (SLOT_WHITE >> 4) * 64 + 4, ATLAS, ATLAS,
                                0, 0 };
            StereoUnderlayDraw(s);      /* 3D: under the shifted layers (before the white lines) */
            gBlankGeo.first = gNumVerts;
            gQuadUnit = UNIT_OBJ;
            for (y0 = 0; y0 < H; y0++)
                if (s->lines[y0].blank)
                    Quad(0, (float)y0, W, (float)y0 + 1, 1.0f, &m);
            gBlankGeo.quads = (gNumVerts - gBlankGeo.first) / 4;
            DrawBlankLines();
        }
        if (gBanded) {
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
            FiltBandQueue(band);
        }
    }
    if (EXPERIMENT(GPU_EXP_HALF_FILL))
        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    if (gStereo > 0)
        StereoRight(s);
}
