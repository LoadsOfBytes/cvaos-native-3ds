/* 3DS GPU renderer (gpu.c): presentation - the game picture and the panel
 * on the two screens (size, filter), what each screen needs this frame,
 * and the status text. */
#include "gpu_filter.h"

/* ---- presentation ----
 * The game picture stays in the render target texture. The screens are two
 * more render targets, transferred at the end of the GPU frame into the
 * next of three sets of LCD framebuffers (video.c). The CPU waits for the
 * GPU (C3D_FrameBegin of the next frame), hands the set to the LCD, which
 * shows it from the next V-blank, and waits for that V-blank. So the frame
 * the game copied in this V-blank interval is on the screen at the next
 * one, as on the GBA, and every set is shown once. A frame whose GPU work
 * ends after the V-blank is shown a refresh later (a missed V-blank,
 * logged).
 *
 * citro3d's own screen outputs are not used: they swap two buffers as soon
 * as the GPU is done, so one frame could replace another unseen.
 * CVAOS_PRESENT_LATE=1: the set is handed over when the next frame begins
 * (the GPU draws while the game runs; one refresh more latency).
 *
 * The kept pictures of screens.c (the frame a menu freezes, the map) are
 * copies of the render target in VRAM. */
#define SCREEN_TRANSFER (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
                         GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
                         GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

int gPresent = -1;
static int sPresented, sPresentLate = -1;
static C3D_RenderTarget *sScreenTarget[2];  /* top, bottom */
static C3D_Tex sPanelTex[PANEL_PICTURES];   /* the panel's own pictures (panel.c), RGBA5551 */

/* The game picture enlarged (OPTIONS: the size per screen), sharp
 * bilinear: drawn twice as large with nearest texels into sPreTex
 * (480x320 of 512x512), which is then drawn at the size with linear
 * filtering - the pixels stay sharp but for a one-pixel blend where they
 * do not fall on whole screen pixels. The sizes offered are at most 1.5
 * times, so twice is the next whole factor for all of them. That is
 * FILTER_SHARP (options.h); FILTER_PIXEL draws nearest texels from the
 * picture itself (so does SHARP without the texture: no memory), and
 * FILTER_SMOOTH linear ones (sTargetLinear). */
#define PRE 512
#define PRE_SCALE 2
static C3D_Tex sPreTex;
static C3D_RenderTarget *sPreTarget;
static C3D_Tex sTargetLinear;   /* gTargetTex with linear filtering (FILTER_SMOOTH) */

static void InitPrescale(void)
{
    sTargetLinear = gTargetTex;     /* the same texels */
    C3D_TexSetFilter(&sTargetLinear, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&sTargetLinear, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    if (!C3D_TexInitVRAM(&sPreTex, PRE, PRE, GPU_RGB565) && !C3D_TexInit(&sPreTex, PRE, PRE, GPU_RGB565)) {
        Platform_Log("gpu: no memory for the enlarged picture; nearest texels");
        return;
    }
    sPreTarget = C3D_RenderTargetCreateFromTex(&sPreTex, GPU_TEXFACE_2D, 0, -1);
    if (!sPreTarget) {
        C3D_TexDelete(&sPreTex);
        Platform_Log("gpu: no render target for the enlarged picture; nearest texels");
        return;
    }
    C3D_TexSetFilter(&sPreTex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&sPreTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
}

static int InitPresent(void)
{
    int i;

    sScreenTarget[0] = C3D_RenderTargetCreate(SCREEN_H, SCREEN_TOP_W, GPU_RB_RGBA8, -1);
    sScreenTarget[1] = C3D_RenderTargetCreate(SCREEN_H, SCREEN_BOTTOM_W, GPU_RB_RGBA8, -1);
    if (!sScreenTarget[0] || !sScreenTarget[1])
        return 0;
    InitPrescale();
    C3D_TexSetFilter(&gTargetTex, GPU_NEAREST, GPU_NEAREST);
    for (i = 0; i < PANEL_PICTURES; i++) {
        if (!C3D_TexInit(&sPanelTex[i], RT, RT, GPU_RGBA5551))
            return 0;
        C3D_TexSetFilter(&sPanelTex[i], GPU_NEAREST, GPU_NEAREST);
        memset(sPanelTex[i].data, 0, RT * RT * 2);
        CacheStore(sPanelTex[i].data, RT * RT * 2);
    }
    return 1;
}

int Platform_GpuPresents(void)
{
    if (gPresent < 0) {
        const char *off = Dev_Env("CVAOS_GPU_PRESENT");
        /* frame checks and dumps need the picture in memory */
        gPresent = Ready() && !(off && *off == '0') && !Dev_Env("CVAOS_GFXCHECK") && !Dev_Env("CVAOS_DUMP")
                   && !Dev_Env("CVAOS_DUMP_EVERY") && InitPresent();
        Platform_Log(gPresent ? "gpu: presenting on the GPU" : "gpu: presenting through the CPU");
    }
    return gPresent;
}

/* Combiner: texture or the constant colour. */
enum { PRESENT_TEX, PRESENT_SOLID };

static void PresentEnv(int kind, uint32_t xrgb)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    switch (kind) {
    case PRESENT_SOLID:
        /* constant colour is 0xAABBGGRR */
        C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        C3D_TexEnvColor(env, 0xFF000000u | (xrgb & 0xFF) << 16 | (xrgb & 0xFF00) | (xrgb >> 16 & 0xFF));
        break;
    default:
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        break;
    }
}

/* Rectangle [x0, x1) x [y0, y1) showing tex (256x256) from texel (0, 0)
 * at (x0, y0), or a solid colour. */
static void PresentQuad(int x0, int y0, int x1, int y1, C3D_Tex *tex, int kind, uint32_t xrgb)
{
    struct TexMap m = { 1, 0, (float)-x0, 0, 1, (float)-y0, RT, RT, 0, 0 };
    int first = gNumVerts;
    PresentEnv(kind, xrgb);
    gQuadUnit = UNIT_BG;
    Quad((float)x0, (float)y0, (float)x1, (float)y1, 0.5f, &m);
    if (gNumVerts == first)
        return;
    C3D_TexBind(0, tex ? tex : &gDummyTex);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, gNumVerts - first);
    gDraws++;
}

