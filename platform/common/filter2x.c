/* Pixel-art enlargers (filter2x.h): Scale2x (AdvMAME2x), xBR (2xBR,
 * level 2) and MMPX. All look at a pixel's neighbourhood and decide per output
 * pixel of its 2x2 block; the picture's edges repeat their outer pixels.
 *
 * Scale2x: a corner of the block takes the colour of the two neighbours
 * it touches when they are the same and the other two differ - stairs of
 * a diagonal line become a straight edge, nothing is blended.
 *
 * xBR (the algorithm is by Hyllian): per corner of the block, an edge
 * running across the corner is found by comparing colour distances (YUV,
 * luma weighted) along the two diagonals of the pixels around it; the
 * corner then blends towards the
 * colour on the other side of the edge, shallow and steep edges also
 * reach into the neighbouring output pixel (the "level 2" rules). The
 * edge rule for the bottom-right corner is written once; the other
 * corners are its mirror images (the rule is symmetric about its
 * diagonal, so mirroring and rotating give the same). Every distance the
 * edge test takes is between diagonal neighbours, so the distances along
 * both diagonals are computed once per pixel first (two maps), not
 * twenty times per pixel in the test.
 *
 * MMPX (Morgan McGuire, Mara Gagiu: "MMPX Style-Preserving Pixel Art
 * Magnification", JCGT 2021): only colours of the picture, no blending -
 * rules on exact colour equality (1:1 and 2:1 slopes, line intersections,
 * triangle tips; brightness decides which side of a 1:1 slope wins). Its
 * rules below are those of the authors' reference code:
 *
 *     Copyright 2020 Morgan McGuire & Mara Gagiu.
 *     Available under the MIT license.
 *     https://casual-effects.com/research/McGuire2021PixelArt/index.html
 *
 *     Permission is hereby granted, free of charge, to any person obtaining
 *     a copy of this software and associated documentation files (the
 *     "Software"), to deal in the Software without restriction, including
 *     without limitation the rights to use, copy, modify, merge, publish,
 *     distribute, sublicense, and/or sell copies of the Software, and to
 *     permit persons to whom the Software is furnished to do so, subject to
 *     the following conditions:
 *
 *     The above copyright notice and this permission notice shall be
 *     included in all copies or substantial portions of the Software.
 *
 *     THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 *     EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *     MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 *     IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 *     CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 *     TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 *     SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Laid out for the 3DS's ARM11: the rows a band reads are copied padded
 * into working memory, one pixel per 32-bit word, so that one pointer
 * reaches three rows up and down with an immediate offset (LDR: 4095 bytes,
 * LDRH only 255); the 2x2 block of a 3DS texture goes out in two word
 * stores. xBR keeps each pixel's YUV as two words for USAD8: a distance in
 * two instructions. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "filter2x.h"
#include "options.h"

#define MAX_W 240                   /* (an xBR map row two up stays within an immediate offset) */
#define PAD 3                       /* pixels repeated at each side of a padded row (MMPX reads 3 away) */
#define PW (MAX_W + 2 * PAD)
#define BAND 4                      /* source rows per band (xBR: the fewer, the smaller a strip's rows) */
#define XBR_STRIP 64                /* xBR: columns done at a time, each strip all the way down (a multiple
                                     * of 4; 64 x BAND 4 misses the data cache least) */
#define SW (XBR_STRIP + 2 * PAD + 2) /* xBR: a strip's working row: its columns, 3 around and 2 more for
                                       * the .S rows that round their columns up to whole groups of 3 */
#define XBR_STRIPS ((MAX_W + XBR_STRIP - 1) / XBR_STRIP)
#define ROWS (BAND + 2 * PAD)       /* padded rows a band reads: row r is source row yb - PAD + r */
#define MAP_ROWS (BAND + 3)         /* xBR maps: row m pairs padded rows m + 1 and m + 2 */

/* xBR: the pixel, then Y Y Y U and Y Y Y V (bytes from the lowest): the
 * sums of absolute byte differences of both pairs give 6|dY| + |dU| + |dV| */
struct Px {
    uint32_t c, ya, yb;
};
/* xBR: the distances from a pixel to the one below-right (bs) and
 * below-left (sl); at most 6 x 255 + 2 x 255 = 2040, so 16 bits (half the
 * memory traffic of words: the 3DS spends more on that than on the work) */
struct Mp {
    uint16_t bs, sl;
};
/* xBR: the edge test of a corner sums five distances along each diagonal
 * direction, always a plus-shaped group of one map around the middle of a
 * pixel pair: 4 x the map there + the four next to it. Done once per place
 * (pb of bs, ps of sl), the test is two loads instead of ten. At most 8 x
 * 2040 = 16320: the pair is one word, both sums one word addition. */
struct Pl {
    uint16_t pb, ps;
};

typedef uint32_t __attribute__((may_alias, aligned(4))) Word;

static uint32_t *sYuv;              /* RGB565 -> Y << 16 | U << 8 | V, 8 bits each */
/* xBR: a strip's padded rows and maps (column x of the strip at x + PAD).
 * Each strip is done all the way down before the next (Filter2x_Rows), so
 * its ~13 KB stay in the data cache from band to band; rows of the whole
 * width would not. */
struct XStrip {
    struct Px px[ROWS * SW];
    struct Mp mp[MAP_ROWS * SW];
    struct Pl pl[MAP_ROWS * SW];    /* rows 1 .. band rows + 1 of the maps, columns -1 .. strip */
};
/* per part (thread): the band's padded rows (Scale2x and MMPX: pix; xBR:
 * per strip). Bands follow each other: the rows they share move up. */
static struct Work {
    uint32_t pix[ROWS * PW];
    struct XStrip xs[XBR_STRIPS];
    int tex;                        /* 3DS: the output is laid out for the .S rows (Tex3dsLayout) */
    /* 3DS: the column layout Tex3dsLayout found right last (ox, w and its
     * first and last entries): not checked column by column again */
    const uint32_t *texOx;
    int texW;
    uint32_t texOxFirst, texOxLast;
} *sWork[FILTER2X_PARTS];

