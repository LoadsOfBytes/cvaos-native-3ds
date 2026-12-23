/* 3DS GPU renderer (gpu.c): the geometry - quads of the layers (per run
 * of lines with the same parameters, split where the map wraps) and of
 * the sprites, cut to the windows. */
#include "gpu_internal.h"

/* ---- geometry ---- */

int gQuadUnit;

/* Vertex at screen position (x, y), texture size reciprocals iw, ih
 * (texture sizes are powers of two, so the products are exact). */
static void Vertex(struct Vtx *v, float x, float y, float z, const struct TexMap *m, float iw, float ih)
{
    if (gRotW) {
        /* screen target: 240 wide, the screen width tall (the LCDs scan
         * along the short side) */
        v->x = 1.0f - y / (SCREEN_H / 2);
        v->y = 1.0f - x * 2.0f / gRotW;
    } else {
        v->x = x / (RT / 2) - 1.0f;
        v->y = 1.0f - y / (RT / 2);
    }
    v->z = -z;
    v->u = (m->a * x + m->b * y + m->c) * iw;
    /* PICA texture rows run the other way: texel row 0 (first in memory) is
     * sampled at the top of v */
    v->v = 1.0f - (m->d * x + m->e * y + m->f) * ih;
    v->sel[0] = gQuadUnit == UNIT_BG;
    v->sel[1] = gQuadUnit == UNIT_OBJ;
    v->sel[2] = gQuadUnit == UNIT_OWN;
    v->sel[3] = 0;
}

/* Rectangle [x0, x1) x [y0, y1) at depth z: corners (x0, y0), (x1, y0),
 * (x0, y1), (x1, y1) - a triangle strip, or triangles 0 1 2 and 2 1 3. */
void Quad(float x0, float y0, float x1, float y1, float z, const struct TexMap *m)
{
    struct Vtx *v;
    float iw, ih;

    if (x0 >= x1 || y0 >= y1)
        return;
    if (gNumVerts + 4 > MAX_VERTS) {
        gOverflow = 1;
        return;
    }
    gStatPixels += (unsigned long)((x1 - x0) * (y1 - y0));
    v = gVerts + gNumVerts;
    iw = m->iw != 0 ? m->iw : 1.0f / m->tw;
    ih = m->ih != 0 ? m->ih : 1.0f / m->th;
    Vertex(v, x0, y0, z, m, iw, ih);
    Vertex(v + 1, x1, y0, z, m, iw, ih);
    Vertex(v + 2, x0, y1, z, m, iw, ih);
    Vertex(v + 3, x1, y1, z, m, iw, ih);
    gNumVerts += 4;
}

/* Keep the part of convex polygon (px, py)[n] where a x + b y + c >= 0
 * (Sutherland-Hodgman); returns its vertex count (at most n + 1). */
static int ClipPoly(float *px, float *py, int n, float a, float b, float c)
{
    float ox[12], oy[12];
    int i, m = 0;

    for (i = 0; i < n; i++) {
        int k = (i + 1) % n;
        float di = a * px[i] + b * py[i] + c, dk = a * px[k] + b * py[k] + c;
        if (di >= 0) {
            ox[m] = px[i];
            oy[m++] = py[i];
        }
        if ((di >= 0) != (dk >= 0)) {
            float t = di / (di - dk);
            ox[m] = px[i] + (px[k] - px[i]) * t;
            oy[m++] = py[i] + (py[k] - py[i]) * t;
        }
    }
    memcpy(px, ox, (size_t)m * sizeof(float));
    memcpy(py, oy, (size_t)m * sizeof(float));
    return m;
}

/* Convex polygon (px, py)[n] (ClipPoly: the box cut to the graphic +
 * AFF_MARGIN) at depth z as axis-aligned rectangles, one per run of pixel
 * rows that cover the same columns. Row y covers the pixels whose centres
 * (x + 0.5, y + 0.5) lie in the polygon, kept inside the box [bx0, bx1) x
 * [by0, by1): the pixels the polygon itself would cover, every sample
 * within AFF_MARGIN of the graphic.
 *
 * Rectangles because slanted triangles are not safe on the console: a draw
 * call that followed the polygons of affine sprites lost its triangles
 * (Clock Tower's gears behind Golem, the sky behind Disc Armor's ring). */
