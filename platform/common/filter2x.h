/* Pixel-art enlargers for the game picture (OPTIONS: FILTER SCALE2X, XBR, MMPX):
 * the picture twice as large on the CPU, then brought to the screen size
 * as SHARP does (linear filtering of the doubled picture). */
#ifndef FILTER2X_H
#define FILTER2X_H

#include <stdint.h>

/* Where the 2x2 block of output pixels of source pixel (x, y) goes: its
 * top-left texel at base + ox[x] + oy[y], top-right + d1, bottom-left + d2,
 * bottom-right + d3 (a linear picture: 1, width, width + 1; a 3DS texture
 * in 8x8 tiles: 1, 2, 3 - the block is then written as two words: base
 * + ox[x] + oy[y] a multiple of 2 texels). changed: NULL, or the 4x4
 * blocks of source pixels to enlarge - bit bx of changed[y / 4] for the
 * block of x 4 bx .. 4 bx + 3 (Filter2x_Changed); the output of the
 * others is left as it is (it holds them from the picture before). */
struct Filter2xOut {
    uint16_t *base;
    const uint32_t *ox, *oy;
    int d1, d2, d3;
    const uint64_t *changed;
};

/* parts of a picture done at the same time (threads), each with its own
 * working memory */
#define FILTER2X_PARTS 3

/* Before the first use of a filter (one thread): its tables. */
void Filter2x_Prepare(int filter);

/* Rows y0 .. y1 - 1 of the w x h picture src (RGB565, stride in pixels,
 * w <= 240; h, y0, y1 multiples of 4) enlarged by filter (FILTER_SCALE2X, _XBR, _MMPX) into
 * out, as part number part (0 .. FILTER2X_PARTS - 1: one per thread). */
void Filter2x_Rows(int filter, int part, const uint16_t *src, int stride, int w, int h, int y0, int y1,
                   const struct Filter2xOut *out);

/* A new picture (one thread, before its Filter2x_Rows calls): from now
 * until the next one, a part's call right below or right above its last
 * one (a picture done in pieces, from the top down or the bottom up) takes
 * the rows the two share from that call instead of reading them again.
 * Without it every call starts afresh. */
void Filter2x_Begin(void);

/* For Filter2xOut.changed: the blocks of rows y0 .. y1 - 1 (multiples of
 * 4) whose output differs when the picture prev (enlarged by the same
 * filter into the same output) becomes cur - a pixel differs in the block
 * or in one of the eight around it (no enlarger reads further than 3
 * pixels away). Sets changed[y0 / 4 .. y1 / 4 - 1]; reads rows y0 - 4 ..
 * y1 + 3 of both. */
void Filter2x_Changed(const uint16_t *cur, const uint16_t *prev, int stride, int w, int h, int y0, int y1,
                      uint64_t *changed);

#endif