#ifdef __3DS__
/* By hand for the ARM11 (3ds/{mmpx,scale2x,xbr}_arm.S); the C below is the
 * reference, the output the same.
 * Mmpx3dsRow, Scale2x3dsRow, Xbr3dsRow: one row into the 3DS texture,
 * groups of four pixels, their blocks at texels 0, 4, 16, 20 of each 64
 * from out (8-byte aligned); p, q: the row's first pixel in the padded rows
 * and in the plus sums.
 * XbrPad3ds, XbrMap3ds, XbrPlus3ds: the bulk of PadRow (n pixels), MapRow
 * and PlusRow (3 n3 places). */
void Mmpx3dsRow(const uint32_t *p, uint16_t *out, int groups);
void Scale2x3dsRow(const uint32_t *p, uint16_t *out, int groups);
void Xbr3dsRow(const struct Px *p, const struct Pl *q, uint16_t *out, int groups);
void XbrPad3ds(struct Px *d, const uint16_t *s, int n, const uint32_t *yuv);
void XbrMap3ds(struct Mp *o, const struct Px *a, int n3);
void XbrPlus3ds(struct Pl *o, const struct Mp *c, int n3);
_Static_assert(PW * 4 == 984 && SW * sizeof(struct Px) == 864 && SW * sizeof(struct Pl) == 288
               && sizeof(struct Mp) == 4 && offsetof(struct XStrip, pl) - offsetof(struct XStrip, mp) == 2016
               && offsetof(struct Mp, sl) == 2 && offsetof(struct Pl, ps) == 2 && XBR_STRIP % 4 == 0,
               "the layout the .S files assume");
#endif

void Filter2x_Prepare(int filter)
{
    unsigned c;
    int i;

    for (i = 0; i < FILTER2X_PARTS; i++)
        if (!sWork[i])
            sWork[i] = calloc(1, sizeof(struct Work));
    if (filter != FILTER_XBR || sYuv || !(sYuv = malloc(65536 * sizeof(*sYuv))))
        return;
    for (c = 0; c < 65536; c++) {
        int r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31, y, u, v;
        r = r << 3 | r >> 2;
        g = g << 2 | g >> 4;
        b = b << 3 | b >> 2;
        y = (299 * r + 587 * g + 114 * b) / 1000;
        u = 128 + (-169 * r - 331 * g + 500 * b) / 1000;
        v = 128 + (500 * r - 419 * g - 81 * b) / 1000;
        sYuv[c] = (uint32_t)y << 16 | (uint32_t)u << 8 | (uint32_t)v;
    }
}

/* Colour distance: luma counts most (as xBR's own weights, 48:7:6). */
#if defined(__arm__) && !defined(__thumb__) && defined(__ARM_ARCH) && __ARM_ARCH >= 6
static inline uint32_t Dist(const struct Px *a, const struct Px *b)
{
    uint32_t r;
    __asm__("usad8 %0, %1, %2\n\tusada8 %0, %3, %4, %0" : "=&r"(r) : "r"(a->ya), "r"(b->ya), "r"(a->yb), "r"(b->yb));
    return r;
}
#else
static inline uint32_t Sad4(uint32_t a, uint32_t b)
{
    uint32_t s = 0;
    int i;
    for (i = 0; i < 32; i += 8) {
        int d = (int)(a >> i & 255) - (int)(b >> i & 255);
        s += (uint32_t)(d < 0 ? -d : d);
    }
    return s;
}

static inline uint32_t Dist(const struct Px *a, const struct Px *b)
{
    return Sad4(a->ya, b->ya) + Sad4(a->yb, b->yb);
}
#endif

#define EQ_LIMIT 64         /* "about the same colour" below this distance */

/* a with w/32 of b, per RGB565 channel (spread out so that the channels
 * have room to multiply: green in the high half) */
static inline uint32_t Mix(uint32_t a, uint32_t b, int w)
{
    uint32_t x = (a | a << 16) & 0x07E0F81Fu, y = (b | b << 16) & 0x07E0F81Fu;
    uint32_t m = ((x * (uint32_t)(32 - w) + y * (uint32_t)w) >> 5) & 0x07E0F81Fu;
    return (m | m >> 16) & 0xFFFF;
}

/* The 2x2 block of output pixels at o: a 3DS texture's four texels in a
 * row (blk: word aligned), else as the layout says. */
static inline __attribute__((always_inline)) void Put(uint16_t *restrict o, int blk, int d1, int d2, int d3,
                                                      uint32_t j, uint32_t k, uint32_t l, uint32_t m)
{
    if (blk) {
        ((Word *)o)[0] = j | k << 16;
        ((Word *)o)[1] = l | m << 16;
    } else {
        o[0] = (uint16_t)j;
        o[d1] = (uint16_t)k;
        o[d2] = (uint16_t)l;
        o[d3] = (uint16_t)m;
    }
}

/* The corner of the block towards (sx, sy) (+1: right/down) of the pixel
 * at p (in the padded rows; m the same place in the maps). In the names
 * of the bottom-right rule: E the pixel, F right, H below, I diagonal, D
 * left, B above, G below-left, C above-right, F4 and I4 two to the right,
 * H5 and I5 two down. e[] is the block: 0 top-left, 1 top-right, 2
 * bottom-left, 3 bottom-right. q: the plus sums at the place of m. */