static uint32_t ClearColor(uint32_t xrgb)
{
    return xrgb << 8 | 0xFF;    /* 0xRRGGBBAA */
}

static void PresentOsd(int w);

/* ---- what each screen needs this frame ----
 * Usually only the game picture changes; the fill, the frame, the status
 * text and the panel's picture stay for many frames. Each LCD framebuffer
 * set keeps what was transferred into it, so once a screen looked the same
 * for as many frames as there are sets, every set holds it. The screen then
 * needs nothing (SCREEN_SKIP) or only the picture's area (SCREEN_AREA). */
enum { SCREEN_SKIP, SCREEN_AREA, SCREEN_FULL };

static uint64_t sScreenLook[2];     /* what the screen shows, but the current picture */
static int sScreenSame[2];          /* frames transferred whole since it changed */
static uint32_t sOsdGen;            /* status text changes */
static int sPanelFresh;             /* frames the shown panel picture still has to be transferred */
static int sPanelShown;             /* the panel picture shown (PANEL_*) */

/* The game picture on a screen: as OPTIONS sizes it on the game's screen,
 * 1:1 on the panel's (the warp room's map, Panel_ShowsGame) */
static void GameRect(int screen, int *px, int *py, int *gw, int *gh)
{
    if (screen == (gScreenLayout.gameOnTop ? 0 : 1)) {
        Options_GameSize(screen, gw, gh);
    } else {
        *gw = GBA_W;
        *gh = GBA_H;
    }
    *px = ((screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W) - *gw) / 2;
    *py = (SCREEN_H - *gh) / 2;
}

static int ScreenMode(int screen, int pic, int panel)
{
    int px, py, gw, gh;
    uint64_t look;

    GameRect(screen, &px, &py, &gw, &gh);
    look = (uint64_t)pic | (uint64_t)panel << 4 | (uint64_t)gScreenLayout.gameOnTop << 5
           | (uint64_t)(gStereoOn && !screen) << 6 | (uint64_t)(panel ? sOsdGen : 0) << 8 | (uint64_t)(panel ? 0 : gw) << 40 | (uint64_t)(panel ? 0 : gh) << 52;

    /* the lab's screen experiments measure the whole work */
    if (look != sScreenLook[screen] || EXPERIMENT(GPU_EXP_NO_SCREENS) || EXPERIMENT(GPU_EXP_NO_TRANSFER)) {
        sScreenLook[screen] = look;
        sScreenSame[screen] = 0;
    }
    if (sScreenSame[screen] < Video_FramebufferSets()) {
        sScreenSame[screen]++;
        return SCREEN_FULL;
    }
    return pic == SCREEN_PIC_CURRENT || (pic == SCREEN_PIC_PANEL && sPanelFresh) ? SCREEN_AREA : SCREEN_SKIP;
}