static void RowQuads(const float *px, const float *py, int n, int bx0, int by0, int bx1, int by1, float z,
                     const struct TexMap *m)
{
    float lo, hi;
    int i, y, ya, yb, run = -1, rx0 = 0, rx1 = 0;

    if (n < 3)
        return;
    lo = hi = py[0];
    for (i = 1; i < n; i++) {
        if (py[i] < lo)
            lo = py[i];
        if (py[i] > hi)
            hi = py[i];
    }
    ya = (int)floorf(lo);
    yb = (int)ceilf(hi);
    if (ya < by0)
        ya = by0;
    if (yb > by1)
        yb = by1;
    for (y = ya; y <= yb; y++) {
        int x0 = 0, x1 = 0;
        if (y < yb) {
            /* the polygon's extent on the row's centre line (a vertex on
             * the line counts for the edges below it only) */
            float c = (float)y + 0.5f, xl = 1e9f, xr = -1e9f;
            for (i = 0; i < n; i++) {
                int j = i + 1 < n ? i + 1 : 0;
                if ((py[i] <= c) != (py[j] <= c)) {
                    float x = px[i] + (c - py[i]) * (px[j] - px[i]) / (py[j] - py[i]);
                    if (x < xl)
                        xl = x;
                    if (x > xr)
                        xr = x;
                }
            }
            /* the columns whose centres x + 0.5 are in [xl, xr] */
            if (xl <= xr) {
                x0 = (int)ceilf(xl - 0.5f);
                x1 = (int)floorf(xr - 0.5f) + 1;
                if (x0 < bx0)
                    x0 = bx0;
                if (x1 > bx1)
                    x1 = bx1;
            }
        }
        if (run >= 0 && (y == yb || x0 != rx0 || x1 != rx1)) {
            Quad((float)rx0, (float)run, (float)rx1, (float)y, z, m);
            run = -1;
        }
        if (run < 0 && x0 < x1) {
            run = y;
            rx0 = x0;
            rx1 = x1;
        }
    }
}

/* ---- composition ---- */

void MakeRegionKey(const struct SceneLine *l, struct RegionKey *k)
{
    int i;
    memset(k, 0, sizeof(*k));
    k->blank = l->blank;
    k->spritesOn = l->spritesOn;
    for (i = 0; i < 4; i++)
        k->layerOn[i] = l->layers[i].on;
    k->windows = l->windows;
    k->win[0] = l->win[0];
    k->win[1] = l->win[1];
    k->winIn[0] = l->winIn[0];
    k->winIn[1] = l->winIn[1];
    k->winOut = l->winOut;
    k->spriteWinOn = l->spriteWinOn;
    k->winSprite = l->winSprite;
    k->blend = l->blend;
    k->target1 = l->target1;
    k->target2 = l->target2;
    k->eva = l->eva;
    k->evb = l->evb;
    k->evy = l->evy;
}

static int InSpan(const struct SceneWinSpan *w, int x)
{
    return w->on && ((x >= w->a0 && x < w->a1) || (x >= w->b0 && x < w->b1));
}

/* winSprites: a sprite-window sprite is on these lines (else nothing is
 * inside the sprite window: the outside alone, gGpuSave - the inside
 * variant drew every layer again, for nothing). */