static inline __attribute__((always_inline)) void XbrCorner(const struct Px *restrict p, const struct Mp *restrict m,
                                                            const struct Pl *restrict q, int sx, int sy, uint32_t *e)
{
/* the pixel (dx, dy) of the rule */
#define P(dx, dy) p[sy * (dy) * SW + sx * (dx)]
#define N(dx, dy) P(dx, dy).c
/* the distance between pixels (ax, ay) and (bx, by) of the rule */
#define DF(ax, ay, bx, by) Dist(&P(ax, ay), &P(bx, by))
/* the same between diagonal neighbours: where they really lie, the map
 * of that diagonal at the upper one */
#define D(ax, ay, bx, by)                                                                          \
    ((sx * ((bx) - (ax))) * (sy * ((by) - (ay))) > 0                                               \
         ? m[(sy * (ay) < sy * (by) ? sy * (ay) : sy * (by)) * SW                                  \
             + (sx * (ax) < sx * (bx) ? sx * (ax) : sx * (bx))].bs                                 \
         : sy * (ay) < sy * (by) ? m[sy * (ay) * SW + sx * (ax)].sl : m[sy * (by) * SW + sx * (bx)].sl)
    uint32_t pe = N(0, 0), pf = N(1, 0), ph = N(0, 1), px;
    int n3 = (sy > 0 ? 2 : 0) + (sx > 0 ? 1 : 0);       /* the corner */
    int n2 = (sy > 0 ? 2 : 0) + (sx > 0 ? 0 : 1);       /* beside it */
    int n1 = (sy > 0 ? 0 : 2) + (sx > 0 ? 1 : 0);       /* above/below it */
    uint32_t de, di, ec, eg, hd, fb, ei;

    if (pe == ph || pe == pf)
        return;
    /* an edge across the corner: F-H much alike compared with E-I. de = ec
     * + eg + D(1, 1, 0, 2) + D(1, 1, 2, 0) + 4 * D(0, 1, 1, 0): the plus
     * group of the F-H diagonal's map around the middle of F-H; di = hd +
     * D(0, 1, 1, 2) + D(1, 0, 2, 1) + fb + 4 * ei: that of the E-I map
     * around the middle of E-I - the same middle (sx / 2, sy / 2). A map
     * entry is at the upper pixel of its pair: the middle of a bs pair is
     * half a pixel right and down of it, of an sl pair half left and down. */
    {
        int iy = (sy - 1) / 2, ixs = (sx + 1) / 2, ixb = (sx - 1) / 2;
        uint32_t ps = q[iy * SW + ixs].ps, pb = q[iy * SW + ixb].pb;
        de = sx * sy > 0 ? ps : pb;
        di = sx * sy > 0 ? pb : ps;
    }
    if (de > di)
        return;
    ec = D(0, 0, 1, -1), eg = D(0, 0, -1, 1), hd = D(0, 1, -1, 0), fb = D(1, 0, 0, -1), ei = D(0, 0, 1, 1);
    px = DF(0, 0, 1, 0) <= DF(0, 0, 0, 1) ? pf : ph;
    if (de < di && ((fb >= EQ_LIMIT && hd >= EQ_LIMIT)
                    || (ei < EQ_LIMIT && D(1, 0, 2, 1) >= EQ_LIMIT && D(0, 1, 1, 2) >= EQ_LIMIT)
                    || eg < EQ_LIMIT || ec < EQ_LIMIT)) {
        uint32_t pg = N(-1, 1), pc = N(1, -1);
        uint32_t ke = DF(1, 0, -1, 1), ki = DF(0, 1, 1, -1);
        int shallow = 2 * ke <= ki && pe != pg && N(-1, 0) != pg;   /* runs towards G: into the pixel beside */
        int steep = ke >= 2 * ki && pe != pc && N(0, -1) != pc;     /* runs towards C: into the one above/below */
        if (shallow && steep) {
            e[n3] = Mix(e[n3], px, 28);
            e[n2] = Mix(e[n2], px, 8);
            e[n1] = e[n2];
        } else if (shallow) {
            e[n3] = Mix(e[n3], px, 24);
            e[n2] = Mix(e[n2], px, 8);
        } else if (steep) {
            e[n3] = Mix(e[n3], px, 24);
            e[n1] = Mix(e[n1], px, 8);
        } else {
            e[n3] = Mix(e[n3], px, 16);
        }
    } else {
        e[n3] = Mix(e[n3], px, 16);
    }
#undef P
#undef N
#undef DF
#undef D
}

/* Padded row r from source row sy (clamped), its columns ka - PAD .. kb +
 * PAD - 1 (0 <= ka < kb <= w; Scale2x and MMPX: pix - only around the
 * blocks to enlarge, as xBR's PadRowX: a frame with few changed padded the
 * whole width of every row). */
static void PadRow(struct Work *wk, int r, const uint16_t *src, int stride, int w, int h, int sy, int ka, int kb)
{
    const uint16_t *s = src + (sy < 0 ? 0 : sy >= h ? h - 1 : sy) * stride;
    uint32_t *restrict d = wk->pix + r * PW + PAD;
    int x = ka - PAD, e = kb + PAD, b = e < w ? e : w;

    for (; x < 0; x++)
        d[x] = s[0];
    for (; x + 4 <= b; x += 4) {    /* the loads ahead of the stores (ARM11: a load's result 3 cycles on) */
        uint32_t p0 = s[x], p1 = s[x + 1], p2 = s[x + 2], p3 = s[x + 3];
        d[x] = p0;
        d[x + 1] = p1;
        d[x + 2] = p2;
        d[x + 3] = p3;
    }
    for (; x < e; x++)
        d[x] = s[x < w ? x : w - 1];
}

/* xBR: a padded place of colour c */
static inline void PadPx(struct Px *d, uint32_t c)
{
    uint32_t t = sYuv[c], y = (t >> 16) * 0x010101u;

    d->c = c;
    d->ya = y | (t >> 8 & 255) << 24;
    d->yb = y | (t & 255) << 24;
}

/* xBR: padded row r of the strip from column x0, its columns k - PAD .. k +
 * n + PAD - 1, from source row sy (clamped). */
static void PadRowX(struct XStrip *xs, int r, const uint16_t *src, int stride, int w, int h, int sy, int x0, int k,
                    int n)
{
    const uint16_t *s = src + (sy < 0 ? 0 : sy >= h ? h - 1 : sy) * stride;
    struct Px *restrict d = xs->px + r * SW + PAD + k;
    int a, b, x;

    x0 += k;
    a = x0 >= PAD ? -PAD : -x0;     /* columns in the picture */
    b = x0 + n + PAD <= w ? n + PAD : w - x0;

    for (x = -PAD; x < a; x++)
        PadPx(d + x, s[0]);
#ifdef __3DS__
    XbrPad3ds(d + a, s + x0 + a, b - a, sYuv);
#else
    for (x = a; x < b; x++)
        PadPx(d + x, s[x0 + x]);
#endif
    for (x = b; x < n + PAD; x++)
        PadPx(d + x, s[w - 1]);
}