/* The changed parts of the panel pictures (panel.c) into their textures,
 * all of them, so that switching between them transfers nothing. Called
 * before the screens are drawn: the GPU has finished the previous frame's
 * screens (Platform_GpuPresent waited for it, or Platform_GpuRender did). */
#define PANEL_ROWS_A_FRAME 4    /* tile rows of a picture not shown converted a frame */
static void PanelUpload(int shown)
{
    /* texel of pixel (x, y) in an 8x8 tile (Morton order, as gMx, gMy) */
    enum { X1 = 1, X2 = 4, X3 = 5, X4 = 16, X5 = 17, X6 = 20, X7 = 21 };
    static const uint8_t ky[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    /* changes taken but not converted yet: x0, y0, x1, y1 (y0 < y1) */
    static int pend[PANEL_PICTURES][4], pendOn[PANEL_PICTURES];
    int pic, x0, y0, x1, y1, tx, ty, r;

    if (sPanelFresh)
        sPanelFresh--;
    if (shown >= 0 && shown != sPanelShown) {
        sPanelShown = shown;    /* another texture: the picture area again */
        sPanelFresh = Video_FramebufferSets();
    }
    for (pic = 0; pic < PANEL_PICTURES; pic++) {
        int *p = pend[pic];
        if (Panel_TakeChanges(pic, &x0, &y0, &x1, &y1)) {
            if (!pendOn[pic]) {
                p[0] = x0, p[1] = y0, p[2] = x1, p[3] = y1;
                pendOn[pic] = 1;
            } else {
                p[0] = x0 < p[0] ? x0 : p[0];
                p[1] = y0 < p[1] ? y0 : p[1];
                p[2] = x1 > p[2] ? x1 : p[2];
                p[3] = y1 > p[3] ? y1 : p[3];
            }
        }
        if (!pendOn[pic])
            continue;
        /* Shown picture uploads immediately; off-screen pictures are amortized
         * across frames so full map redraws do not spike a single frame. */
        x0 = p[0], y0 = p[1], x1 = p[2], y1 = p[3];
        if (pic != shown && y1 > (y0 & ~7) + PANEL_ROWS_A_FRAME * 8)
            y1 = (y0 & ~7) + PANEL_ROWS_A_FRAME * 8;
        if (y1 >= p[3])
            pendOn[pic] = 0;
        else
            p[1] = y1;
        for (ty = y0 & ~7; ty < y1; ty += 8) {
            uint16_t *row = (uint16_t *)sPanelTex[pic].data + (ty / 8 * (RT / 8)) * 64;
            for (tx = x0 & ~7; tx < x1; tx += 8) {
                uint16_t *dst = row + tx / 8 * 64;
                for (r = 0; r < 8; r++) {
                    const uint16_t *s = gPanelPictures[pic] + (ty + r) * GBA_W + tx;
                    uint16_t *d = dst + ky[r];
                    /* BGR555 -> RGBA5551 */
#define PANEL_TEXEL(c) (uint16_t)(((c) & 31) << 11 | ((c) >> 5 & 31) << 6 | ((c) >> 10 & 31) << 1 | 1)
                    d[0] = PANEL_TEXEL(s[0]);
                    d[X1] = PANEL_TEXEL(s[1]);
                    d[X2] = PANEL_TEXEL(s[2]);
                    d[X3] = PANEL_TEXEL(s[3]);
                    d[X4] = PANEL_TEXEL(s[4]);
                    d[X5] = PANEL_TEXEL(s[5]);
                    d[X6] = PANEL_TEXEL(s[6]);
                    d[X7] = PANEL_TEXEL(s[7]);
#undef PANEL_TEXEL
                }
            }
        }
        /* Clean all written tile rows in one CacheStore call (cheaper than
         * per-row cache calls due to per-call overhead). */
        if (y0 < y1 && x0 < x1) {
            uint16_t *tex = (uint16_t *)sPanelTex[pic].data;
            size_t at = ((size_t)(y0 / 8) * (RT / 8) + (size_t)(x0 / 8)) * 64;
            size_t end = ((size_t)((y1 - 1) / 8) * (RT / 8) + (size_t)((x1 + 7) / 8)) * 64;
            CacheStore(tex + at, (end - at) * 2);
        }
        if (pic == shown)
            sPanelFresh = Video_FramebufferSets();
    }
}
#undef PANEL_ROWS_A_FRAME

/* Whether this frame's game picture is to be doubled by an enlarger. */
int FilterWanted(int screen)
{
    int px, py, gw, gh;

    if (!FILTER_ENLARGER(gOptions.filter) || gFiltReady < 0
        || !Platform_FilterAvailable(gOptions.filter))
        return 0;
    GameRect(screen, &px, &py, &gw, &gh);
    return gw != GBA_W || gh != GBA_H;
}

/* The game picture twice as large into sPreTex (before the screens are
 * drawn), when a screen shows it enlarged. */
static int Prescale(int screen, C3D_Tex *src)
{
    int px, py, gw, gh;

    GameRect(screen, &px, &py, &gw, &gh);
    if (!sPreTarget || (gw == GBA_W && gh == GBA_H))
        return 0;
    C3D_FrameDrawOn(sPreTarget);
    gRotW = 0;
    /* 256x256 target coordinates: the 512x512 target is drawn at twice */
    PresentQuad(0, 0, GBA_W, GBA_H, src, PRESENT_TEX, 0);
    return 1;
}

/* The game picture at its size on the screen being drawn, of the left eye
 * (or the only one) or the right one (eye 1). In 3D its sides are cut
 * (STEREO_CUT). */
static int sPrescaled;
static int sFilter;         /* this frame's: gOptions' filter, or its 3D one */

const char *Gpu_FilterShown(float *ms)
{
    int w, h;

    *ms = gFiltered ? gFiltLastMs : 0;
    if (gFiltered)
        return gFiltNames[gFiltKind];
    Options_GameSize(gScreenLayout.gameOnTop ? 0 : 1, &w, &h);
    if (w == GBA_W)
        return "NONE (1:1)";
    /* an enlarger that does not run now: SHARP is drawn instead */
    return gFiltNames[FILTER_ENLARGER(sFilter) ? FILTER_SHARP : sFilter];
}

static void PresentGame(int screen, int eye)
{
    int px, py, gw, gh, cut, first = gNumVerts;
    C3D_Tex *tex = eye ? &gTargetRTex : &gTargetTex;
    struct TexMap m = { 1, 0, 0, 0, 1, 0, RT, RT, 0, 0 };

    GameRect(screen, &px, &py, &gw, &gh);
    cut = gStereoOn && !screen ? (STEREO_CUT * gw + GBA_W / 2) / GBA_W : 0;
    if (gw == GBA_W && gh == GBA_H) {
        m.c = (float)-px;
        m.f = (float)-py;
    } else {
        float sx = (float)GBA_W / gw, sy = (float)GBA_H / gh;
        int pre = sPrescaled || (gFiltered && !eye), smooth = !pre && sFilter == FILTER_SMOOTH;
        float k = pre ? PRE_SCALE : 1;
        m.a = sx * k;
        m.c = -px * sx * k;
        m.e = sy * k;
        m.f = -py * sy * k;
        m.tw = m.th = pre ? PRE : RT;
        if (smooth) {
            /* the first and last pixels' centres on the first and last
             * texels' (the texture holds more than the picture) */
            m.a = (float)(GBA_W - 1) / (gw - 1);
            m.c = 0.5f - (px + 0.5f) * m.a;
            m.e = (float)(GBA_H - 1) / (gh - 1);
            m.f = 0.5f - (py + 0.5f) * m.e;
        }
        tex = gFiltered && !eye ? &gFiltTex : pre ? &sPreTex : !smooth ? tex : eye ? &gTargetRLinear : &sTargetLinear;
    }
    PresentEnv(PRESENT_TEX, 0);
    gQuadUnit = UNIT_BG;
    Quad((float)(px + cut), (float)(py > gGameY0 ? py : gGameY0), (float)(px + gw - cut),
         (float)(py + gh < gGameY1 ? py + gh : gGameY1), 0.5f, &m);
    if (gNumVerts == first)
        return;
    C3D_TexBind(0, tex);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, gNumVerts - first);
    gDraws++;
}

