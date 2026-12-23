/* 3DS GPU renderer (gpu.c): stereoscopic 3D (New 3DS, the 3D slider) -
 * the right eye's picture with the layers moved by their depth, and its
 * buffers. */
#include "gpu_internal.h"

/* ---- stereoscopic 3D (New 3DS, the 3D slider) ----
 * With the slider up and the game on the top screen, the scene is drawn
 * twice, once for each eye, every layer and sprite at a depth relative to
 * the gameplay plane BG1 (the depth plan below: BG0 and BG1 on the screen,
 * the layers and sprites the GBA draws behind BG1 behind it, a layer drawn
 * in front of BG1 slightly in front of the screen). Something at depth 1 is
 * shifted by gStereo / 2 pixels to the left in the left eye's picture and
 * to the right in the right eye's (behind the screen); a negative depth the
 * other way round. The geometry is built once; the right eye's is a copy
 * (sVertsR) with the shifts, drawn by the same passes into its own target.
 *
 * None of this with the slider down, on an Old 3DS or with the game on the
 * bottom screen. Menus (Panel_InGameplay: title and file screens, the pause
 * menu, the map screen, the shop, ...) are drawn flat
 * whatever the slider says: their windows sit on BG layers of priority 2
 * and 3 and would float behind the screen. Such a frame is a plain 2D frame
 * (no right eye drawn, the LCD in 2D mode), as with the slider down; the
 * right eye's buffers stay, so going back to play costs nothing. The
 * feature is experimental (OPTIONS, README): the depth comes from the GBA
 * priorities and the room's scroll modes, BG1 taken as the gameplay plane. */
#define STEREO_MAX 6.0f     /* disparity of the farthest layer at the slider's top, game pixels */
float gStereo;       /* this frame's disparity of the farthest layer drawn (0: one picture) */
int gStereoDrawn;    /* the right eye's picture was drawn this frame */
int gStereoOn;       /* the top screen shows this frame in 3D (Platform_GpuPresent) */
static int sStereoReady = -1;   /* -1 not tried (or released), 0 not possible (memory), 1 ready */
static int sStereoDown;         /* frames the slider has been down with 3D ready (StereoRelease) */
C3D_Tex gTargetRTex;
C3D_RenderTarget *gTargetR;
static struct Vtx *sVertsR;
struct Geo gBlankGeo;    /* the forced blank lines (drawn after the passes) */
unsigned long gStat3D, gStatFlat;   /* frames drawn for both eyes / with the slider up but flat */
unsigned long gStatMenu2D;          /* frames with the slider up shown 2D because a menu is up */
static int sStereoWasFlat, sStereoFlatLogs;  /* the previous frame was "flat"; runs of them logged (once each) */