/* xBR's maps of row m (padded rows m + 1 and m + 2) of a strip, its
 * columns k - 2 .. k + n + 1 (the .S: up to 2 more). */
static void MapRow(struct XStrip *xs, int m, int k, int n)
{
    const struct Px *restrict a = xs->px + (m + 1) * SW + PAD + k;
    struct Mp *restrict o = xs->mp + m * SW + PAD + k;
#ifdef __3DS__
    XbrMap3ds(o - 2, a - 2, (n + 6) / 3);
#else
    const struct Px *restrict b = a + SW;
    int x;

    for (x = -2; x < n + 2; x++) {
        o[x].bs = Dist(&a[x], &b[x + 1]);
        o[x].sl = Dist(&a[x], &b[x - 1]);
    }
#endif
}

/* xBR's plus sums of map row m of a strip (rows m - 1 .. m + 1 done), its
 * columns k - 1 .. k + n (the .S: up to 2 more). */
static void PlusRow(struct XStrip *xs, int m, int k, int n)
{
    const struct Mp *restrict c = xs->mp + m * SW + PAD + k;
    struct Pl *restrict o = xs->pl + m * SW + PAD + k;
#ifdef __3DS__
    XbrPlus3ds(o - 1, c - 1, (n + 4) / 3);
#else
    /* the row's three entries slide along in registers */
    uint32_t b0 = c[-2].bs, s0 = c[-2].sl, b1 = c[-1].bs, s1 = c[-1].sl;
    int x;

    for (x = -1; x < n + 1; x++) {
        uint32_t b2 = c[x + 1].bs, s2 = c[x + 1].sl;
        o[x].pb = c[x - SW].bs + c[x + SW].bs + b0 + b2 + 4 * b1;
        o[x].ps = c[x - SW].sl + c[x + SW].sl + s0 + s2 + 4 * s1;
        b0 = b1, b1 = b2, s0 = s1, s1 = s2;
    }
#endif
}

/* How a band follows the part's band before (of pnb rows): not at all, right
 * below it, right above it. */
enum { FRESH, BELOW, ABOVE };

/* What a band still has to fill: padded rows r .. rEnd - 1 (pix or px),
 * xBR's maps m .. mEnd - 1 and plus sums p .. nb + 1. */
struct Fill {
    int r, rEnd, m, mEnd, p, nb;
    int ka, kb;                     /* the strip's columns ka .. kb - 1 to enlarge (and those around) */
};

/* The rows of the band of source rows yb .. yb + nb - 1: a band that does
 * not follow the one before needs them all; one that does moves the rows
 * the two share and needs the rest. FillRows fills them a row at a time as
 * the band's rows are enlarged: what was just filled is still in the data
 * cache then. */
static void LoadRows(struct Work *wk, struct XStrip *xs, int xbr, int yb, int nb, int how, int pnb,
                     struct Fill *f)
{
    int r = xbr, m = 0;     /* xBR: not the first and last padded rows (its maps start a row down) */
    int rEnd = nb + 2 * PAD - xbr, mEnd = nb + 3;

    (void)yb;
    if (how == BELOW) {
        /* the band before ended at yb: its last rows are this one's first
         * (xBR: padded rows 1-4, row 0 is never read - MapRow reads rows 1
         * .. nb + 4, the corners rows 2 .. nb + 3; maps 0-2). With bands of
         * BAND rows the rows moved and their places are apart: memcpy. */
        r = 2 * PAD - xbr;
        if (xbr) {
            size_t pn = (size_t)(2 * PAD - 2) * SW * sizeof(struct Px), mn;
            m = MAP_ROWS - BAND;
            mn = (size_t)m * SW * sizeof(struct Mp);
            if (pnb >= 2 * PAD - 2)
                memcpy(xs->px + SW, xs->px + (pnb + 1) * SW, pn);
            else
                memmove(xs->px + SW, xs->px + (pnb + 1) * SW, pn);
            if (pnb >= m)
                memcpy(xs->mp, xs->mp + pnb * SW, mn);
            else
                memmove(xs->mp, xs->mp + pnb * SW, mn);
        } else {
            memmove(wk->pix, wk->pix + pnb * PW, (size_t)r * PW * sizeof(uint32_t));
        }
    } else if (how == ABOVE) {
        /* the band before starts at yb + nb: its first rows are this one's
         * last (xBR: its padded rows 1-4 - row 0 it has not, and this one
         * reads up to row nb + 4 only - and maps 0-2); apart with nb = BAND */
        if (xbr) {
            size_t pn = (size_t)(2 * PAD - 2) * SW * sizeof(struct Px), mn;
            mn = (size_t)(MAP_ROWS - BAND) * SW * sizeof(struct Mp);
            if (nb >= 2 * PAD - 2)
                memcpy(xs->px + (nb + 1) * SW, xs->px + SW, pn);
            else
                memmove(xs->px + (nb + 1) * SW, xs->px + SW, pn);
            rEnd = nb + 1;
            if (nb >= MAP_ROWS - BAND)
                memcpy(xs->mp + nb * SW, xs->mp, mn);
            else
                memmove(xs->mp + nb * SW, xs->mp, mn);
            mEnd = nb;
        } else {
            memmove(wk->pix + nb * PW, wk->pix, (size_t)2 * PAD * PW * sizeof(uint32_t));
            rEnd = nb;
        }
    }
    f->r = r;
    f->rEnd = rEnd;
    f->m = m;
    f->mEnd = xbr ? mEnd : m;
    f->p = 1;
    f->nb = xbr ? nb : -1;
}

/* What the band's rows 0 .. i1 - 1 read (xBR: of the strip of columns x0 ..
 * x1 - 1): padded rows up to i1 + 2 PAD - 1 (xBR: one less) and 3 columns
 * around, xBR's maps up to i1 + 2 and 2 columns around, sums up to i1 + 1
 * and a column around. */