/* One screen (0 top, 1 bottom): fill, frame for the panel, the picture
 * centered (as DrawScreen in screens.c); SCREEN_AREA: the picture alone.
 * Eye 1: the top screen's right eye (3D). */
static void PresentScreen(int screen, int pic, int panel, int mode, int eye)
{
    int w = screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W;
    int px = (w - GBA_W) / 2, py = (SCREEN_H - GBA_H) / 2;

    if (mode == SCREEN_SKIP || pic == SCREEN_PIC_KEPT)
        return;     /* KEPT: its render target holds it; SCREEN_FULL transfers it into each framebuffer set */
    if (!eye && screen == gEarlyPanelScr && gEarlyPanelDone)
        return;     /* (drawn while the cores enlarged) */
    /* SCREEN_FULL: cleared by Platform_GpuPresent */
    C3D_FrameDrawOn(eye ? gScreenTargetR : sScreenTarget[screen]);
    gRotW = w;
    if (mode == SCREEN_FULL && panel) {
        PresentQuad(px - 1, py - 1, px + GBA_W + 1, py + GBA_H + 1, NULL, PRESENT_SOLID, SCREENS_BORDER_COLOR);
        PresentQuad(px, py, px + GBA_W, py + GBA_H, NULL, PRESENT_SOLID, SCREENS_PANEL_COLOR);
    }
    switch (pic) {
    case SCREEN_PIC_CURRENT:
        PresentGame(screen, eye);
        break;
    case SCREEN_PIC_PANEL:
        PresentQuad(px, py, px + GBA_W, py + GBA_H, &sPanelTex[sPanelShown], PRESENT_TEX, 0);
        break;
    }
    if (mode == SCREEN_FULL && panel)
        PresentOsd(w);
}

