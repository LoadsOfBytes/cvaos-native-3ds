/* Dual-screen layout in the style of Dawn of Sorrow: the game on one
 * screen, a panel on the other.
 *
 * The game screen shows the game's own picture, menus included. During
 * play the panel shows a picture of its own (panel.c): the castle map,
 * live, or the bestiary page of the enemy hit last, switched with SELECT.
 * Outside the game (title screen, file menu, ...) the panel shows the
 * title logo (panel.c as well). While the player picks a warp room's
 * destination, the game's picture (that map) is on the panel and the game
 * screen keeps the last frame of play (Panel_ShowsGame).
 *
 * Screens_Compose decides what each screen shows (struct ScreenPlan);
 * a backend with its own presentation draws that on the GPU, otherwise
 * the CPU compositor here draws it into gScreens.
 *
 * Only presentation changes, but for SELECT during play in the dual
 * layout (Panel_FilterKeys): the game state is read, never written. */
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "screens.h"
#include "panel.h"
#include "options.h"
#include "filter2x.h"
struct ScreenLayout gScreenLayout;
uint32_t gScreens[SCREENS_W * SCREENS_H];

void Screens_Init(void)
{
    Options_Load();     /* the settings of the OPTIONS page */
}

void Screens_ToggleDual(void)
{
    gScreenLayout.dual = !gScreenLayout.dual;
    Platform_Log("layout: %s", gScreenLayout.dual ? "two screens" : "single screen");
}

void Screens_ToggleSwap(void)
{
    gScreenLayout.gameOnTop = !gScreenLayout.gameOnTop;
    gOptions.gameOnTop = gScreenLayout.gameOnTop;    /* as the OPTIONS page shows it */
    Platform_Log("layout: game on the %s screen", gScreenLayout.gameOnTop ? "top" : "bottom");
}

static void Plan(struct ScreenPlan *p)
{
    p->game = SCREEN_PIC_CURRENT;
    p->panelPicture = gScreenLayout.dual ? Panel_Update() : -1;
    p->panel = p->panelPicture >= 0 ? SCREEN_PIC_PANEL : SCREEN_PIC_NONE;
    if (Panel_ShowsGame()) {
        p->game = SCREEN_PIC_KEPT;
        p->panel = SCREEN_PIC_CURRENT;
    }
}

/* ---- CPU compositor ---- */

static uint32_t Xrgb(uint16_t c)
{
    uint32_t r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
    r = r << 3 | r >> 2;
    g = g << 3 | g >> 2;
    b = b << 3 | b >> 2;
    return 0xFF000000u | r << 16 | g << 8 | b;
}

/* ---- the game picture enlarged (OPTIONS: the size per screen) ----
 * As the GPU does it (gpu_present.c), by OPTIONS' FILTER: SHARP (sharp
 * bilinear: the picture enlarged by the next whole factor with nearest pixels, then
 * brought to the size with linear filtering, so that the pixels stay sharp
 * but for a one-pixel blend where they do not fall on whole screen
 * pixels), PIXEL (nearest pixels), SMOOTH (linear). Per axis, a screen
 * pixel blends source pixels a and b, b by w/256. */
struct ScaleAxis {
    uint16_t a, b;
    uint16_t w;
};

static void ScaleAxis_Make(struct ScaleAxis *t, int dst, int src, int filter)
{
    /* SHARP: through the picture enlarged by the next whole factor n */
    int n = filter == FILTER_SHARP ? (dst + src - 1) / src : 1, i, k;
    float p, f;

    for (i = 0; i < dst; i++) {
        if (filter == FILTER_PIXEL) {
            t[i].a = t[i].b = (uint16_t)((i * 2 + 1) * src / (dst * 2));
            t[i].w = 0;
            continue;
        }
        /* the pixel's centre in the picture enlarged n times (SMOOTH: the
         * first and last pixels' centres on the first and last texels', so
         * that nothing outside the picture is blended in) */
        if (filter == FILTER_SMOOTH)
            p = dst > 1 ? i * (float)(src - 1) / (dst - 1) : 0;
        else
            p = (i + 0.5f) * src * n / dst - 0.5f;
        k = (int)p;
        f = p - k;
        if (p < 0) {
            k = 0;
            f = 0;
        }
        if (k >= src * n - 1) {
            k = src * n - 1;
            f = 0;
        }
        t[i].a = (uint16_t)(k / n);
        t[i].b = (uint16_t)((k + 1) / n < src ? (k + 1) / n : src - 1);
        t[i].w = t[i].a == t[i].b ? 0 : (uint16_t)(f * 256 + 0.5f);
    }
}

static uint32_t Lerp(uint32_t c0, uint32_t c1, unsigned w)
{
    uint32_t rb = ((c0 & 0xFF00FF) * (256 - w) + (c1 & 0xFF00FF) * w) >> 8;
    uint32_t g = ((c0 & 0xFF00) * (256 - w) + (c1 & 0xFF00) * w) >> 8;
    return 0xFF000000u | (rb & 0xFF00FF) | (g & 0xFF00);
}

/* SCALE2X, XBR: the picture doubled (filter2x.c) into big; returns it,
 * NULL for the other filters */