static void FillRows(struct Work *wk, struct XStrip *xs, int xbr, const uint16_t *src, int stride, int w, int h,
                     int yb, int i1, int x0, int x1, struct Fill *f)
{
    int rTo = i1 + 2 * PAD - xbr, mTo = i1 + 3, pTo = i1 + 2, k = f->ka, n = f->kb - f->ka;

    (void)x1;
    for (; f->r < rTo && f->r < f->rEnd; f->r++) {
        if (xbr)
            PadRowX(xs, f->r, src, stride, w, h, yb - PAD + f->r, x0, k, n);
        else
            PadRow(wk, f->r, src, stride, w, h, yb - PAD + f->r, k, k + n);
    }
    for (; f->m < mTo && f->m < f->mEnd; f->m++)
        MapRow(xs, f->m, k, n);
    for (; f->p < pTo && f->p < f->nb + 2; f->p++)
        PlusRow(xs, f->p, k, n);
}

/* xBR, a band that follows the one before (how BELOW or ABOVE): the rows the
 * two share hold the strip's columns ha .. hb - 1 (and those around); the
 * band's columns ka .. kb - 1 beyond them are filled in those rows. */
static void ExtendRows(struct XStrip *xs, const uint16_t *src, int stride, int w, int h, int yb, int nb, int how,
                       int x0, int ha, int hb, int ka, int kb)
{
    int side, r0, r1, m0, m1, r, m;

    if (how == BELOW) {
        r0 = 1, r1 = 2 * PAD - 1, m0 = 0, m1 = MAP_ROWS - BAND;
    } else {
        r0 = nb + 1, r1 = nb + 2 * PAD, m0 = nb, m1 = nb + MAP_ROWS - BAND;
    }
    for (side = 0; side < 2; side++) {
        int a = side ? (ka > hb ? ka : hb) : ka, b = side ? kb : (kb < ha ? kb : ha);
        if (a >= b)
            continue;
        for (r = r0; r < r1; r++)
            PadRowX(xs, r, src, stride, w, h, yb - PAD + r, x0, a, b - a);
        for (m = m0; m < m1; m++)
            MapRow(xs, m, a, b - a);
    }
}

/* Scale2x and MMPX, the same: the shared padded rows (pix) hold columns ha
 * - PAD .. hb + PAD - 1; the band's columns ka .. kb - 1 beyond them (and
 * PAD around) are filled in those rows. */
static void ExtendPix(struct Work *wk, const uint16_t *src, int stride, int w, int h, int yb, int nb, int how,
                      int ha, int hb, int ka, int kb)
{
    int side, r0 = how == BELOW ? 0 : nb, r;

    for (side = 0; side < 2; side++) {
        int a = side ? (ka > hb ? ka : hb) : ka, b = side ? kb : (kb < ha ? kb : ha);
        if (a >= b)
            continue;
        for (r = r0; r < r0 + 2 * PAD; r++)
            PadRow(wk, r, src, stride, w, h, yb - PAD + r, a, b);
    }
}

/* xBR, rows yb + i0 .. yb + i1 - 1 of the band from yb, columns xa .. xb - 1
 * of the strip from column x0. */
static inline __attribute__((always_inline)) void XbrBandAs(struct XStrip *xs, int x0, int xa, int xb, int yb,
        int i0, int i1, const struct Filter2xOut *out, int blk)
{
    const uint32_t *restrict ox = out->ox;
    int d1 = out->d1, d2 = out->d2, d3 = out->d3, x, y;

    for (y = yb + i0; y < yb + i1; y++) {
        const struct Px *restrict p = xs->px + (y - yb + PAD) * SW + PAD + (xa - x0);
        const struct Mp *restrict m = xs->mp + (y - yb + 2) * SW + PAD + (xa - x0);
        const struct Pl *restrict q = xs->pl + (y - yb + 2) * SW + PAD + (xa - x0);
        uint16_t *row = out->base + out->oy[y];
        for (x = xa; x < xb; x++, p++, m++, q++) {
            uint32_t e[4];
            e[0] = e[1] = e[2] = e[3] = p->c;
            XbrCorner(p, m, q, 1, 1, e);
            XbrCorner(p, m, q, 1, -1, e);
            XbrCorner(p, m, q, -1, -1, e);
            XbrCorner(p, m, q, -1, 1, e);
            Put(row + ox[x], blk, d1, d2, d3, e[0], e[1], e[2], e[3]);
        }
    }
}

#ifdef __3DS__
/* The rows yb .. yb + nb - 1 of out laid out as Mmpx3dsRow and Xbr3dsRow
 * write them. */
static int Tex3dsLayout(struct Work *wk, const struct Filter2xOut *out, int w, int yb, int nb)
{
    static const uint8_t kx[4] = { 0, 4, 16, 20 };
    int i;

    if (w % 4 || out->d1 != 1 || out->d2 != 2 || out->d3 != 3 || ((uintptr_t)out->base & 7) || out->ox[0] % 4)
        return 0;
    /* the columns: once per layout (every piece checked all of them) */
    if (wk->texOx != out->ox || wk->texW != w || wk->texOxFirst != out->ox[0] || wk->texOxLast != out->ox[w - 1]) {
        wk->texOx = NULL;
        for (i = 0; i < w; i++)
            if (out->ox[i] != out->ox[0] + (uint32_t)(i / 4) * 64 + kx[i & 3])
                return 0;
        wk->texOx = out->ox;
        wk->texW = w;
        wk->texOxFirst = out->ox[0];
        wk->texOxLast = out->ox[w - 1];
    }
    for (i = yb; i < yb + nb; i++)
        if (out->oy[i] % 4)
            return 0;
    return 1;
}
#endif

/* blk constant in each copy: the 3DS texture's block stores, or any layout */
static void XbrBand(struct Work *wk, struct XStrip *xs, int x0, int xa, int xb, int yb, int i0, int i1,
                    const struct Filter2xOut *out)
{
#ifdef __3DS__
    if (wk->tex) {      /* (xa, xb multiples of 4: Tex3dsLayout wants w so, the strips and blocks are) */
        int y;
        for (y = yb + i0; y < yb + i1; y++)
            Xbr3dsRow(xs->px + (y - yb + PAD) * SW + PAD + (xa - x0), xs->pl + (y - yb + 2) * SW + PAD + (xa - x0),
                      out->base + out->oy[y] + out->ox[xa], (xb - xa) / 4);
        return;
    }
#else
    (void)wk;
#endif
    if (out->d1 == 1 && out->d2 == 2 && out->d3 == 3)
        XbrBandAs(xs, x0, xa, xb, yb, i0, i1, out, 1);
    else
        XbrBandAs(xs, x0, xa, xb, yb, i0, i1, out, 0);
}