/* The first screen row of the enlarged picture that may sample texture
 * rows past band 0's (2 FILT_TOP rows: the linear filter reads the texel
 * row below too - a row's samples at (y + 0.5 - py) 2 GBA_H / gh). */
static int GameSplitY(int screen)
{
    int px, py, gw, gh;

    GameRect(screen, &px, &py, &gw, &gh);
    return py + (2 * FILT_TOP - 2) * gh / (2 * GBA_H);
}

/* Screen i's render target into its LCD framebuffer fb of set set: render
 * target row r (tiled, 8 rows a tile row) is LCD framebuffer column x = r,
 * so the picture's columns px .. px + width - 1 are one block of either
 * (from a multiple of 8 to a multiple of 8). */
static void ScreenTransfer(int i, int pic, int mode, int set, u32 *fb)
{
    int w = i ? SCREEN_BOTTOM_W : SCREEN_TOP_W, x0 = 0, n = w;
    u32 dim;

    if (mode == SCREEN_SKIP)
        return;
    if (mode == SCREEN_AREA) {
        int px, py, gw = GBA_W, gh = GBA_H;
        if (pic == SCREEN_PIC_CURRENT)
            GameRect(i, &px, &py, &gw, &gh);
        px = (w - gw) / 2;
        x0 = px & ~7;
        n = ((px + gw + 7) & ~7) - x0;
    }
    dim = GX_BUFFER_DIM(SCREEN_H, n);
    GX_DisplayTransfer((u32 *)sScreenTarget[i]->frameBuf.colorBuf + x0 * SCREEN_H, dim, fb + x0 * SCREEN_H, dim,
                       SCREEN_TRANSFER);
    if (!i && gStereoOn)
        GX_DisplayTransfer((u32 *)gScreenTargetR->frameBuf.colorBuf + x0 * SCREEN_H, dim,
                           Video_RightFramebuffer(set) + x0 * SCREEN_H, dim, SCREEN_TRANSFER);
}

/* The panel's screen to the running queue (FilterBands, before this core
 * enlarges; the GPU draws and transfers it while the cores do - the
 * frame's framebuffer set claimed for it). */
void EarlyPanel(void)
{
    int s = gEarlyPanelScr, first = gNumVerts;

    /* (no whole clean first: the scene's data went with the bands' cleans,
     * PanelUpload cleaned the panel picture's rows it wrote, the vertices
     * are cleaned below and the command list by the split) */
    PresentScreen(s, gPresPic[s], gPresPanel[s], gPresMode[s], 0);
    CacheStore(gVerts + first, (size_t)(gNumVerts - first) * sizeof(struct Vtx));
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    if (!EXPERIMENT(GPU_EXP_NO_TRANSFER)) {
        gEarlySet = Video_ClaimFramebuffers(&gEarlyFb[0], &gEarlyFb[1]);
        ScreenTransfer(s, gPresPic[s], gPresMode[s], gEarlySet, gEarlyFb[s]);
    }
    gEarlyPanelDone = 1;
    gFiltStats.earlyPanels++;
}

/* The game picture's top part (band 0's rows enlarged and cleaned by every
 * part) to the running queue. */