/* ---- depth plan: anchored to the gameplay plane (BG1) ----
 * The game draws the room's walkable tiles (the collision map) on BG1, mostly at
 * priority 1, but some rooms reorder priorities for draw order (Clock Tower:
 * BG0 0, BG1 2, BG2 1, BG3 3, BG2 an alpha-blended foreground). Depth is
 * therefore relative to BG1, not to the raw priority:
 * - BG0 (HUD, text): depth 0, always.
 * - BG1, when on: depth 0 (the plane Soma stands on).
 * - a rear layer (drawn behind BG1: priority p > P1 = BG1's priority, or
 *   p == P1 and bg > 1): its depth comes from how the game scrolls it, the
 *   room's scroll mode (gEwramData->bgInfo[bg].scrollMode, applied each
 *   frame by Bg_UpdateScrollModes in decomp/src/engine/bg_effects.c). The
 *   share r of the camera's movement it follows (StereoScrollRatio; both
 *   axes, weighted by how far the room lets the camera travel on each) maps
 *   to depth (StereoRatioDepth): r >= 1 (locked to the camera, a rear wall)
 *   DEPTH_WALL, r = 0.5 DEPTH_MID, r = 0 (fixed on the screen: sky, far
 *   scenery, autoscrolled clouds) 1.0, linear in between. Scroll modes the
 *   camera does not drive (scripted, unknown): by priority,
 *   (p - P1) / (3 - P1), at equal priority half a step.
 * - depth never decreases toward the back: a rear layer drawn behind
 *   another gets at least its depth, DEPTH_SEP more where that stays <= 1
 *   (two camera-locked layers: 0.35 and 0.45), and line by line for bands.
 * - bands (StereoBands): a rear layer whose depth varies by line - an
 *   affine layer whose scale changes by line (BgEffect_Bg2Perspective's
 *   ceiling and floor, scroll mode 18: the horizon line farthest) or BG3
 *   under an H-blank strip parallax (scroll mode 14,
 *   BgEffect_Bg3ScanlineParallax: faster strips nearer; mode 20: the
 *   static sky, then three faster strips at the bottom) - goes up to
 *   BAND_SPAN in front of its own depth on its nearest lines. Each quad of
 *   such a layer lies within one run of equal scroll (or one affine line
 *   step: ItemQuads), so it moves by the shift of its top line: no seam
 *   inside a quad, whole-pixel steps between strips.
 * - a layer in front of BG1 (other than BG0): a gentle pop-out, STEREO_POP
 *   (-0.2: about -1 px at the slider's top). Not for a full-screen
 *   alpha-blended wash (first blend target, nearly every visible cell
 *   drawn): a translucent veil in front of the eyes with nothing to fuse
 *   on, it stays on the screen. CVAOS_STEREO_POP=0: no pop-out, 2: also
 *   for washes.
 * - BG1 off (cut-scenes, odd scenes): LayerDepth(prio) for every
 *   layer and sprite priority.
 * - sprites: those at priority <= P1 (Soma, enemies, items, effects, HUD
 *   sprites) on the screen; never popped out. A sprite at priority p > P1
 *   (the GBA draws it behind BG1: background gears, torches, distant
 *   enemies) takes the depth of the rear layer of priority p (its nearest
 *   line), so it stays on the wall it is drawn on; with no layer at p, that
 *   of the rear layer in front of it, else the priority plan - never
 *   nearer than a layer it is drawn behind, never farther than one drawn
 *   behind it.
 * - room exceptions: StereoOverride, empty for now.
 * Shifts are whole pixels, rounded symmetrically (a negative depth too). */
#define STEREO_POP (-0.2f)
#define DEPTH_WALL 0.35f    /* a rear layer locked 1:1 to the camera */
#define DEPTH_MID 0.6f      /* a rear layer at half the camera's speed */
#define DEPTH_SEP 0.1f      /* a rear layer behind one at the same depth: this much farther */
#define BAND_SPAN 0.4f      /* a banded layer's nearest line: this much in front of its depth */
static unsigned long sPlanFrame = (unsigned long)-1;
static const struct Scene *sPlanScene;
static int sBgPx[4];        /* this frame's shift of each BG layer, whole pixels (< 0: in front);
                             * a banded layer's largest */
static int sSprPx[4];       /* the same of sprites by OAM priority */
static int sPlanMoved;      /* anything shifted (a BG layer or a drawn sprite) */
#define STEREO_BY_LINE (-1000)  /* StereoGeoPx: shift each quad by its top line's sLinePx */
static uint8_t sLayerBanded[4];  /* the layer's shift varies by line: sLinePx */
static int8_t sLinePx[4][H];

/* Whole pixels of depth d, rounded half away from zero (not (int)(x + 0.5f),
 * which rounds -1.4 to 0 and -0.6 to 0). */
static int StereoRound(float x)
{
    return x < 0 ? -(int)(-x + 0.5f) : (int)(x + 0.5f);
}

/* Whether layer bg (in front of BG1) is a full-screen translucent wash: an
 * alpha-blend first target on the lines where it is on, and nearly all
 * (15/16) of the visible map cells drawn, sampled every 8 pixels. */
static int StereoWash(const struct Scene *s, int bg)
{
    const struct SceneLayer *l = &s->layers[bg];
    int y, x, lines = 0, alpha = 0, cells = 0, drawn = 0;

    for (y = 0; y < H; y += 8) {
        const struct SceneLine *ln = &s->lines[y];
        if (!ln->layers[bg].on)
            continue;
        lines++;
        if (ln->blend == SCENE_BLEND_ALPHA && (ln->target1 >> bg & 1))
            alpha++;
        if (l->kind != SCENE_LAYER_TILED)
            continue;
        for (x = 0; x < W; x += 8) {
            int row = (int)((unsigned)(ln->layers[bg].sy + y) / 8 % (l->h / 8));
            int col = (int)((unsigned)(ln->layers[bg].sx + x) / 8 % (l->w / 8));
            unsigned t = l->map[row * (l->w / 8) + col].tile;
            cells++;
            if (t != SCENE_NO_TILE && !(l->c256 ? s->empty256[t] : s->empty16[t]))
                drawn++;
        }
    }
    /* affine layers: no cell sample, a blended one counts as a wash */
    return lines && alpha * 2 > lines && (l->kind != SCENE_LAYER_TILED || drawn * 16 >= cells * 15);
}