/* MMPX's brightness: only compared (the sum of the 8-bit channels). */
static inline uint32_t Luma(uint32_t c)
{
    uint32_t r = c >> 11, g = c >> 5 & 63, b = c & 31;
    return (r << 3 | r >> 2) + (g << 2 | g >> 4) + (b << 3 | b >> 2);
}

#define ALL_EQ2(b, a0, a1) ((b) == (a0) && (b) == (a1))
#define ALL_EQ3(b, a0, a1, a2) ((b) == (a0) && (b) == (a1) && (b) == (a2))
#define ALL_EQ4(b, a0, a1, a2, a3) ((b) == (a0) && (b) == (a1) && (b) == (a2) && (b) == (a3))
#define ANY_EQ3(b, a0, a1, a2) ((b) == (a0) || (b) == (a1) || (b) == (a2))
#define NONE_EQ2(b, a0, a1) ((b) != (a0) && (b) != (a1))
#define NONE_EQ4(b, a0, a1, a2, a3) ((b) != (a0) && (b) != (a1) && (b) != (a2) && (b) != (a3))

/* MMPX, rows yb + i0 .. yb + i1 - 1 of the band from yb. The rules and
 * names are the reference code's: E the pixel, A B C the row above, D F
 * beside, G H I below, P Q R S two up, left, right, down; J K L M the
 * output block. The brightness tests come
 * after the equality tests next to them (the same result: no side
 * effects), so that brightness is worked out only where a rule gets that
 * far. */
static inline __attribute__((always_inline)) void MmpxBandAs(struct Work *wk, int xa, int xb, int yb, int i0,
        int i1, const struct Filter2xOut *out, int blk)
{
    const uint32_t *restrict ox = out->ox;
    int d1 = out->d1, d2 = out->d2, d3 = out->d3, x, y;

    for (y = yb + i0; y < yb + i1; y++) {
        const uint32_t *restrict p = wk->pix + (y - yb + PAD) * PW + PAD + xa;
        uint16_t *row = out->base + out->oy[y];
        for (x = xa; x < xb; x++, p++) {
#define S(dx, dy) p[(dy) * PW + (dx)]
            uint32_t A = S(-1, -1), B = S(0, -1), C = S(1, -1);
            uint32_t D = S(-1, 0), E = S(0, 0), F = S(1, 0);
            uint32_t G = S(-1, 1), H = S(0, 1), I = S(1, 1);
            uint32_t J = E, K = E, L = E, M = E;

            /* E == B == D == F == H: no rule below applies (each needs one
             * of them to differ from E or from another of them) */
            if (B != E || D != E || F != E || H != E) {
                uint32_t P = S(0, -2), Q = S(-2, 0), R = S(2, 0), Sd = S(0, 2);

                /* 1:1 slopes */
                if ((D == B && D != H && D != F) && ANY_EQ3(E, A, C, G) && (E == A || Luma(E) >= Luma(D))
                    && (A != D || E != P || E != Q || Luma(E) < Luma(D)))
                    J = D;
                if ((B == F && B != D && B != H) && ANY_EQ3(E, A, C, I) && (E == C || Luma(E) >= Luma(B))
                    && (C != B || E != P || E != R || Luma(E) < Luma(B)))
                    K = B;
                if ((H == D && H != F && H != B) && ANY_EQ3(E, A, G, I) && (E == G || Luma(E) >= Luma(H))
                    && (G != H || E != Sd || E != Q || Luma(E) < Luma(H)))
                    L = H;
                if ((F == H && F != B && F != D) && ANY_EQ3(E, C, G, I) && (E == I || Luma(E) >= Luma(F))
                    && (I != H || E != R || E != Sd || Luma(E) < Luma(F)))
                    M = F;

                /* intersections */
                if ((E != F && ALL_EQ4(E, C, I, D, Q) && ALL_EQ2(F, B, H)) && F != S(3, 0))
                    K = M = F;
                if ((E != D && ALL_EQ4(E, A, G, F, R) && ALL_EQ2(D, B, H)) && D != S(-3, 0))
                    J = L = D;
                if ((E != H && ALL_EQ4(E, G, I, B, P) && ALL_EQ2(H, D, F)) && H != S(0, 3))
                    L = M = H;
                if ((E != B && ALL_EQ4(E, A, C, H, Sd) && ALL_EQ2(B, D, F)) && B != S(0, -3))
                    J = K = B;
                if (ALL_EQ4(E, G, H, I, Sd) && NONE_EQ4(E, A, D, C, F) && Luma(B) < Luma(E))
                    J = K = B;
                if (ALL_EQ4(E, A, B, C, P) && NONE_EQ4(E, D, G, I, F) && Luma(H) < Luma(E))
                    L = M = H;
                if (ALL_EQ4(E, A, D, G, Q) && NONE_EQ4(E, B, C, I, H) && Luma(F) < Luma(E))
                    K = M = F;
                if (ALL_EQ4(E, C, F, I, R) && NONE_EQ4(E, B, A, G, H) && Luma(D) < Luma(E))
                    J = L = D;

                /* 2:1 slopes */
                if (H != B) {
                    if (H != A && H != E && H != C) {
                        if (ALL_EQ3(H, G, F, R) && NONE_EQ2(H, D, S(2, -1)))
                            L = M;
                        if (ALL_EQ3(H, I, D, Q) && NONE_EQ2(H, F, S(-2, -1)))
                            M = L;
                    }
                    if (B != I && B != G && B != E) {
                        if (ALL_EQ3(B, A, F, R) && NONE_EQ2(B, D, S(2, 1)))
                            J = K;
                        if (ALL_EQ3(B, C, D, Q) && NONE_EQ2(B, F, S(-2, 1)))
                            K = J;
                    }
                }
                if (F != D) {
                    if (D != I && D != E && D != C) {
                        if (ALL_EQ3(D, A, H, Sd) && NONE_EQ2(D, B, S(1, 2)))
                            J = L;
                        if (ALL_EQ3(D, G, B, P) && NONE_EQ2(D, H, S(1, -2)))
                            L = J;
                    }
                    if (F != E && F != A && F != G) {
                        if (ALL_EQ3(F, C, H, Sd) && NONE_EQ2(F, B, S(-1, 2)))
                            K = M;
                        if (ALL_EQ3(F, I, B, P) && NONE_EQ2(F, H, S(-1, -2)))
                            M = K;
                    }
                }
            }
#undef S
            Put(row + ox[x], blk, d1, d2, d3, J, K, L, M);
        }
    }
}