int MakeVariants(const struct SceneLine *l, struct Variant *v, int winSprites)
{
    int n = 0, x = 0;
    if (!l->windows) {
        v[0].x0 = 0; v[0].x1 = W; v[0].mask = 0x3F; v[0].sMask = 0; v[0].sRef = 0;
        return 1;
    }
    while (x < W) {
        int r = InSpan(&l->win[0], x) ? 0 : InSpan(&l->win[1], x) ? 1 : 2, e = x + 1;
        while (e < W && (InSpan(&l->win[0], e) ? 0 : InSpan(&l->win[1], e) ? 1 : 2) == r)
            e++;
        if (r < 2) {
            v[n].x0 = x; v[n].x1 = e; v[n].mask = l->winIn[r]; v[n].sMask = 0; v[n].sRef = 0; n++;
        } else if (l->spriteWinOn && winSprites) {
            v[n].x0 = x; v[n].x1 = e; v[n].mask = l->winSprite; v[n].sMask = 0x40; v[n].sRef = 0x40; n++;
            v[n].x0 = x; v[n].x1 = e; v[n].mask = l->winOut; v[n].sMask = 0x40; v[n].sRef = 0; n++;
        } else {
            v[n].x0 = x; v[n].x1 = e; v[n].mask = l->winOut; v[n].sMask = 0; v[n].sRef = 0; n++;
        }
        x = e;
    }
    return n;
}

/* Empty-tile culling: fully transparent cells of tiled layers are omitted
 * from geometry to save GPU fillrate. Bit c of sRowMask[bg][row] indicates
 * cell (c, row) is non-empty; cached per frame and row on first use. */
static uint64_t sRowMask[4][64];

/* Geometry counters logged every 600 frames. */
unsigned long gStatRowMasks, gStatTiledCalls, gStatTiledRows, gStatItemQuads;

static uint64_t RowMask(const struct Scene *s, int bg, int row)
{
    const struct SceneLayer *l = &s->layers[bg];
    const struct SceneTileRef *c = &l->map[row * (l->w / 8)];
    uint64_t m = 0;
    int i, cw = l->w / 8;

    if ((gRowOk[bg] >> row) & 1)
        return sRowMask[bg][row];
    gStatRowMasks++;
    for (i = 0; i < cw; i++) {
        unsigned t = c[i].tile;
        if (t != SCENE_NO_TILE && !(l->c256 ? s->empty256[t] : s->empty16[t]))
            m |= (uint64_t)1 << i;
    }
    sRowMask[bg][row] = m;
    gRowOk[bg] |= 1ull << row;
    return m;
}

/* Rectangle [xa, xb) x [ya, yb) of tiled layer bg at scroll (sx, sy), in
 * its atlas quadrant: split where the map wraps (the atlas does not), so
 * each piece maps to one continuous part of the quadrant. */
static void TiledRect(const struct SceneLayer *l, int bg, int xa, int xb, int ya, int yb, float z, int sx, int sy)
{
    struct TexMap m;
    int qx = (bg & 1) * 512, qy = (bg >> 1) * 512 + gLayers[bg].rowOff * 8, y = ya;

    memset(&m, 0, sizeof(m));
    m.a = 1;
    m.e = 1;
    TexSize(&m, ATLAS, ATLAS);
    while (y < yb) {
        int v = (sy + y) & (l->h - 1), ye = y + l->h - v, x = xa;
        if (ye > yb)
            ye = yb;
        m.f = (float)(qy + v - y);
        while (x < xb) {
            int u = (sx + x) & (l->w - 1), xe = x + l->w - u;
            if (xe > xb)
                xe = xb;
            m.c = (float)(qx + u - x);
            Quad((float)x, (float)y, (float)xe, (float)ye, z, &m);
            x = xe;
        }
        y = ye;
    }
}

/* The cells of a map row cw cells wide (cw <= 64) that n > 0 columns
 * from map column u0 touch, wrapping: bit c for cell c - the cells the
 * walk in TiledQuads steps through, ((u0 & 7) + n + 7) / 8 of them. */
static uint64_t SpanMask(int u0, int n, int cw)
{
    uint64_t all = cw >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << cw) - 1, m;
    int first = u0 >> 3, count = ((u0 & 7) + n + 7) >> 3;

    if (count >= cw)
        return all;
    m = ((uint64_t)1 << count) - 1;
    if (first)
        m = (m << first | m >> (cw - first)) & all;
    return m;
}

/* Quads of tiled layer bg on lines [y0, y1) (one scroll position sx, sy),
 * columns [x0, x1), only over cells that show something. Rows of cells
 * where every cell does are merged into one rectangle. */