/* The scale the scroll modes 11-13, 15, 16, 23 give a layer of size lay in
 * a room of size room (Bg_ScaleScroll: the layer crosses its width while
 * the camera crosses the room's, both less margin). */
static float StereoScaled(int lay, int room, int margin)
{
    float r;

    if (room <= margin)
        return 0;
    r = (float)(lay - margin) / (float)(room - margin);
    return r < 0 ? 0 : r > 2 ? 2 : r;
}

/* The share of the camera's movement that layer bg follows (1: locked to
 * it, 0.5: half its speed, 0: fixed on the screen), from its scroll mode
 * (Bg_UpdateScrollModes); -1 when the camera does not drive it (scripted
 * effects, modes the switch there does not handle) or outside the game.
 * The two axes are weighted by how far the camera can travel on each in
 * this room (the BG1 map less the screen); a one-screen room: their mean. */
static float StereoScrollRatio(int bg)
{
    int mode, w, h, m1, w1, h1;
    float rx = 1, ry = 1, ax, ay;

    if (!Panel_BgScroll(bg, &mode, &w, &h) || !Panel_BgScroll(1, &m1, &w1, &h1))
        return -1;
    switch (mode) {
    case 1: case 19: case 26:           /* BG1's velocity, 1:1 */
    case 24: case 31: case 36:          /* 1:1 plus an H-blank wave */
    case 27:                            /* affine, placed from BG1's position */
        break;
    case 2: rx = 0.5f; break;
    case 3: ry = 0.5f; break;
    case 4: rx = ry = 0.5f; break;
    case 5: rx = 2; break;              /* faster than the camera */
    case 6: ry = 2; break;
    case 7: rx = ry = 2; break;
    case 11: case 23:                   /* scaled to the map's width (23: plus a wave) */
        rx = StereoScaled(w, w1, 0xF0);
        break;
    case 12:
        ry = StereoScaled(h, h1, 0xD0);
        break;
    case 13: case 15: case 16:          /* scaled both ways (15, 16: plus a wave) */
        rx = StereoScaled(w, w1, 0xF0);
        ry = StereoScaled(h, h1, 0xD0);
        break;
    case 30:                            /* horizontally 1:1, vertically a fixed wave */
        ry = 0;
        break;
    case 0:                             /* not scrolled */
    case 8: case 10:                    /* autoscroll */
    case 14: case 20:                   /* H-blank strip parallax, by the timer */
    case 18:                            /* the perspective ceiling and floor */
    case 21: case 25: case 32:          /* fixed rotation, fixed wave */
        rx = ry = 0;
        break;
    default:                            /* 9, 22, 28, 29, 33-35: not camera-driven */
        return -1;
    }
    ax = w1 > 240 ? (float)(w1 - 240) : 0;
    ay = h1 > 160 ? (float)(h1 - 160) : 0;
    return ax + ay > 0 ? (rx * ax + ry * ay) / (ax + ay) : (rx + ry) * 0.5f;
}

/* Depth of a rear layer following share r of the camera's movement. */
static float StereoRatioDepth(float r)
{
    if (r >= 1)
        return DEPTH_WALL;
    if (r >= 0.5f)
        return DEPTH_WALL + (DEPTH_MID - DEPTH_WALL) * (1 - r) * 2;
    return DEPTH_MID + (1 - DEPTH_MID) * (0.5f - r) * 2;
}

/* A rear layer's depth corrected for one room (none yet): the one place a
 * small table keyed by area, room and BG would go, should a room's art
 * contradict its scroll setup. */
static float StereoOverride(int bg, float depth)
{
    (void)bg;
    return depth;
}

/* Whether rear layer bg has bands this frame, and if so t[y] (0 its
 * farthest line .. 1 its nearest) on every line:
 * - affine with a scale changing by line by more than a quarter (a
 *   perspective plane: BgEffect_Bg2Perspective): t from the horizontal
 *   step |dx| (texels per pixel grow with distance), largest farthest;
 * - BG3 under strip parallax with the H-blank table in effect (the lines'
 *   scroll differs): t from each line's speed in that table - mode 14
 *   (BgEffect_Bg3ScanlineParallax) timer * (64 - y / 2) / 16 on the top
 *   128 lines, 0 below; mode 20 0 on the top 128 lines, then 8 lines at
 *   1x, 8 at 1.5x, the rest at 2x. */
