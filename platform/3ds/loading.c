/* The picture on the top screen while the program starts: the game's name,
 * the version and a bar that fills as the ROM is read. It stays until the
 * game's first frame is shown. Messages to the player before the game are
 * pages in its place.
 *
 * Drawn into the framebuffer of libctru's gfx with the font of its text
 * console: nothing of the port's own is up yet, and no picture of the game
 * is in the program. */
#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "version.h"

#define TOP_W 400
#define TOP_H 240
#define GOLD 0xE0C070FFu        /* RGBA8 */
#define GREY 0x909098FFu
#define DARK 0x303038FFu
#define BAR_X 100
#define BAR_Y 164
#define BAR_W 200
#define BAR_H 6

static u32 *sTop;

static void Fill(int x0, int y0, int w, int h, u32 colour)
{
    int x, y;

    /* the screen's columns from the bottom up */
    for (x = x0; x < x0 + w; x++)
        for (y = y0; y < y0 + h; y++)
            sTop[x * TOP_H + TOP_H - 1 - y] = colour;
}

/* A line of text up to its end or a newline (returned); each pixel of the
 * font scale x scale. */
static const char *TextAt(int x, int y, const char *text, int scale, u32 colour)
{
    const ConsoleFont *font = &consoleGetDefault()->font;
    int i, j;

    for (; *text && *text != '\n'; text++, x += 8 * scale) {
        if (x < 0 || x + 8 * scale > TOP_W || y < 0 || y + 8 * scale > TOP_H)
            continue;       /* off the screen */
        const u8 *glyph = font->gfx + (*text - font->asciiOffset) * 8;
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                if (glyph[j] & 0x80 >> i)
                    Fill(x + i * scale, y + j * scale, scale, scale, colour);
    }
    return text;
}

/* A line of text, centred. */
static void Text(int y, const char *text, int scale, u32 colour)
{
    TextAt((TOP_W - (int)strlen(text) * 8 * scale) / 2, y, text, scale, colour);
}

static void DrawPage(void)
{
    Fill(0, 0, TOP_W, TOP_H, 0x000000FF);
    Text(72, "CASTLEVANIA", 3, GOLD);
    Text(104, "Aria of Sorrow", 2, GOLD);
    Text(136, "Native port for 3DS, v" CVAOS_VERSION_SHOWN, 1, GREY);
    Fill(BAR_X, BAR_Y, BAR_W, BAR_H, DARK);
    Text(180, "Loading...", 1, GREY);
}

void Loading_Start(void)
{
    int i;

    gfxInit(GSP_RGBA8_OES, GSP_RGBA8_OES, false);
    atexit(gfxExit);    /* for an end before the game (does nothing the second time) */
    gfxSetDoubleBuffering(GFX_TOP, false);
    for (i = 0; i < 2; i++) {   /* the screen may still show either buffer */
        u16 w, h;
        u8 *bottom = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &w, &h);
        memset(bottom, 0, (size_t)w * h * 4);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    sTop = (u32 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    DrawPage();
    gfxFlushBuffers();
}

void Loading_Progress(unsigned done, unsigned all)
{
    Fill(BAR_X, BAR_Y, (int)(BAR_W * done / all), BAR_H, GOLD);
    gfxFlushBuffers();
}

void Loading_Message(const char *title, const char *text)
{
    int y = 56;

    Fill(0, 0, TOP_W, TOP_H, 0x000000FF);
    Text(24, title, 2, GOLD);
    for (;; text++, y += 12) {
        text = TextAt(8, y, text, 1, GREY);
        if (!*text)
            break;
    }
    Text(222, "A: continue", 1, GOLD);
    gfxFlushBuffers();
    hidScanInput();     /* A may still be held from the Homebrew Launcher */
    do {
        gspWaitForVBlank();
        if (!aptMainLoop())
            exit(0);    /* closed from the HOME menu */
        hidScanInput();
    } while (!(hidKeysDown() & KEY_A));
    Console_SetCpuSpeed();      /* sleep and the HOME menu reset it */
    DrawPage();
    Loading_Progress(1, 1);
}
