/* Software renderer: scene -> 240x160 XRGB8888.
 *
 * Composition per pixel: the two front-most visible layers (sprites and
 * backgrounds ordered by priority, sprites first at equal priority, then
 * the backdrop) are found, and the line's colour effect is applied to them.
 * Colours stay BGR555 until the final conversion, so the effects round
 * exactly as the GBA rules do. */
#include <string.h>
#include "scene.h"

#define W SCENE_W
#define H SCENE_H

enum { L_OBJ = 4, L_BACKDROP = 5 };

struct Px {
    uint16_t color;
    uint8_t layer;
    uint8_t semi;
};

/* per-line sprite buffer */
static uint16_t sObjColor[W];
static uint8_t sObjPrio[W];
static uint8_t sObjSemi[W];
static uint8_t sObjWin[W];
static uint8_t sObjValid[W];
/* background line buffers, bit 15 = opaque */
static uint16_t sBg[4][W];
static uint8_t sWin[W];
static uint32_t sRgb[0x8000];

static void InitRgb(void)
{
    uint32_t c;
    for (c = 0; c < 0x8000; c++) {
        uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        r = (r << 3) | (r >> 2);
        g = (g << 3) | (g >> 2);
        b = (b << 3) | (b >> 2);
        sRgb[c] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
}

static uint16_t Blend(uint16_t a, uint16_t b, int eva, int evb)
{
    int r = ((a & 31) * eva + (b & 31) * evb) >> 4;
    int g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
    int bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (uint16_t)(r | (g << 5) | (bl << 10));
}

static uint16_t Brightness(uint16_t c, int evy, int up)
{
    int ch[3] = { c & 31, (c >> 5) & 31, (c >> 10) & 31 }, i;
    for (i = 0; i < 3; i++)
        ch[i] = up ? ch[i] + (((31 - ch[i]) * evy) >> 4) : ch[i] - ((ch[i] * evy) >> 4);
    return (uint16_t)(ch[0] | (ch[1] << 5) | (ch[2] << 10));
}

static void SpritesLine(const struct Scene *s, int y)
{
    int i;

    memset(sObjValid, 0, sizeof(sObjValid));
    memset(sObjWin, 0, sizeof(sObjWin));
    for (i = 0; i < s->numSprites; i++) {
        const struct SceneSprite *sp = &s->sprites[i];
        int bw = sp->boxW, bh = sp->boxH, w = sp->w, h = sp->h, oy = sp->y, sx;
        int pa = sp->m[0], pb = sp->m[1], pc = sp->m[2], pd = sp->m[3];

        if (y < oy || y >= oy + bh)
            continue;
        for (sx = 0; sx < bw; sx++) {
            int x = sp->x + sx, tx, ty, t, idx;
            if (x < 0 || x >= W)
                continue;
            if (sp->affine) {
                int cx = sx - bw / 2, cy = y - oy - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    continue;
            } else {
                tx = sp->hflip ? w - 1 - sx : sx;
                ty = sp->vflip ? h - 1 - (y - oy) : y - oy;
            }
            t = (sp->tile + (ty >> 3) * sp->row + (tx >> 3) * sp->col) & 0x3FF;
            idx = sp->c256 ? s->tiles.obj256[t][(ty & 7) * 8 + (tx & 7)]
                           : s->tiles.obj16[t][(ty & 7) * 8 + (tx & 7)];
            if (!idx)
                continue;
            if (sp->mode == SCENE_SPRITE_WINDOW) {
                sObjWin[x] = 1;
                continue;
            }
            if (sObjValid[x] && sObjPrio[x] <= sp->prio)
                continue;
            sObjValid[x] = 1;
            sObjPrio[x] = sp->prio;
            sObjSemi[x] = sp->mode == SCENE_SPRITE_SEMI;
            sObjColor[x] = s->objPal[sp->c256 ? idx : sp->pal * 16 + idx];
        }
    }
}

static void TiledLine(const struct Scene *s, int bg, const struct SceneLineLayer *ll, int y, uint16_t *out)
{
    const struct SceneLayer *l = &s->layers[bg];
    int wm = l->w - 1, hm = l->h - 1, cw = l->w / 8;
    int py = (y + ll->sy) & hm, x;
    const struct SceneTileRef *row = &l->map[(py >> 3) * cw];

    for (x = 0; x < W; x++) {
        int px = (x + ll->sx) & wm, fx, fy, idx;
        struct SceneTileRef c = row[px >> 3];
        out[x] = 0;
        if (c.tile == SCENE_NO_TILE)
            continue;
        fx = (c.flip & 1) ? 7 - (px & 7) : px & 7;
        fy = (c.flip & 2) ? 7 - (py & 7) : py & 7;
        idx = l->c256 ? s->tiles.bg256[c.tile][fy * 8 + fx] : s->tiles.bg16[c.tile][fy * 8 + fx];
        if (idx)
            out[x] = s->bgPal[l->c256 ? idx : c.pal * 16 + idx] | 0x8000;
    }
}

static void AffineLine(const struct Scene *s, int bg, const struct SceneLineLayer *ll, uint16_t *out)
{
    const struct SceneLayer *l = &s->layers[bg];
    int size = l->w, cw = size >> 3, x;

    for (x = 0; x < W; x++) {
        int32_t tx = (int32_t)((uint32_t)ll->ox + (uint32_t)(ll->dx * x)) >> 8;
        int32_t ty = (int32_t)((uint32_t)ll->oy + (uint32_t)(ll->dy * x)) >> 8;
        int idx;
        out[x] = 0;
        if (l->wrap) {
            tx &= size - 1;
            ty &= size - 1;
        } else if (tx < 0 || ty < 0 || tx >= size || ty >= size) {
            continue;
        }
        idx = s->tiles.bg256[l->map[(ty >> 3) * cw + (tx >> 3)].tile][(ty & 7) * 8 + (tx & 7)];
        if (idx)
            out[x] = s->bgPal[idx] | 0x8000;
    }
}

static int InSpan(const struct SceneWinSpan *w, int x)
{
    return w->on && ((x >= w->a0 && x < w->a1) || (x >= w->b0 && x < w->b1));
}

static void WindowLine(const struct SceneLine *l)
{
    int x;
    for (x = 0; x < W; x++) {
        if (!l->windows)
            sWin[x] = 0x3F;
        else if (InSpan(&l->win[0], x))
            sWin[x] = l->winIn[0];
        else if (InSpan(&l->win[1], x))
            sWin[x] = l->winIn[1];
        else if (l->spriteWinOn && sObjWin[x])
            sWin[x] = l->winSprite;
        else
            sWin[x] = l->winOut;
    }
}

void Scene_Render(const struct Scene *s, uint32_t *fb)
{
    Scene_RenderLines(s, fb, 0, H);
}

void Scene_RenderLines(const struct Scene *s, uint32_t *fb, int y0, int y1)
{
    int y;

    if (!sRgb[0])
        InitRgb();
    for (y = y0; y < y1; y++) {
        const struct SceneLine *l = &s->lines[y];
        uint32_t *out = fb + (y - y0) * W;
        uint8_t order[20];
        int n = 0, prio, bg, x;
        struct Px backdrop;

        if (l->blank) {
            for (x = 0; x < W; x++)
                out[x] = 0xFFFFFFFFu;
            continue;
        }
        if (l->spritesOn) {
            SpritesLine(s, y);
        } else {
            memset(sObjValid, 0, sizeof(sObjValid));
            memset(sObjWin, 0, sizeof(sObjWin));
        }
        for (bg = 0; bg < 4; bg++) {
            const struct SceneLineLayer *ll = &l->layers[bg];
            if (!ll->on)
                continue;
            if (s->layers[bg].kind == SCENE_LAYER_AFFINE)
                AffineLine(s, bg, ll, sBg[bg]);
            else
                TiledLine(s, bg, ll, y, sBg[bg]);
        }
        WindowLine(l);

        /* front-to-back layer order */
        for (prio = 0; prio < 4; prio++) {
            if (l->spritesOn)
                order[n++] = (uint8_t)(L_OBJ | (prio << 4));
            for (bg = 0; bg < 4; bg++)
                if (l->layers[bg].on && s->layers[bg].prio == prio)
                    order[n++] = (uint8_t)bg;
        }

        backdrop.color = s->bgPal[0];
        backdrop.layer = L_BACKDROP;
        backdrop.semi = 0;
        for (x = 0; x < W; x++) {
            struct Px top = backdrop, second = backdrop;
            int w = sWin[x], found = 0, i, effects;
            uint16_t c;

            for (i = 0; i < n && found < 2; i++) {
                int layer = order[i] & 0xF;
                struct Px px;
                if (layer == L_OBJ) {
                    if (!sObjValid[x] || sObjPrio[x] != order[i] >> 4 || !(w & SCENE_BIT_OBJ))
                        continue;
                    px.color = sObjColor[x];
                    px.layer = L_OBJ;
                    px.semi = sObjSemi[x];
                } else {
                    uint16_t v = sBg[layer][x];
                    if (!(v & 0x8000) || !(w & (1 << layer)))
                        continue;
                    px.color = v & 0x7FFF;
                    px.layer = (uint8_t)layer;
                    px.semi = 0;
                }
                if (found++ == 0)
                    top = px;
                else
                    second = px;
            }

            c = top.color;
            effects = (w & SCENE_BIT_EFFECT) != 0;
            if (effects || top.semi) {
                int firstOk = (l->target1 >> top.layer) & 1;
                int secondOk = (l->target2 >> second.layer) & 1;
                if (top.semi && secondOk)
                    c = Blend(top.color, second.color, l->eva, l->evb);
                else if (firstOk && effects) {
                    if (l->blend == SCENE_BLEND_ALPHA && secondOk)
                        c = Blend(top.color, second.color, l->eva, l->evb);
                    else if (l->blend == SCENE_BLEND_BRIGHTEN)
                        c = Brightness(top.color, l->evy, 1);
                    else if (l->blend == SCENE_BLEND_DARKEN)
                        c = Brightness(top.color, l->evy, 0);
                }
            }
            out[x] = sRgb[c & 0x7FFF];
        }
    }
}