static int StereoBands(const struct Scene *s, int bg, float *t)
{
    const struct SceneLayer *l = &s->layers[bg];
    int y, mode, w, h, vary = 0;

    if (l->kind == SCENE_LAYER_AFFINE) {
        float lo = 1e9f, hi = 0;
        for (y = 0; y < H; y++) {
            const struct SceneLineLayer *ll = &s->lines[y].layers[bg];
            float a = (float)(ll->dx < 0 ? -ll->dx : ll->dx);
            if (!ll->on)
                continue;
            if (a < lo)
                lo = a;
            if (a > hi)
                hi = a;
        }
        if (hi <= 0 || hi < lo * 1.25f)
            return 0;
        for (y = 0; y < H; y++) {
            const struct SceneLineLayer *ll = &s->lines[y].layers[bg];
            t[y] = ll->on ? (hi - (float)(ll->dx < 0 ? -ll->dx : ll->dx)) / (hi - lo) : 0;
        }
        return 1;
    }
    if (bg != 3 || l->kind != SCENE_LAYER_TILED || !Panel_BgScroll(3, &mode, &w, &h) || (mode != 14 && mode != 20))
        return 0;
    for (y = 1; y < H && !vary; y++)
        vary = s->lines[y].layers[bg].sx != s->lines[0].layers[bg].sx;
    if (!vary)
        return 0;
    for (y = 0; y < H; y++)
        t[y] = mode == 14 ? (y < 128 ? (float)(64 - y / 2) / 64 : 0)
                          : (y < 128 ? 0 : y < 136 ? 0.5f : y < 144 ? 0.75f : 1);
    return 1;
}