static void TiledQuads(const struct Scene *s, int bg, int y0, int y1, int x0, int x1, float z, int sx, int sy)
{
    const struct SceneLayer *l = &s->layers[bg];
    int y = y0, fullFrom = -1;
    uint64_t span;

    gStatTiledCalls++;
    span = x1 > x0 ? SpanMask((sx + x0) & (l->w - 1), x1 - x0, l->w / 8) : 0;
    while (y < y1) {
        int ty = (sy + y) & (l->h - 1), ye = y + 8 - (ty & 7);
        gStatTiledRows++;
        uint64_t mask = RowMask(s, bg, ty >> 3);
        int u, x, full;

        if (ye > y1)
            ye = y1;
        /* is every cell in [x0, x1) shown? */
        full = (mask & span) == span;
        if (full) {
            if (fullFrom < 0)
                fullFrom = y;
            y = ye;
            continue;
        }
        if (fullFrom >= 0) {
            TiledRect(l, bg, x0, x1, fullFrom, y, z, sx, sy);
            fullFrom = -1;
        }
        /* runs of shown cells on this row of cells */
        u = (sx + x0) & (l->w - 1);
        x = x0;
        while (x < x1) {
            int xs, xe = x + 8 - (u & 7);
            if (!((mask >> (u >> 3)) & 1)) {
                u = (u + xe - x) & (l->w - 1);
                x = xe;
                continue;
            }
            xs = x;
            while (x < x1 && ((mask >> (u >> 3)) & 1)) {
                xe = x + 8 - (u & 7);
                u = (u + xe - x) & (l->w - 1);
                x = xe;
            }
            TiledRect(l, bg, xs, x < x1 ? x : x1, y, ye, z, sx, sy);
        }
        y = ye;
    }
    if (fullFrom >= 0)
        TiledRect(l, bg, x0, x1, fullFrom, y1, z, sx, sy);
}