void EarlyTop(void)
{
    int s = gEarlyGame, first = gNumVerts, was = gFiltered;

    C3D_FrameDrawOn(sScreenTarget[s]);
    gRotW = s ? SCREEN_BOTTOM_W : SCREEN_TOP_W;
    gGameY1 = GameSplitY(s);
    gFiltered = 1;     /* (set once FilterGame returns) */
    PresentGame(s, 0);
    gGameY1 = 100000;
    gFiltered = was;
    CacheStore(gVerts + first, (size_t)(gNumVerts - first) * sizeof(struct Vtx));
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    gEarlyTopDone = 1;
    gFiltStats.earlyTops++;
}

/* ---- status text (osd.c) on the panel screen ----
 * Rendered at 1x into a 256x64 texture, drawn at 2x: lines 0-2 in the band
 * above the panel picture, lines 3-5 in the band below it; ink texels are
 * opaque white, the rest is cut by the alpha test. */
#define OSD_TW 256
#define OSD_TH 64
#define OSD_BAND 3                  /* lines per band */
#define OSD_SCALE 2

static C3D_Tex sOsdTex;
int gOsdLines = -1;      /* -1: texture not created */
static char sOsdText[384];
static int sOsdState;           /* 0 unchanged, 1 new text, 2 hide */
static char sOsdLast[384];      /* the text the texture holds ("" none) */
static int sOsdLastLines;
/* the mask the texture holds (1 byte a texel, as Osd_Render writes it) */
static uint8_t sOsdHeld[OSD_TW * OSD_TH] __attribute__((aligned(4)));

/* For status.c: new status text (NULL hides it). The texture is written in
 * the next Platform_GpuRender, when the GPU no longer reads it. */
void Gpu_SetOsd(const char *text)
{
    if (text) {
        snprintf(sOsdText, sizeof(sOsdText), "%s", text);
        sOsdState = 1;
    } else {
        sOsdState = 2;
    }
}

void OsdUpload(void)
{
    const char *text = sOsdState == 1 ? sOsdText : NULL;
    static uint8_t mask[OSD_TW * OSD_TH] __attribute__((aligned(4)));
    uint16_t *dst;
    int tile, k, first, last;

    if (gReady <= 0)
        return;
    if (!sOsdState)
        return;
    sOsdState = 0;
    /* sOsdGen (the panel's screen drawn whole into every framebuffer set,
     * ScreenMode) only when what is shown changes */
    if (!text) {
        if (gOsdLines > 0) {
            gOsdLines = 0;
            sOsdGen++;
        }
        return;
    }
    if (gOsdLines < 0) {
        if (!C3D_TexInit(&sOsdTex, OSD_TW, OSD_TH, GPU_RGBA5551))
            return;
        C3D_TexSetFilter(&sOsdTex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&sOsdTex, GPU_CLAMP_TO_BORDER, GPU_CLAMP_TO_BORDER);
        sOsdTex.border = 0;
        memset(sOsdTex.data, 0, OSD_TW * OSD_TH * 2);   /* tiles never inked are never written */
        MarkDirty(sOsdTex.data, OSD_TW * OSD_TH * 2);
        memset(sOsdHeld, 0, sizeof(sOsdHeld));
        sOsdLast[0] = 0;
        sOsdLastLines = 0;
    }
    if (sOsdLast[0] && !strcmp(text, sOsdLast)) {
        if (gOsdLines != sOsdLastLines) {
            gOsdLines = sOsdLastLines;  /* the same text: the texture holds it */
            sOsdGen++;
        }
        return;
    }
    snprintf(sOsdLast, sizeof(sOsdLast), "%s", text);
    gOsdLines = sOsdLastLines = Osd_Render(mask, OSD_TW, OSD_TH, text);
    sOsdGen++;
    /* Update only 8x8 tiles whose mask changed from sOsdHeld (most of the
     * status text stays fixed between ticks) and clean them as one range. */
    first = last = -1;
    for (tile = 0; tile < (OSD_TW / 8) * (OSD_TH / 8); tile++) {
        int tx = tile % (OSD_TW / 8) * 8, ty = tile / (OSD_TW / 8) * 8, r;
        uint32_t diff = 0;
        for (r = 0; r < 8; r++) {
            const uint32_t *now = (const uint32_t *)(mask + (ty + r) * OSD_TW + tx);
            const uint32_t *held = (const uint32_t *)(sOsdHeld + (ty + r) * OSD_TW + tx);
            diff |= (now[0] ^ held[0]) | (now[1] ^ held[1]);
        }
        if (!diff)
            continue;
        for (r = 0; r < 8; r++)
            memcpy(sOsdHeld + (ty + r) * OSD_TW + tx, mask + (ty + r) * OSD_TW + tx, 8);
        dst = (uint16_t *)sOsdTex.data + tile * 64;
        for (k = 0; k < 64; k++)
            dst[k] = mask[(ty + gMy[k]) * OSD_TW + tx + gMx[k]] ? 0xFFFF : 0;
        if (first < 0)
            first = tile;
        last = tile;
    }
    if (first >= 0)
        MarkDirty((uint16_t *)sOsdTex.data + first * 64, (size_t)(last - first + 1) * 128);
}