/* This frame's shifts (once per frame: StereoMoved and StereoRight). */
static void StereoPlan(const struct Scene *s)
{
    static int sPop = -1;
    static float sT[H], sLineD[2][H];   /* bands; the rear layers' depth by line, front first */
    int bg, p, i, y, p1, r1, n = 0, rear[2] = { 0, 0 };
    float depth[4], minD[4] = { 0 }, maxD[4] = { 0 }, step, front = 0;

    if (sPlanFrame == gPlatformFrame && sPlanScene == s)
        return;
    sPlanFrame = gPlatformFrame;
    sPlanScene = s;
    if (sPop < 0) {
        const char *e = Dev_Env("CVAOS_STEREO_POP");
        sPop = e && *e ? atoi(e) : 1;
    }
    memset(sBgPx, 0, sizeof(sBgPx));
    memset(sLayerBanded, 0, sizeof(sLayerBanded));
    if (s->layers[1].kind == SCENE_LAYER_OFF) {
        for (p = 0; p < 4; p++)
            sSprPx[p] = StereoRound(gStereo * LayerDepth(p));
        for (bg = 0; bg < 4; bg++)
            if (s->layers[bg].kind != SCENE_LAYER_OFF)
                sBgPx[bg] = sSprPx[s->layers[bg].prio & 3];
    } else {
        int game = Panel_InGameplay();
        p1 = s->layers[1].prio & 3;
        r1 = p1 * 4 + 1;                    /* draw rank: priority, then BG number */
        step = 1.0f / (float)(3 - p1 > 0 ? 3 - p1 : 1);
        for (p = 0; p < 4; p++)
            depth[p] = p > p1 ? (float)(p - p1) * step : 0;
        /* the rear layers in draw order, front first; the others pop out */
        for (bg = 2; bg < 4; bg++) {
            int prio = s->layers[bg].prio & 3, rank = prio * 4 + bg;
            if (s->layers[bg].kind == SCENE_LAYER_OFF)
                continue;
            if (rank > r1) {
                if (n && (s->layers[rear[0]].prio & 3) * 4 + rear[0] > rank) {
                    rear[1] = rear[0];
                    rear[0] = bg;
                } else {
                    rear[n] = bg;
                }
                n++;
            } else if (sPop >= 2 || (sPop == 1 && !StereoWash(s, bg))) {
                sBgPx[bg] = StereoRound(gStereo * STEREO_POP);
            }
        }
        for (i = 0; i < n; i++) {
            int prio, banded, px, lo = 127, hi = -128;
            float r, d, *ld = sLineD[i];
            bg = rear[i];
            prio = s->layers[bg].prio & 3;
            r = game ? StereoScrollRatio(bg) : -1;
            d = StereoOverride(bg, r >= 0 ? StereoRatioDepth(r) : prio > p1 ? depth[prio] : 0.5f * step);
            if (i) {                            /* not nearer than the layer in front */
                float m = front + DEPTH_SEP < 1 ? front + DEPTH_SEP : 1;
                if (m < front)
                    m = front;
                if (d < m)
                    d = m;
            }
            front = d;
            banded = StereoBands(s, bg, sT);
            minD[bg] = maxD[bg] = d;
            for (y = 0; y < H; y++) {
                float e = banded ? d - BAND_SPAN * sT[y] : d;
                if (e < 0)
                    e = 0;
                if (i && e < sLineD[0][y])      /* line by line too */
                    e = sLineD[0][y];
                ld[y] = e;
                if (e < minD[bg])
                    minD[bg] = e;
                if (e > maxD[bg])
                    maxD[bg] = e;
                if (banded) {
                    px = StereoRound(gStereo * e);
                    sLinePx[bg][y] = (int8_t)px;
                    if (px < lo)
                        lo = px;
                    if (px > hi)
                        hi = px;
                }
            }
            if (!banded && i && maxD[bg] > d) {
                /* a flat layer behind a banded one: as far as its farthest line */
                banded = 1;
                for (y = 0; y < H; y++) {
                    px = StereoRound(gStereo * ld[y]);
                    sLinePx[bg][y] = (int8_t)px;
                    if (px < lo)
                        lo = px;
                    if (px > hi)
                        hi = px;
                }
            }
            sLayerBanded[bg] = banded && lo != hi;
            sBgPx[bg] = banded ? hi : StereoRound(gStereo * d);
        }
        /* sprites behind BG1: on the rear layer of their priority */
        for (p = 0; p < 4; p++) {
            float d = depth[p], lo = 0, hi = 2;
            int match = -1, hasLo = 0;
            if (p <= p1) {
                sSprPx[p] = 0;
                continue;
            }
            for (i = 0; i < n; i++) {
                int prio = s->layers[rear[i]].prio & 3;
                if (prio < p) {                 /* drawn in front of these sprites */
                    if (!hasLo || maxD[rear[i]] > lo)
                        lo = maxD[rear[i]];
                    hasLo = 1;
                } else {                        /* drawn behind them */
                    if (match < 0 && prio == p)
                        match = rear[i];
                    if (minD[rear[i]] < hi)
                        hi = minD[rear[i]];
                }
            }
            if (match >= 0)
                d = minD[match];
            else if (hasLo)
                d = lo;
            if (d > hi)
                d = hi;
            if (hasLo && d < lo)
                d = lo;
            sSprPx[p] = StereoRound(gStereo * d);
        }
    }
    sPlanMoved = sBgPx[0] | sBgPx[1] | sBgPx[2] | sBgPx[3];
    if (!sPlanMoved && (sSprPx[0] | sSprPx[1] | sSprPx[2] | sSprPx[3]))
        for (i = 0; i < s->numSprites && !sPlanMoved; i++)
            if (s->sprites[i].mode != SCENE_SPRITE_WINDOW && sSprPx[s->sprites[i].prio & 3])
                sPlanMoved = 1;
}

/* The shift of BG layer bg in this frame, whole pixels for both eyes
 * (> 0 behind the screen, < 0 in front; a banded layer's largest). */
static int StereoPx(const struct Scene *s, int bg)
{
    StereoPlan(s);
    return sBgPx[bg];
}

/* The shift of geometry g (a BG layer or a sprite; 0 for the backdrop and
 * the sprite-window masks); -1000 for a banded layer (by quad: sLinePx). */
static int StereoGeoPx(const struct Scene *s, const struct Geo *g)
{
    const struct Item *it;

    if (g->item < 0)
        return 0;
    it = &gItems[g->item];
    if (it->kind == ITEM_BG)
        return sLayerBanded[it->index] ? STEREO_BY_LINE : sBgPx[it->index];
    if (it->kind == ITEM_SPRITE)
        return sSprPx[s->sprites[it->index].prio & 3];
    return 0;
}

/* Whether anything moves: nothing off the screen plane (or the slider too
 * low for a whole pixel) - both eyes would see the same. */
int StereoMoved(const struct Scene *s)
{
    StereoPlan(s);
    return sPlanMoved;
}