/* blk constant in each copy: the 3DS texture's block stores, or any layout */
static void MmpxBand(struct Work *wk, int xa, int xb, int yb, int i0, int i1, const struct Filter2xOut *out)
{
#ifdef __3DS__
    if (wk->tex) {
        int y;
        for (y = yb + i0; y < yb + i1; y++)
            Mmpx3dsRow(wk->pix + (y - yb + PAD) * PW + PAD + xa, out->base + out->oy[y] + out->ox[xa],
                       (xb - xa) / 4);
        return;
    }
#endif
    if (out->d1 == 1 && out->d2 == 2 && out->d3 == 3)
        MmpxBandAs(wk, xa, xb, yb, i0, i1, out, 1);
    else
        MmpxBandAs(wk, xa, xb, yb, i0, i1, out, 0);
}

/* Scale2x, rows yb + i0 .. yb + i1 - 1 of the band from yb. */
static inline __attribute__((always_inline)) void Scale2xBandAs(struct Work *wk, int xa, int xb, int yb, int i0,
        int i1, const struct Filter2xOut *out, int blk)
{
    const uint32_t *restrict ox = out->ox;
    int d1 = out->d1, d2 = out->d2, d3 = out->d3, x, y;

    for (y = yb + i0; y < yb + i1; y++) {
        const uint32_t *restrict p = wk->pix + (y - yb + PAD) * PW + PAD + xa;
        uint16_t *row = out->base + out->oy[y];
        for (x = xa; x < xb; x++, p++) {
            uint32_t e = p[0], a = p[-PW], d = p[PW], c = p[-1], b = p[1];
            uint32_t e0 = e, e1 = e, e2 = e, e3 = e;
            if (a != d && c != b) {
                if (c == a)
                    e0 = c;
                if (a == b)
                    e1 = b;
                if (c == d)
                    e2 = c;
                if (d == b)
                    e3 = b;
            }
            Put(row + ox[x], blk, d1, d2, d3, e0, e1, e2, e3);
        }
    }
}

/* blk constant in each copy: the 3DS texture's block stores, or any layout */
static void Scale2xBand(struct Work *wk, int xa, int xb, int yb, int i0, int i1, const struct Filter2xOut *out)
{
#ifdef __3DS__
    if (wk->tex) {
        int y;
        for (y = yb + i0; y < yb + i1; y++)
            Scale2x3dsRow(wk->pix + (y - yb + PAD) * PW + PAD + xa, out->base + out->oy[y] + out->ox[xa],
                          (xb - xa) / 4);
        return;
    }
#endif
    if (out->d1 == 1 && out->d2 == 2 && out->d3 == 3)
        Scale2xBandAs(wk, xa, xb, yb, i0, i1, out, 1);
    else
        Scale2xBandAs(wk, xa, xb, yb, i0, i1, out, 0);
}

/* Per part: the band its working rows hold (of picture sPicture), for the
 * next call to go on from (Filter2x_Begin) - the last band of its last
 * call; held[s]: strip s's rows hold it (not when the strip skipped it:
 * no changed block there). */
static unsigned sPicture;
static struct Last {
    unsigned picture;
    int kind;                       /* 0 Scale2x/MMPX rows, 1 xBR rows */
    const uint16_t *src;
    int stride, w, h, yb, nb;
    uint8_t held[XBR_STRIPS];
    uint8_t ha[XBR_STRIPS], hb[XBR_STRIPS];  /* the held rows' columns of each strip (Fill ka, kb; Scale2x and
                                             * MMPX: strip 0, the whole width) */
} sLast[FILTER2X_PARTS];

void Filter2x_Begin(void)
{
    sPicture = sPicture + 1 ? sPicture + 1 : 1;
}

/* Bit bx: a pixel of block bx of rows a and b differs. */
static uint64_t RowDiff(const uint16_t *a, const uint16_t *b, int w)
{
    uint32_t d[2] = { 0, 0 };
    int x;

    for (x = 0; x + 4 <= w; x += 4) {
        uint32_t a0, a1, b0, b1;
        memcpy(&a0, a + x, 4);
        memcpy(&a1, a + x + 2, 4);
        memcpy(&b0, b + x, 4);
        memcpy(&b1, b + x + 2, 4);
        if ((a0 ^ b0) | (a1 ^ b1))
            d[x >> 7] |= 1u << (x / 4 & 31);
    }
    for (; x < w; x++)
        if (a[x] != b[x])
            d[x >> 7] |= 1u << (x / 4 & 31);
    return d[0] | (uint64_t)d[1] << 32;
}

/* Bit bx: a pixel of block bx of block row by differs (none past the
 * picture's rows). */
static uint64_t BlockDiff(const uint16_t *cur, const uint16_t *prev, int stride, int w, int h, int by)
{
    uint64_t d = 0;
    int y;

    if (by < 0)
        return 0;
    for (y = by * 4; y < by * 4 + 4 && y < h; y++)
        d |= RowDiff(cur + y * stride, prev + y * stride, w);
    return d;
}

void Filter2x_Changed(const uint16_t *cur, const uint16_t *prev, int stride, int w, int h, int y0, int y1,
                      uint64_t *changed)
{
    int nbx = (w + 3) / 4, by;
    uint64_t all = nbx >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << nbx) - 1, d0, d1, d2;

    if (w > MAX_W || w < 1) {
        for (by = y0 / 4; by < y1 / 4; by++)
            changed[by] = all;
        return;
    }
    d1 = BlockDiff(cur, prev, stride, w, h, y0 / 4 - 1);
    d2 = BlockDiff(cur, prev, stride, w, h, y0 / 4);
    for (by = y0 / 4; by < y1 / 4; by++) {
        uint64_t m;
        d0 = d1;
        d1 = d2;
        d2 = BlockDiff(cur, prev, stride, w, h, by + 1);
        m = d0 | d1 | d2;
        changed[by] = (m | m << 1 | m >> 1) & all;
    }
}

