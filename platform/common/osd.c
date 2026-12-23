/* On-screen status text: a small 3x5 pixel font (upper case, digits and a
 * few symbols; lower case is drawn as upper case) rendered into an 8-bit
 * mask, one byte per pixel, 1 = ink. Characters take 4x6 pixels including
 * the gap; the backend scales the mask as it likes. */
#include <string.h>
#include "osd.h"

/* 5 rows of 3 bits each (bit 2 = left column), top row first */
#define G(a, b, c, d, e) (a << 12 | b << 9 | c << 6 | d << 3 | e)

static unsigned short Glyph(int ch)
{
    static const unsigned short digits[10] = {
        G(7, 5, 5, 5, 7), G(2, 6, 2, 2, 7), G(7, 1, 7, 4, 7), G(7, 1, 3, 1, 7), G(5, 5, 7, 1, 1),
        G(7, 4, 7, 1, 7), G(7, 4, 7, 5, 7), G(7, 1, 1, 2, 2), G(7, 5, 7, 5, 7), G(7, 5, 7, 1, 7),
    };
    static const unsigned short letters[26] = {
        G(2, 5, 7, 5, 5), G(6, 5, 6, 5, 6), G(3, 4, 4, 4, 3), G(6, 5, 5, 5, 6), G(7, 4, 6, 4, 7),
        G(7, 4, 6, 4, 4), G(3, 4, 5, 5, 3), G(5, 5, 7, 5, 5), G(7, 2, 2, 2, 7), G(1, 1, 1, 5, 2),
        G(5, 5, 6, 5, 5), G(4, 4, 4, 4, 7), G(5, 7, 7, 5, 5), G(6, 5, 5, 5, 5), G(2, 5, 5, 5, 2),
        G(6, 5, 6, 4, 4), G(2, 5, 5, 6, 3), G(6, 5, 6, 5, 5), G(3, 4, 2, 1, 6), G(7, 2, 2, 2, 2),
        G(5, 5, 5, 5, 7), G(5, 5, 5, 5, 2), G(5, 5, 7, 7, 5), G(5, 5, 2, 5, 5), G(5, 5, 2, 2, 2),
        G(7, 1, 2, 4, 7),
    };

    if (ch >= '0' && ch <= '9')
        return digits[ch - '0'];
    if (ch >= 'a' && ch <= 'z')
        ch -= 'a' - 'A';
    if (ch >= 'A' && ch <= 'Z')
        return letters[ch - 'A'];
    switch (ch) {
    case '.': return G(0, 0, 0, 0, 2);
    case ',': return G(0, 0, 0, 2, 4);
    case ':': return G(0, 2, 0, 2, 0);
    case '/': return G(1, 1, 2, 4, 4);
    case '%': return G(5, 1, 2, 4, 5);
    case '-': return G(0, 0, 7, 0, 0);
    case '+': return G(0, 2, 7, 2, 0);
    case '=': return G(0, 7, 0, 7, 0);
    case '(': return G(1, 2, 2, 2, 1);
    case ')': return G(4, 2, 2, 2, 4);
    case '<': return G(1, 2, 4, 2, 1);
    case '>': return G(4, 2, 1, 2, 4);
    default:  return 0;
    }
}

int Osd_Render(uint8_t *mask, int w, int h, const char *text)
{
    int x0 = 0, y0 = 0, lines = 0;

    memset(mask, 0, (size_t)w * h);
    for (; *text; text++) {
        unsigned short g;
        int r, c;

        if (*text == '\n') {
            x0 = 0;
            y0 += OSD_CELL_H;
            continue;
        }
        if (x0 + OSD_CELL_W > w || y0 + OSD_CELL_H > h)
            continue;
        g = Glyph((unsigned char)*text);
        for (r = 0; r < 5; r++)
            for (c = 0; c < 3; c++)
                if (g >> ((4 - r) * 3 + 2 - c) & 1)
                    mask[(y0 + r) * w + x0 + c] = 1;
        if (y0 / OSD_CELL_H + 1 > lines)
            lines = y0 / OSD_CELL_H + 1;
        x0 += OSD_CELL_W;
    }
    return lines;
}