/* The underlay. A shifted layer uncovers, at an edge of its picture, a strip
 * of what lies beyond it - where that is transparent and nothing else is
 * behind, the backdrop colour: a line a few pixels wide along the edge of a
 * room's window whose background is just as wide. So the moved layers are
 * drawn once more where they are, not shifted, after the passes and only
 * where the backdrop is the top (its depth is still the cleared one; the
 * copies lie between that and the backdrop's own, back to front by the
 * layers' order) - such a strip shows the layer's next columns instead.
 * Brighten/darken as the backdrop would have there. CVAOS_STEREO_FILL=0:
 * without it. */
int gUnderFirst;         /* its geometry records: gUnderFirst .. gNumGeos */

void StereoUnderlayBuild(const struct Scene *s)
{
    static int sOn = -1;
    int gi, v;

    gUnderFirst = gNumGeos;
    if (sOn < 0) {
        const char *e = Dev_Env("CVAOS_STEREO_FILL");
        sOn = !(e && *e == '0');
    }
    if (!sOn)
        return;
    for (gi = 0; gi < gSceneGeos; gi++) {
        const struct Geo *g = &gGeos[gi];
        int bg, n = g->quads * 4;
        float z;
        /* BG layers behind the screen only: a popped-out layer (px < 0)
         * uncovers what lies behind it, and sprites are never copied */
        if (g->item < 0 || gItems[g->item].kind != ITEM_BG || StereoPx(s, bg = gItems[g->item].index) <= 0)
            continue;
        if (gNumGeos == MAX_GEOS || gNumVerts + n > MAX_VERTS)
            break;
        /* above the cleared depth (Z_BACKDROP - 256 steps), below the
         * backdrop; a farther layer (higher rank) lower */
        z = Z_BACKDROP - (float)(8 + 8 * (s->layers[bg].prio * 6 + 1 + bg)) / 16777215.0f;
        memcpy(gVerts + gNumVerts, gVerts + g->first, (size_t)n * sizeof(struct Vtx));
        for (v = gNumVerts; v < gNumVerts + n; v++)
            gVerts[v].z = z;
        gGeos[gNumGeos] = *g;
        gGeos[gNumGeos].first = gNumVerts;
        gNumGeos++;
        gNumVerts += n;
    }
}

void StereoUnderlayDraw(const struct Scene *s)
{
    int gi;

    if (gNumGeos == gUnderFirst)
        return;
    Flush(SPLIT_PASS);
    gCurValid = 0;
    C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
    for (gi = gUnderFirst; gi < gNumGeos; gi++) {
        const struct Geo *g = &gGeos[gi];
        const struct Region *r = &gRegions[g->region];
        const struct Variant *var = &r->var[g->var];
        /* the window part's stencil test (the sprite window), as pass P */
        AddDraw(StencilKey(var->sRef, var->sMask, 0) | KindKey(TopKind(&gItems[0], var, &r->k), &r->k),
                ItemOwnTex(s, &gItems[g->item]), gi, 0);
    }
    EmitDraws();
    Flush(SPLIT_END);
}

/* Vertices [first, first + n) moved px whole pixels for the eyes: gVerts
 * (left eye) and sVertsR (right). Whole pixels (a fraction would only move
 * where the texels' nearest samples change), split between the eyes; clip
 * space has 2 / RT a pixel. The signed split also serves px < 0 (C division
 * truncates toward zero): px = -1 moves only the right eye 1 px left,
 * px = -3 the left eye 1 px right and the right eye 2 px left - crossed
 * disparity, in front of the screen. Sprites (regular quads and affine
 * RowQuads alike) move as whole vertex sets, like the layers. */
static void StereoShift(int first, int n, int px)
{
    float dl, dr;
    int v;

    if (!px)
        return;
    dl = (float)(px / 2) * 2 / RT;
    dr = (float)(px - px / 2) * 2 / RT;
    for (v = first; v < first + n; v++) {
        gVerts[v].x -= dl;
        sVertsR[v].x += dr;
    }
}

/* After the left eye's draws are recorded (the GPU reads the vertices only
 * when the frame is handed over, after this): the shifts into both eyes'
 * vertices, and the right eye's picture drawn by the same passes. */