/* The blocks of the band from yb (a block row) to enlarge, of columns x0 ..
 * x1 - 1 (x0 a multiple of 4): bit i for the block of columns x0 + 4 i. */
static uint64_t Todo(const struct Filter2xOut *out, int yb, int x0, int x1)
{
    int n = (x1 - x0 + 3) / 4;
    uint64_t all = n >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << n) - 1;

    return out->changed ? out->changed[yb / 4] >> (x0 / 4) & all : all;
}

/* The next run of blocks of bits (not 0) from column x0: columns *xa ..
 * *xb - 1 (at most x1), the run's bits cleared. */
static uint64_t Run(uint64_t bits, int x0, int x1, int *xa, int *xb)
{
    int a = __builtin_ctzll(bits), b;
    uint64_t rest = ~(bits >> a);

    b = rest ? a + __builtin_ctzll(rest) : 64;
    *xa = x0 + 4 * a;
    *xb = x0 + 4 * b < x1 ? x0 + 4 * b : x1;
    return b >= 64 ? 0 : bits & ~(((uint64_t)1 << b) - 1);
}

void Filter2x_Rows(int filter, int part, const uint16_t *src, int stride, int w, int h, int y0, int y1,
                   const struct Filter2xOut *out)
{
    struct Work *wk;
    struct Last *last;
    struct Fill fill;
    int xbr, up, k, n, i, x0, s, strip, pyb, pnb, lyb = 0, lnb = 0;

    if (w > MAX_W || w < 1 || h % 4 || y0 % 4 || y1 % 4 || part < 0 || part >= FILTER2X_PARTS
        || !(wk = sWork[part]) || y1 <= y0)
        return;
    xbr = filter == FILTER_XBR && sYuv;     /* else (no memory for its table) Scale2x */
#ifdef __3DS__
    wk->tex = Tex3dsLayout(wk, out, w, y0, y1 - y0);
#endif
    strip = xbr ? XBR_STRIP : w;
    last = &sLast[part];
    if (!sPicture || last->picture != sPicture || last->kind != xbr || last->src != src || last->stride != stride
        || last->w != w || last->h != h)
        last->nb = 0;                       /* nothing to go on from */
    /* from the bottom up when this call ends where the last band began */
    up = last->nb && y1 == last->yb;
    n = (y1 - y0 + BAND - 1) / BAND;
    /* xBR: in strips of XBR_STRIP columns, each all the way down (its rows
     * stay in the data cache), a band's rows filled before it is done;
     * Scale2x and MMPX: a row, what it reads filled just before. A band
     * (a row of blocks: BAND 4) with no block to enlarge in the strip is
     * left out; the strip's next band then starts afresh. */
    for (x0 = 0, s = 0; x0 < w; x0 += strip, s++) {
        int x1 = x0 + strip < w ? x0 + strip : w;
        struct XStrip *xs = xbr ? &wk->xs[s] : NULL;
        pyb = last->yb;
        pnb = last->held[s] ? last->nb : 0;
        for (k = 0; k < n; k++) {
            /* bands of BAND rows from the side it goes on from, the rest at the far end */
            int yb = up ? y1 - (k + 1) * BAND : y0 + k * BAND, nb = BAND, how, xa, xb;
            uint64_t bits, b;
            if (yb < y0)
                nb -= y0 - yb, yb = y0;
            if (yb + nb > y1)
                nb = y1 - yb;
            lyb = yb;
            lnb = nb;
            if (!(bits = Todo(out, yb, x0, x1))) {
                pnb = 0;
                continue;
            }
            how = !pnb ? FRESH : yb == pyb + pnb ? BELOW : yb + nb == pyb ? ABOVE : FRESH;
            LoadRows(wk, xs, xbr, yb, nb, how, pnb, &fill);
            pyb = yb;
            pnb = nb;
            /* only the columns of the blocks to enlarge, from the first to
             * the last (a frame with few changed: the rows of the whole
             * strip were most of the work); the rows shared with the band
             * before get those of them it did not have */
            fill.ka = 4 * __builtin_ctzll(bits);
            fill.kb = x1 - x0;
            if (4 * (64 - __builtin_clzll(bits)) < fill.kb)
                fill.kb = 4 * (64 - __builtin_clzll(bits));
            if (how != FRESH) {
                if (xbr)
                    ExtendRows(xs, src, stride, w, h, yb, nb, how, x0, last->ha[s], last->hb[s], fill.ka, fill.kb);
                else
                    ExtendPix(wk, src, stride, w, h, yb, nb, how, last->ha[s], last->hb[s], fill.ka, fill.kb);
            }
            last->ha[s] = (uint8_t)fill.ka;
            last->hb[s] = (uint8_t)fill.kb;
            if (xbr) {
                FillRows(wk, xs, xbr, src, stride, w, h, yb, nb, x0, x1, &fill);
                for (b = bits; b;) {
                    b = Run(b, x0, x1, &xa, &xb);
                    XbrBand(wk, xs, x0, xa, xb, yb, 0, nb, out);
                }
                continue;
            }
            for (i = 0; i < nb; i++) {
                FillRows(wk, xs, xbr, src, stride, w, h, yb, i + 1, x0, x1, &fill);
                for (b = bits; b;) {
                    b = Run(b, x0, x1, &xa, &xb);
                    if (filter == FILTER_MMPX)
                        MmpxBand(wk, xa, xb, yb, i, i + 1, out);
                    else
                        Scale2xBand(wk, xa, xb, yb, i, i + 1, out);
                }
            }
        }
        last->held[s] = pnb != 0;
    }
    last->picture = sPicture;
    last->kind = xbr;
    last->src = src;
    last->stride = stride;
    last->w = w;
    last->h = h;
    last->yb = lyb;
    last->nb = lnb;
    if (!sPicture)
        last->nb = 0;                       /* no Filter2x_Begin: the next call starts afresh */
}