static void PresentOsd(int w)
{
    int x0 = 4, x1 = x0 + OSD_TW * OSD_SCALE, band;

    if (gOsdLines <= 0)
        return;
    if (x1 > w)
        x1 = w;
    PresentEnv(PRESENT_TEX, 0);
    C3D_AlphaTest(true, GPU_GREATER, 0x7F);
    gQuadUnit = UNIT_BG;
    C3D_TexBind(0, &sOsdTex);
    for (band = 0; band * OSD_BAND < gOsdLines; band++) {
        /* above the picture, then below it */
        int line = band * OSD_BAND, n = gOsdLines - line > OSD_BAND ? OSD_BAND : gOsdLines - line;
        int y0 = band ? (SCREEN_H + GBA_H) / 2 + 3 : 3, y1 = y0 + n * OSD_CELL_H * OSD_SCALE, first = gNumVerts;
        struct TexMap m = { 1.0f / OSD_SCALE, 0, -x0 / (float)OSD_SCALE, 0, 1.0f / OSD_SCALE,
                            (float)(line * OSD_CELL_H) - y0 / (float)OSD_SCALE, OSD_TW, OSD_TH, 0, 0 };
        Quad((float)x0, (float)y0, (float)x1, (float)y1, 0.5f, &m);
        if (gNumVerts > first) {
            C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, gNumVerts - first);
            gDraws++;
        }
    }
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
}