void StereoRight(const struct Scene *s)
{
    int gi, pass;

    /* nothing off the screen plane this frame: shown in 2D without the
     * second drawing */
    if (!StereoMoved(s)) {
        if (!sStereoWasFlat && sStereoFlatLogs < 40) {
            char where[64];
            sStereoFlatLogs++;
            Debug_Where(where, sizeof(where));
            Platform_Log("gpu: 3D with nothing off the screen plane (disparity %.1f px, layer priorities "
                         "%d %d %d %d, off: -1); %s", gStereo,
                         s->layers[0].kind != SCENE_LAYER_OFF ? s->layers[0].prio : -1,
                         s->layers[1].kind != SCENE_LAYER_OFF ? s->layers[1].prio : -1,
                         s->layers[2].kind != SCENE_LAYER_OFF ? s->layers[2].prio : -1,
                         s->layers[3].kind != SCENE_LAYER_OFF ? s->layers[3].prio : -1, where);
        }
        sStereoWasFlat = 1;
        gStatFlat++;
        return;
    }
    sStereoWasFlat = 0;
    gStat3D++;
    memcpy(sVertsR, gVerts, (size_t)gNumVerts * sizeof(struct Vtx));
    for (gi = 0; gi < gSceneGeos; gi++) {      /* not the underlay: it stays */
        const struct Geo *g = &gGeos[gi];
        int px = StereoGeoPx(s, g), q;
        if (px == STEREO_BY_LINE) {
            /* a banded layer: each quad (within one run of lines of equal
             * scroll or affine step) by its top line; vertex y is
             * 1 - line / (RT / 2) in the scene target */
            const int8_t *lp = sLinePx[gItems[g->item].index];
            for (q = 0; q < g->quads; q++) {
                int y = (int)((1.0f - gVerts[g->first + q * 4].y) * (RT / 2) + 0.5f);
                StereoShift(g->first + q * 4, 4, lp[y < 0 ? 0 : y >= H ? H - 1 : y]);
            }
            continue;
        }
        StereoShift(g->first, g->quads * 4, px);
    }
    MarkDirty(sVertsR, (size_t)gNumVerts * sizeof(struct Vtx));
    BindVerts(sVertsR);
    C3D_FrameDrawOn(gTargetR);
    C3D_SetViewport(0, 0, RT, RT);
    SceneTexEnv();
    gCurValid = 0;
    gBatchFirst = -1;
    for (pass = 0; pass < PASS_COUNT; pass++) {
        ListPass(s, pass);
        if (!gNumDraws)
            continue;
        SetPass(pass);
        EmitDraws();
    }
    Flush(SPLIT_END);
    StereoUnderlayDraw(s);
    DrawBlankLines();
    BindVerts(gVerts);
    gStereoDrawn = 1;
}

/* ---- right-eye buffers and VRAM sharing ---- */

C3D_Tex gTargetRLinear;  /* the same of the right eye's gTargetRTex */
C3D_RenderTarget *gScreenTargetR;    /* the top screen's right eye (3D) */

/* The right eye's scene target: its texture in VRAM or FCRAM, the depth
 * and stencil buffer in VRAM (citro3d). */