static const uint32_t *Doubled(void)
{
    static uint16_t src[GBA_W * GBA_H], dbl[GBA_W * 2 * GBA_H * 2];
    static uint32_t big[GBA_W * 2 * GBA_H * 2], ox[GBA_W], oy[GBA_H];
    struct Filter2xOut o;
    int i;

    if (!FILTER_ENLARGER(gOptions.filter))
        return NULL;
    for (i = 0; i < GBA_W; i++)
        ox[i] = (uint32_t)i * 2;
    for (i = 0; i < GBA_H; i++)
        oy[i] = (uint32_t)i * 2 * GBA_W * 2;
    for (i = 0; i < GBA_W * GBA_H; i++) {
        uint32_t c = gFramebuffer[i];
        src[i] = (uint16_t)((c >> 8 & 0xF800) | (c >> 5 & 0x07E0) | (c >> 3 & 0x001F));
    }
    o.base = dbl;
    o.ox = ox;
    o.oy = oy;
    o.d1 = 1;
    o.d2 = GBA_W * 2;
    o.d3 = GBA_W * 2 + 1;
    o.changed = NULL;
    Filter2x_Prepare(gOptions.filter);
    Filter2x_Rows(gOptions.filter, 0, src, GBA_W, GBA_W, GBA_H, 0, GBA_H, &o);
    for (i = 0; i < GBA_W * 2 * GBA_H * 2; i++) {
        uint32_t c = dbl[i], r = c >> 11, g = c >> 5 & 63, b = c & 31;
        big[i] = 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
    }
    return big;
}

/* The current picture at w x h into the canvas at (x0, y0). */
static void DrawScaled(int x0, int y0, int w, int h)
{
    static struct ScaleAxis ax[SCREEN_TOP_W], ay[SCREEN_H];
    static int lastW, lastH, lastFilter = -1;
    const uint32_t *pic = Doubled();
    int x, y, pw = pic ? GBA_W * 2 : GBA_W;

    if (w != lastW || h != lastH || gOptions.filter != lastFilter) {
        /* a doubled picture: linear from it, as SHARP from its own */
        int f = pic ? FILTER_SHARP : gOptions.filter;
        ScaleAxis_Make(ax, w, pw, f);
        ScaleAxis_Make(ay, h, pic ? GBA_H * 2 : GBA_H, f);
        lastW = w;
        lastH = h;
        lastFilter = gOptions.filter;
    }
    if (!pic)
        pic = gFramebuffer;
    for (y = 0; y < h; y++) {
        const uint32_t *ra = pic + ay[y].a * pw, *rb = pic + ay[y].b * pw;
        uint32_t *dst = gScreens + (y0 + y) * SCREENS_W + x0;
        unsigned wy = ay[y].w;
        for (x = 0; x < w; x++) {
            const struct ScaleAxis *t = &ax[x];
            uint32_t c = t->w ? Lerp(ra[t->a], ra[t->b], t->w) : ra[t->a];
            if (wy)
                c = Lerp(c, t->w ? Lerp(rb[t->a], rb[t->b], t->w) : rb[t->a], wy);
            dst[x] = c;
        }
    }
}

/* One screen (0 top, 1 bottom, its canvas column x0): fill, then the
 * picture centered: the panel's 240x160 in a frame, the game's as large as
 * OPTIONS sets it. */
static void DrawScreen(int screen, int pic, int panel, int panelPicture)
{
    int x0 = screen ? SCREEN_BOTTOM_X : 0, y0 = screen ? SCREEN_H : 0;
    int w = screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W, gw = GBA_W, gh = GBA_H, px, py, x, y;
    uint32_t fill = panel ? SCREENS_PANEL_COLOR : SCREENS_BG_COLOR;

    if (pic == SCREEN_PIC_KEPT)
        return;     /* gScreens holds it */
    if (pic == SCREEN_PIC_CURRENT && !panel)
        Options_GameSize(screen, &gw, &gh);
    px = x0 + (w - gw) / 2;
    py = y0 + (SCREEN_H - gh) / 2;
    for (y = 0; y < SCREEN_H; y++) {
        uint32_t *row = gScreens + (y0 + y) * SCREENS_W + x0;
        for (x = 0; x < w; x++)
            row[x] = fill;
    }
    if (panel) {
        for (x = px - 1; x <= px + GBA_W; x++) {
            gScreens[(py - 1) * SCREENS_W + x] = SCREENS_BORDER_COLOR;
            gScreens[(py + GBA_H) * SCREENS_W + x] = SCREENS_BORDER_COLOR;
        }
        for (y = py; y < py + GBA_H; y++) {
            gScreens[y * SCREENS_W + px - 1] = SCREENS_BORDER_COLOR;
            gScreens[y * SCREENS_W + px + GBA_W] = SCREENS_BORDER_COLOR;
        }
    }
    switch (pic) {
    case SCREEN_PIC_CURRENT:
        if (panel) {
            for (y = 0; y < GBA_H; y++)
                memcpy(gScreens + (py + y) * SCREENS_W + px, gFramebuffer + y * GBA_W, GBA_W * sizeof(uint32_t));
        } else {
            DrawScaled(px, py, gw, gh);
        }
        break;
    case SCREEN_PIC_PANEL:
        for (y = 0; y < GBA_H; y++) {
            uint32_t *dst = gScreens + (py + y) * SCREENS_W + px;
            for (x = 0; x < GBA_W; x++)
                dst[x] = Xrgb(gPanelPictures[panelPicture][y * GBA_W + x]);
        }
        break;
    }
}

static void Compose(const struct ScreenPlan *p)
{
    int x0, y0, x1, y1, i;

    if (gScreenLayout.dual) {
        if (gScreenLayout.gameOnTop) {
            DrawScreen(0, p->game, 0, -1);
            DrawScreen(1, p->panel, 1, p->panelPicture);
        } else {
            DrawScreen(0, p->panel, 1, p->panelPicture);
            DrawScreen(1, p->game, 0, -1);
        }
    }
    for (i = 0; i < PANEL_PICTURES; i++)
        Panel_TakeChanges(i, &x0, &y0, &x1, &y1);  /* the whole picture is drawn every frame */
}

void Screens_Compose(void)
{
    struct ScreenPlan p;

    Plan(&p);
    if (!Platform_GpuPresent(&p))
        Compose(&p);
}