int Platform_GpuPresent(const struct ScreenPlan *p)
{
    u32 *fb[2];
    int first, set, i, pic[2], panel[2], mode[2];

    if (!gPresent || !gRendered || !gInFrame)
        return 0;
    gRendered = 0;
    gInFrame = 0;
    /* continues the scene's citro3d frame; these vertices follow its own.
     * The clears come first: they may split the frame, and the vertices
     * written after them are flushed from the cache only at the end. */
    first = gNumVerts;
    Platform_ProfileMark(PROF_COMPOSE);
    PanelUpload(p->panelPicture);
    /* 3D: the current picture on the top screen, both eyes drawn (a kept
     * picture - a menu's frozen frame, the map - stays 2D) */
    gStereoOn = gStereoDrawn && gScreenLayout.gameOnTop && p->game == SCREEN_PIC_CURRENT;
    sFilter = gStereoOn ? gOptions.filter3d : gOptions.filter;
    for (i = 0; i < 2; i++) {
        int game = (i == 0) == gScreenLayout.gameOnTop;
        pic[i] = game ? p->game : p->panel;
        panel[i] = !game;
        mode[i] = ScreenMode(i, pic[i], panel[i]);
        if (mode[i] == SCREEN_FULL && pic[i] != SCREEN_PIC_KEPT)
            C3D_RenderTargetClear(sScreenTarget[i], C3D_CLEAR_COLOR,
                                  ClearColor(game ? SCREENS_BG_COLOR : SCREENS_PANEL_COLOR), 0);
    }
    if (gStereoOn && mode[0] == SCREEN_FULL)
        C3D_RenderTargetClear(gScreenTargetR, C3D_CLEAR_COLOR, ClearColor(SCREENS_BG_COLOR), 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    PlainTexEnv();
    if (!EXPERIMENT(GPU_EXP_NO_SCREENS)) {
        int game = gScreenLayout.gameOnTop ? 0 : 1;
        int shown = pic[game] == SCREEN_PIC_CURRENT && mode[game] != SCREEN_SKIP, pre;
        if (gEarlyOn < 0)
            gEarlyOn = EnvOn("CVAOS_EARLY_SCREEN");
        gEarlyGame = gEarlyPanelScr = -1;
        gEarlyTopDone = gEarlyPanelDone = 0;
        gBand0Parts = 0;
        /* What may be drawn while the cores enlarge: the game's screen
         * when only its picture changes, the panel's screen also when all
         * of it does (its clear above is in the running queue already). */
        if (gEarlyOn && gBandsRun && !gStereoOn && !gPassTrace && NO_EXPERIMENT) {
            gEarlyGame = shown && mode[game] == SCREEN_AREA ? game : -1;
            gEarlyPanelScr = (mode[!game] == SCREEN_AREA || mode[!game] == SCREEN_FULL)
                             && pic[!game] == SCREEN_PIC_PANEL ? !game : -1;
            for (i = 0; i < 2; i++) {
                gPresPic[i] = pic[i];
                gPresPanel[i] = panel[i];
                gPresMode[i] = mode[i];
            }
        }
        gFiltered = shown && !gStereoOn && FilterWanted(game) && FilterGame();
        FiltBandsEnd();     /* (bands drawn, the picture not enlarged after all) */
        /* SHARP, and the enlargers where they cannot run (Old 3DS speed) */
        pre = shown && !gFiltered
              && (sFilter == FILTER_SHARP || FILTER_ENLARGER(sFilter));
        sPrescaled = pre && Prescale(game, &gTargetTex);
        if (gEarlyTopDone)
            gGameY0 = GameSplitY(game);     /* (the top drawn while the cores enlarged) */
        PresentScreen(0, pic[0], panel[0], mode[0], 0);
        PresentScreen(1, pic[1], panel[1], mode[1], 0);
        gGameY0 = -100000;
        if (gStereoOn) {
            /* sPreTex again: the GPU has drawn the left eye from it by then */
            sPrescaled = pre && Prescale(0, &gTargetRTex);
            PresentScreen(0, pic[0], panel[0], mode[0], 1);
        }
    }
    FiltBandsEnd();
    CacheStore(gVerts + first, (size_t)(gNumVerts - first) * sizeof(struct Vtx));
    if (EXPERIMENT(GPU_EXP_NO_TRANSFER)) {
        STAGE_WAIT("gpu: C3D_FrameEnd", C3D_FrameEnd(0));
    } else {
        /* the split ends the drawing (and flushes the render targets); the
         * transfers queued after it run once the GPU has drawn the screens */
        if (gEarlySet >= 0) {
            set = gEarlySet;    /* (claimed for the panel's screen, EarlyPanel) */
            fb[0] = gEarlyFb[0];
            fb[1] = gEarlyFb[1];
        } else {
            set = Video_ClaimFramebuffers(&fb[0], &fb[1]);
        }
        gEarlySet = -1;
        C3D_FrameSplit(0);
        for (i = 0; i < 2; i++)
            if (!(i == gEarlyPanelScr && gEarlyPanelDone))
                ScreenTransfer(i, pic[i], mode[i], set, fb[i]);
        gPresAt = svcGetSystemTick();
        STAGE_WAIT("gpu: C3D_FrameEnd (present)", C3D_FrameEnd(0));
        Video_QueueFramebuffers(set, gStereoOn);
        if (gPassTrace)
            PresentTrace((mode[0] != SCREEN_SKIP) + (mode[1] != SCREEN_SKIP));
    }
    if (EXPERIMENT(GPU_EXP_CPU_SLEEP))
        svcSleepThread(14000000LL);     /* the GPU draws without the CPU on the memory bus */
    Platform_ProfileMark(PROF_PRESENT);
    if (sPresentLate < 0)
        sPresentLate = Dev_Env("CVAOS_PRESENT_LATE") && *Dev_Env("CVAOS_PRESENT_LATE") == '1';
    if (!sPresentLate) {
        STAGE_WAIT("gpu: C3D_FrameBegin after present (waits for the GPU)", C3D_FrameBegin(0));
        gBegun = 1;
        Video_ShowQueued();
        Platform_ProfileMark(PROF_GPU_SYNC);
    }
    sPresented = 1;
    return 1;
}

/* For video.c: back from the HOME menu (or sleep), whose own drawing
 * overwrote the GPU's registers. citro3d sends its state again, but the
 * light environment only if it was bound at that moment, which it is not
 * between frames. So the BG palette tables and the light are set up again
 * here, which marks them to be sent with the next bind. */
void Gpu_Restore(void)
{
    if (gReady <= 0)
        return;
    LightSetup();
    gLutGen = 0;            /* and the palette written into the tables again */
    /* (citro3d marks every uniform to be sent again after the HOME menu;
     * this keeps tc1off's value 0 whatever happened in between) */
    if (gTc1OffLoc >= 0)
        C3D_FVUnifSet(GPU_VERTEX_SHADER, gTc1OffLoc, 0, 0, 0, 0);
}

/* For video.c: this frame went to the screens through the GPU. */
int Gpu_TakePresented(void)
{
    int r = sPresented;
    sPresented = 0;
    return r;
}