static int StereoTarget(int vram)
{
    if (!(vram ? C3D_TexInitVRAM(&gTargetRTex, RT, RT, GPU_RGBA8) : C3D_TexInit(&gTargetRTex, RT, RT, GPU_RGBA8)))
        return 0;
    gTargetR = C3D_RenderTargetCreateFromTex(&gTargetRTex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
    if (gTargetR)
        return 1;
    C3D_TexDelete(&gTargetRTex);
    gTargetRTex.data = NULL;
    return 0;
}

/* The right eye's buffers: the LCD framebuffers (video.c) and the screen
 * target, which must be in VRAM, first, the scene target (best in VRAM
 * too), the vertices; all or none. */
static void StereoFree(void)
{
    if (gScreenTargetR)
        C3D_RenderTargetDelete(gScreenTargetR);
    if (sVertsR)
        linearFree(sVertsR);
    if (gTargetR)
        C3D_RenderTargetDelete(gTargetR);
    if (gTargetRTex.data)
        C3D_TexDelete(&gTargetRTex);
    gScreenTargetR = NULL;
    sVertsR = NULL;
    gTargetR = NULL;
    gTargetRTex.data = NULL;
    Video_StereoInit(0);
}

static int StereoAlloc(void)
{
    int ok = Video_StereoInit(1);

    if (ok)
        ok = (gScreenTargetR = C3D_RenderTargetCreate(SCREEN_H, SCREEN_TOP_W, GPU_RB_RGBA8, -1)) != NULL;
    if (ok)
        ok = StereoTarget(1) || StereoTarget(0);
    if (ok)
        ok = (sVertsR = linearAlloc(MAX_VERTS * sizeof(struct Vtx))) != NULL;
    if (ok) {
        C3D_TexSetFilter(&gTargetRTex, GPU_NEAREST, GPU_NEAREST);
        gTargetRLinear = gTargetRTex;
        C3D_TexSetFilter(&gTargetRLinear, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&gTargetRLinear, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    } else {
        StereoFree();
    }
    return ok;
}

/* Out of the open frame (StereoInit, StereoRelease, called in it before the
 * scene is recorded; FilterInit, after it), the GPU idle: citro3d deletes a
 * render target only outside a frame (svcBreak inside), and textures must not
 * be freed under the GPU. The caller begins a new frame after. Not while the
 * scene's bands run (gBandsRun: the queue is not citro3d's to end then). */
void OutOfFrame(void)
{
    C3D_FrameEnd(0);            /* what this frame has queued so far */
    C3D_FrameBegin(0);          /* waits for it */
    C3D_FrameEnd(0);            /* (empty) out of the frame */
}

/* Allocates right-eye buffers when the 3D slider is raised. If VRAM is short,
 * temporarily reclaims the enlargers' change-map render targets (unused in 3D)
 * and restores them in StereoRelease once the slider stays down. */
static int StereoInit(void)
{
    unsigned long before;
    int ok, moved = 0;

    OutOfFrame();
    before = (unsigned long)vramSpaceFree() >> 10;
    ok = StereoAlloc();
    if (!ok && gDiffReady > 0) {
        DiffFree();
        ok = StereoAlloc();
        DiffInit();
        moved = 1;
    }
    C3D_FrameBegin(0);
    Platform_Log(ok ? "gpu: 3D ready (VRAM %lu KiB free before, %lu after%s, linear heap %lu KiB free)"
                    : "gpu: no memory for 3D, the top screen stays 2D (VRAM %lu KiB free before, %lu after%s, "
                      "linear heap %lu KiB free)",
                 before, (unsigned long)vramSpaceFree() >> 10,
                 moved ? "; the change map gave its VRAM up for it" : "",
                 (unsigned long)linearSpaceFree() >> 10);
    return ok;
}

/* The right eye's buffers freed once the slider has stayed down
 * STEREO_RELEASE frames (or the game left the top screen), when the change
 * map is missing for want of their VRAM: it is made again, the enlargers
 * use it. The LCDs show 2D sets by then. */
#define STEREO_RELEASE 60
static void StereoRelease(void)
{
    OutOfFrame();
    StereoFree();
    DiffInit();
    C3D_FrameBegin(0);
    sStereoReady = -1;
    Platform_Log("gpu: 3D released, the slider down (VRAM %lu KiB free; the change map %s)",
                 (unsigned long)vramSpaceFree() >> 10, gDiffReady > 0 ? "back" : "still missing");
}

/* This frame's disparity of the farthest layer (game pixels): the 3D
 * slider on a New 3DS, with the game picture on the top screen. */
float StereoStrength(void)
{
    static int tested;
    /* tests: CVAOS_STEREO_AT=from[-to], frames: the slider down outside them */
    static unsigned long from, to = (unsigned long)-1;
    float slider;

    if (!tested) {
        const char *env;
        tested = 1;
        if ((env = Dev_Env("CVAOS_STEREO_AT")) != NULL) {
            char *end;
            from = strtoul(env, &end, 10);
            if (*end == '-')
                to = strtoul(end + 1, NULL, 10);
        }
    }
    if (gPresent <= 0)
        return 0;
    slider = Platform_Has3D() && gScreenLayout.gameOnTop && gPlatformFrame >= from && gPlatformFrame < to ? osGet3DSliderState() : 0;
    if (slider <= 0) {
        if (sStereoReady > 0 && gDiffNoMemory && ++sStereoDown >= STEREO_RELEASE)
            StereoRelease();
        return 0;
    }
    sStereoDown = 0;
    if (sStereoReady < 0)
        sStereoReady = StereoInit();    /* also in a menu: no stall when play resumes */
    if (sStereoReady > 0 && !Panel_InGameplay()) {
        gStatMenu2D++;
        return 0;
    }
    return sStereoReady ? slider * STEREO_MAX : 0;
}

int Platform_Shows3D(void)
{
    return gStereoOn;
}