/* Geometry of item it on lines [y0, y1), clipped to columns [x0, x1). */
void ItemQuads(const struct Scene *s, const struct Item *it, int y0, int y1, int x0, int x1)
{
    struct TexMap m;

    gStatItemQuads++;
    memset(&m, 0, sizeof(m));
    gQuadUnit = ItemOwnTex(s, it) ? UNIT_OWN : it->kind == ITEM_BG ? UNIT_BG : UNIT_OBJ;
    if (it->kind == ITEM_BACKDROP) {
        /* the backdrop slot's solid tile, sampled in its middle */
        m.c = (float)((SLOT_BACKDROP & 15) * 64 + 4);
        m.f = (float)((SLOT_BACKDROP >> 4) * 64 + 4);
        TexSize(&m, ATLAS, ATLAS);
        Quad((float)x0, (float)y0, (float)x1, (float)y1, it->z, &m);
    } else if (it->kind == ITEM_BG) {
        const struct SceneLayer *l = &s->layers[it->index];
        int y = y0;
        TexSize(&m, l->w, l->h);
        while (y < y1) {
            const struct SceneLineLayer *ll = &s->lines[y].layers[it->index];
            int e = y + 1;
            if (l->kind == SCENE_LAYER_AFFINE) {
                /* lines whose start point advances evenly share a quad */
                int32_t ddx = 0, ddy = 0;
                if (e < y1) {
                    ddx = s->lines[e].layers[it->index].ox - ll->ox;
                    ddy = s->lines[e].layers[it->index].oy - ll->oy;
                }
                while (e < y1) {
                    const struct SceneLineLayer *n = &s->lines[e].layers[it->index];
                    const struct SceneLineLayer *p = &s->lines[e - 1].layers[it->index];
                    if (n->dx != ll->dx || n->dy != ll->dy || n->ox - p->ox != ddx || n->oy - p->oy != ddy)
                        break;
                    e++;
                }
                /* texel at pixel x of line y: (o + d * x) / 256, sampled at
                 * the pixel centre X = x + 0.5, Y = y + 0.5; + 1/512 keeps
                 * exact texel edges on the GBA's side of the floor */
                m.a = ll->dx / 256.0f;
                m.b = ddx / 256.0f;
                m.c = (ll->ox - ll->dx * 0.5f - ddx * (y + 0.5f)) / 256.0f + 1.0f / 512;
                m.d = ll->dy / 256.0f;
                m.e = ddy / 256.0f;
                m.f = (ll->oy - ll->dy * 0.5f - ddy * (y + 0.5f)) / 256.0f + 1.0f / 512;
                Quad((float)x0, (float)y, (float)x1, (float)e, it->z, &m);
            } else {
                while (e < y1 && s->lines[e].layers[it->index].sx == ll->sx &&
                       s->lines[e].layers[it->index].sy == ll->sy)
                    e++;
                if (gNoSkip)
                    TiledRect(l, it->index, x0, x1, y, e, it->z, ll->sx, ll->sy);
                else
                    TiledQuads(s, it->index, y, e, x0, x1, it->z, ll->sx, ll->sy);
            }
            y = e;
        }
    } else {
        const struct SceneSprite *sp = &s->sprites[it->index];
        int bx0 = sp->x, by0 = sp->y, bx1 = sp->x + sp->boxW, by1 = sp->y + sp->boxH;
        TexSize(&m, 64, 64);
        if (sp->affine) {
            float cx = sp->x + sp->boxW / 2, cy = sp->y + sp->boxH / 2;
            int j = gAffSlotOf[it->index];
            m.a = sp->m[0] / 256.0f;
            m.b = sp->m[1] / 256.0f;
            m.c = -(m.a * (cx + 0.5f) + m.b * (cy + 0.5f)) + sp->w / 2 + 1.0f / 512;
            m.d = sp->m[2] / 256.0f;
            m.e = sp->m[3] / 256.0f;
            m.f = -(m.d * (cx + 0.5f) + m.e * (cy + 0.5f)) + sp->h / 2 + 1.0f / 512;
            if (j >= 0) {
                /* the box where the graphic (plus a margin) maps, in its
                 * affine slot of the atlas */
                float px[12], py[12];
                int n;
                if (bx0 < x0) bx0 = x0;
                if (bx1 > x1) bx1 = x1;
                if (by0 < y0) by0 = y0;
                if (by1 > y1) by1 = y1;
                if (bx0 >= bx1 || by0 >= by1)
                    return;
                px[0] = bx0; py[0] = by0; px[1] = bx1; py[1] = by0;
                px[2] = bx1; py[2] = by1; px[3] = bx0; py[3] = by1;
                n = ClipPoly(px, py, 4, m.a, m.b, m.c + AFF_MARGIN);
                n = ClipPoly(px, py, n, -m.a, -m.b, sp->w + AFF_MARGIN - m.c);
                n = ClipPoly(px, py, n, m.d, m.e, m.f + AFF_MARGIN);
                n = ClipPoly(px, py, n, -m.d, -m.e, sp->h + AFF_MARGIN - m.f);
                m.c += (float)AffX(j);
                m.f += (float)AffY(j);
                TexSize(&m, ATLAS, ATLAS);
                RowQuads(px, py, n, bx0, by0, bx1, by1, it->z, &m);     /* (not past the box and the lines) */
                return;
            }
        } else {
            /* slot it->index of the sprite atlas */
            TexSize(&m, ATLAS, ATLAS);
            if (sp->hflip) { m.a = -1; m.c = (float)(sp->w + sp->x); }
            else { m.a = 1; m.c = (float)-sp->x; }
            if (sp->vflip) { m.e = -1; m.f = (float)(sp->h + sp->y); }
            else { m.e = 1; m.f = (float)-sp->y; }
            m.c += (float)((it->index & 15) * 64);
            m.f += (float)((it->index >> 4) * 64);
        }
        if (bx0 < x0) bx0 = x0;
        if (bx1 > x1) bx1 = x1;
        if (by0 < y0) by0 = y0;
        if (by1 > y1) by1 = y1;
        Quad((float)bx0, (float)by0, (float)bx1, (float)by1, it->z, &m);
    }
}
