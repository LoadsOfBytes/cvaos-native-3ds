/* Scene renderer on the 3DS GPU (PICA200, through citro3d).
 *
 * The PICA200 has no programmable fragment stage and no palette textures.
 * The scene's graphics live in textures the CPU keeps up to date cell by
 * cell (a map cell or sprite cell is exactly one 8x8 texture tile,
 * converted again only when what it shows changed):
 * - the tiled background layers share one 1024x1024 atlas, a 512x512
 *   quadrant per layer. Where the GPU's fragment lighting can serve as a
 *   palette (measured at start-up, see "palette lookup"), its texels are
 *   colour indices (LA8: index, alpha) and the BG palette is the lighting
 *   lookup tables, so palette changes cost no conversion; otherwise they
 *   are RGBA5551 with the palette applied;
 * - regular sprites are 64x64 slots of a 1024x1024 RGBA5551 atlas, which
 *   also holds the backdrop colour and forced-blank white;
 * - affine layers (they wrap or clamp at their own edges) and affine
 *   sprites (they sample transparency outside their graphic) keep RGBA5551
 *   textures of their own.
 * The three kinds sit on texture units 0, 1 and 2 at once; each vertex says
 * which unit its quad shows (the texture combiner selects it), so a pass
 * draws layers and sprites alike in few draw calls: every draw call costs
 * the GPU a pipeline drain and the CPU its commands (~30-45 us each at Old
 * 3DS speed), which dominated both.
 * Layers are drawn per run of lines with the same parameters, scroll and
 * the affine transform as texture coordinates; quads of tiled layers are
 * split where the map wraps.
 *
 * Composition follows the GBA rule (the front-most visible layer, blended
 * with the second one), in passes over a depth/stencil buffer:
 * - W: sprite-window sprites set stencil bit 6;
 * - P: lines without alpha blending need no second layer: every layer at
 *   its priority depth (alpha test), depth test keeps the front-most
 *   colour, brighten/darken in the texture combiner; the other lines:
 * - A: depth only, every layer at its priority depth (alpha test); stencil
 *   bit 7 = the top layer is a sprite;
 * - B1: everything behind the top layer, back to front: the colour left is
 *   the raw second layer, stencil bits 0-5 its identity (one-hot);
 * - B2: the top layer only (depth equal), with its colour effect: alpha
 *   blending against B1's second layer (blend constants eva, evb) where
 *   the second layer is a second target, brighten/darken in the texture
 *   combiner.
 * Stencil bit 0 says whether the second layer is a second target: pass A
 * sets it for the backdrop (the second layer where B1 draws nothing), B1
 * for each layer it draws; B2 draws each blending item twice, blended
 * where the bit is set. Only B1 depends on the drawing order; the other
 * passes are sorted by draw state.
 * Each item's geometry (per run of lines and window part) is built once
 * per frame; the passes draw it again through index lists.
 * Windows 0 and 1 become geometry (spans on each line), the sprite window
 * the stencil bit 6. The GPU blends in 8 bits, so blended pixels may differ
 * slightly from the GBA's 5-bit rule (scene_soft.c); everything else is
 * exact.
 *
 * Output: a 256x256 RGBA8 render target, presented on the screens by the
 * GPU (or read back into the 240x160 framebuffer for checks and dumps). */
#include "gpu_filter.h"

int gReady = -1;
C3D_Tex gTargetTex;
C3D_RenderTarget *gTarget;
static DVLB_s *sDvlb;
static shaderProgram_s sProg;
struct Vtx *gVerts;
uint16_t *gIdx;          /* index lists of the draw calls */
int gNumVerts, gNumIdx, gOverflow;
unsigned long gDraws, gStatFrames;
static unsigned long sStatDraws, sStatVerts;   /* per-frame statistics */
unsigned long gStatPixels;   /* area of all quads: the fragments the GPU draws */
int gNoSkip = -1;            /* CVAOS_GPU_NOSKIP=1: draw empty cells too (to measure) */
uint32_t *gReadback;
int gRotW;           /* vertex mapping: 0 = 256x256 target, else a screen target of this width */

float Gpu_DrawingMs(void)
{
    return C3D_GetDrawingTime();
}

#ifdef CVAOS_DEV
unsigned long gGpuLastDraws;     /* draw calls of the last scene */
#endif

/* The last scene's texture work, for video.c's long-frame log. */
void Gpu_FrameDetail(char *buf, size_t size)
{
    const struct FrameStats *f = &gFrameStats;
    double ms = CPU_TICKS_PER_MSEC;
    int n;

    if (gFrameCleans)
        n = snprintf(buf, size, "cells checked %lu converted %lu, tiles converted %lu, layers resized %lu, "
                     "%u cache cleans", gLastChecked, gLastConverted, gLastTiles, gLastResized, gFrameCleans);
    else
        n = snprintf(buf, size, "cells checked %lu converted %lu, tiles converted %lu, layers resized %lu, "
                     "whole cache cleaned", gLastChecked, gLastConverted, gLastTiles, gLastResized);
    if (n > 0 && (size_t)n < size)
        n += snprintf(buf + n, size - (size_t)n, " (per layer checked/converted %lu/%lu %lu/%lu %lu/%lu %lu/%lu)",
                      gLayerChecked[0], gLayerConverted[0], gLayerChecked[1], gLayerConverted[1], gLayerChecked[2],
                      gLayerConverted[2], gLayerChecked[3], gLayerConverted[3]);
    if (n > 0 && (size_t)n < size)
        snprintf(buf + n, size - (size_t)n, "; capture res: maps %.2f, tiles %.2f (%lu BG tiles); upload: "
                 "palettes %.2f, prepare %.2f, convert %.2f, ahead %.2f; copies %lu KB, LZ77 %lu KB",
                 f->ticks[FS_RES_MAPS] / ms, f->ticks[FS_RES_TILES] / ms, (unsigned long)f->bgTiles,
                 f->ticks[FS_UP_PALETTES] / ms, f->ticks[FS_UP_PREPARE] / ms, f->ticks[FS_UP_CONVERT] / ms,
                 f->ticks[FS_UP_AHEAD] / ms, (unsigned long)(f->copyBytes / 1024), (unsigned long)(f->lzBytes / 1024));
}

/* ---- setup and frame ---- */

/* Whether a feature is on: always, unless a development build's option
 * NAME=0 turns it off. */
int EnvOn(const char *name)
{
    const char *e = Dev_Env(name);
    return !(e && *e == '0');
}

static int Init(void)
{
    C3D_AttrInfo *attr;
    C3D_BufInfo *buf;
    FILE *f;
    long size;
    void *code;
    int i;

    for (i = 0; i < 64; i++) {
        int x = 0, y = 0, b;
        for (b = 0; b < 3; b++) {
            x |= ((i >> (2 * b)) & 1) << b;
            y |= ((i >> (2 * b + 1)) & 1) << b;
        }
        gMx[i] = (uint8_t)x;
        gMy[i] = (uint8_t)y;
    }
    InitPairs();
    gPairLut = malloc(32 * sizeof(*gPairLut));
    if (!gPairLut)
        return 0;

    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4))
        return 0;
    if (!C3D_TexInitVRAM(&gTargetTex, RT, RT, GPU_RGBA8))
        return 0;
    gTarget = C3D_RenderTargetCreateFromTex(&gTargetTex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
    if (!gTarget)
        return 0;

    if (!(f = fopen("romfs:/gpu.shbin", "rb")))
        return 0;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    code = malloc(size);
    if (!code || fread(code, 1, size, f) != (size_t)size) {
        fclose(f);
        return 0;
    }
    fclose(f);
    sDvlb = DVLB_ParseFile((u32 *)code, (u32)size);
    shaderProgramInit(&sProg);
    shaderProgramSetVsh(&sProg, &sDvlb->DVLE[0]);
    C3D_BindProgram(&sProg);
    /* unit 1's coordinate offset (DiffQueue's shifted change map), 0 for
     * everything else */
    gTc1OffLoc = shaderInstanceGetUniformLocation(sProg.vertexShader, "tc1off");
    if (gTc1OffLoc >= 0)
        C3D_FVUnifSet(GPU_VERTEX_SHADER, gTc1OffLoc, 0, 0, 0, 0);

    attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 3);          /* x y z */
    AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 2);          /* u v */
    AttrInfo_AddLoader(attr, 2, GPU_UNSIGNED_BYTE, 4);  /* unit selectors */

    gVerts = linearAlloc(MAX_VERTS * sizeof(struct Vtx));
    gIdx = linearAlloc(MAX_INDICES * sizeof(uint16_t));
    gReadback = linearAlloc(RT * RT * 4);
    if (!gVerts || !gIdx || !gReadback)
        return 0;
    buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, gVerts, sizeof(struct Vtx), 3, 0x210);
    for (i = 3; i < 6; i++)
        C3D_TexEnvInit(C3D_GetTexEnv(i));

    for (i = 0; i < 128; i++)
        InitTex(&gSpriteTex[i], 64, 64, 0);
    InitTex(&gObjAtlas, ATLAS, ATLAS, 0);
    InitTex(&gDummyTex, 8, 8, 0);
    FillSolid(SLOT_WHITE, 0xFFFF);
    InitIndexTables();
    if (CheckConvertIdx16())
        Platform_Fatal("gpu: index tile conversion differs from its definition");
    WorkersInit();
    /* XBR's colour table takes most of a frame: made now, not when a filter
     * is chosen while playing */
    if (Platform_FilterAvailable(FILTER_XBR))
        Filter2x_Prepare(FILTER_XBR);
    /* the BG atlas: index textures if the lighting can be the palette */
    InitTexFmt(&gBgAtlas, ATLAS, ATLAS, 0, GPU_LA8);
    {
        const char *e = Dev_Env("CVAOS_GPU_PALLUT");
        gPalLut = !(e && *e == '0') && ProbePalLut();
    }
    if (!gPalLut) {
        C3D_TexDelete(&gBgAtlas);
        InitTex(&gBgAtlas, ATLAS, ATLAS, 0);
        Platform_Log("gpu: BG layers with the palette applied (RGBA5551)");
    }
    memset(gLastPal, 0xFF, sizeof(gLastPal));   /* converts everything first */
    Platform_Log("gpu: linear memory free %lu KB", (unsigned long)(linearSpaceFree() / 1024));
    return 1;
}

/* The read-back target (256x256 RGBA8) as the GBA picture. */
static void Convert(uint32_t *fb)
{
    int x, y;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            fb[y * W + x] = 0xFF000000u | (gReadback[y * RT + x] >> 8);
}

static void Readback(uint32_t *fb)
{
    C3D_SyncDisplayTransfer((u32 *)gTargetTex.data, GX_BUFFER_DIM(RT, RT), (u32 *)gReadback, GX_BUFFER_DIM(RT, RT),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                            GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    CacheInvalidate(gReadback, RT * RT * 4);
    Platform_ProfileMark(PROF_GPU_WAIT);
    Convert(fb);
    Platform_ProfileMark(PROF_GPU_CONVERT);
}

int gRendered;       /* a frame was rendered for Platform_GpuPresent */
int gInFrame;        /* the scene's citro3d frame waits for the present */
int gBegun;          /* the next citro3d frame is begun (the GPU was waited for) */
static float sStatGpuMs;

int Ready(void)
{
    if (gReady < 0) {
        const char *off = Dev_Env("CVAOS_GPU");
        gNoSkip = Dev_Env("CVAOS_GPU_NOSKIP") && atoi(Dev_Env("CVAOS_GPU_NOSKIP"));
        gReady = off && *off == '0' ? 0 : Init();
        Platform_Log(gReady ? "gpu: scene renderer ready" : "gpu: unavailable, software renderer");
    }
    return gReady;
}

static void ConvertSprites(const struct Scene *s)
{
    uint8_t want[128];
    int i, j = 0;

    if (!gAffInit) {
        memset(gAffSlotOf, -1, sizeof(gAffSlotOf));
        for (j = 0; j < AFF_SLOTS; j++)
            gAffOwner[j] = -1;
        gAffInit = 1;
    }
    /* affine slots: kept by the affine sprites still on screen, the others
     * freed (their keys stay: they say what the slot holds), then given to
     * the affine sprites without one */
    if (gAffAtlas < 0)
        gAffAtlas = !(Dev_Env("CVAOS_AFF_ATLAS") && *Dev_Env("CVAOS_AFF_ATLAS") == '0');
    for (i = 0; i < 128; i++)
        want[i] = gAffAtlas && i < s->numSprites && s->sprites[i].affine && OnScreen(&s->sprites[i])
                  && abs(s->sprites[i].m[0]) + abs(s->sprites[i].m[1]) <= AFF_MAX_STEP
                  && abs(s->sprites[i].m[2]) + abs(s->sprites[i].m[3]) <= AFF_MAX_STEP;
    for (j = 0; j < AFF_SLOTS; j++)
        if (gAffOwner[j] >= 0 && !want[gAffOwner[j]]) {
            gAffSlotOf[gAffOwner[j]] = -1;
            gAffOwner[j] = -1;
        }
    for (i = 0, j = 0; i < 128; i++) {
        if (!want[i]) {
            gAffSlotOf[i] = -1;
            continue;
        }
        if (gAffSlotOf[i] >= 0)
            continue;
        while (j < AFF_SLOTS && gAffOwner[j] >= 0)
            j++;
        if (j < AFF_SLOTS) {
            gAffOwner[j] = (int16_t)i;
            gAffSlotOf[i] = (int8_t)j;
        } else {
            gStatAffOwn++;
        }
    }
    for (i = 0; i < s->numSprites; i++)
        if (OnScreen(&s->sprites[i]))
            UpdateSprite(s, i);
}

/* Whether the whole frame is black regardless of layers and sprites (16/16
 * darken targeting everything across all windows, with no semi-transparent
 * sprite). Used during room loads: rendering costs almost nothing, so spare
 * frame time (up to DARK_CONVERT_MS) pre-converts upcoming BG cells ahead of
 * the first visible frame. */
#define DARK_CONVERT_MS 10
static int FrameDark(const struct Scene *s)
{
    int y, i;

    for (y = 0; y < H; y++) {
        const struct SceneLine *ln = &s->lines[y];
        if (ln->blank || ln->blend != SCENE_BLEND_DARKEN || ln->evy < 16 || (ln->target1 & 0x3F) != 0x3F)
            return 0;
        if (ln->windows && !(ln->winIn[0] & ln->winIn[1] & ln->winOut & SCENE_BIT_EFFECT))
            return 0;
        if (ln->windows && ln->spriteWinOn && !(ln->winSprite & SCENE_BIT_EFFECT))
            return 0;
    }
    for (i = 0; i < s->numSprites; i++)
        if (s->sprites[i].mode == SCENE_SPRITE_SEMI && OnScreen(&s->sprites[i]))
            return 0;
    return 1;
}

/* A dark frame (FrameDark): the target cleared to black. */
static void RenderDark(void)
{
    C3D_RenderTargetClear(gTarget, C3D_CLEAR_ALL, 0x000000FF, DEPTH_CLEAR);
    C3D_FrameDrawOn(gTarget);
    C3D_SetViewport(0, 0, RT, RT);
}

/* Log of the first frame after a run of dark frames (the first 30 runs):
 * why it still converts cells. Per layer: what PrepareLayer did (prep: -2
 * layer off, -1 every cell, else cells dropped), the cells converted now
 * and in the dark frames, and the scroll of line 0 now and in the last
 * dark frame. */
static void AfterDarkLog(const struct Scene *s, int dark, const unsigned long *conv)
{
    static int run, logged, sx[4], sy[4];
    static unsigned long darkConv[4];
    static uint16_t cnt[4];     /* the last dark frame's BGCNT (without priority, mosaic, wrap) and kind: */
    static uint8_t kind[4];     /* a change sets the layer up again (mapWhole), every cell converted anew */
    char buf[800];
    int bg, n = 0;

    if (dark) {
        if (!run)
            memset(darkConv, 0, sizeof(darkConv));
        run++;
        for (bg = 0; bg < 4; bg++) {
            darkConv[bg] += conv[bg];
            sx[bg] = s->lines[0].layers[bg].sx;
            sy[bg] = s->lines[0].layers[bg].sy;
            cnt[bg] = s->src.layerCnt[bg];
            kind[bg] = s->src.layerKind[bg];
        }
        return;
    }
    if (!run)
        return;
    if (logged++ < 30) {
        for (bg = 0; bg < 4 && n < (int)sizeof(buf) - 180; bg++)
            n += snprintf(buf + n, sizeof(buf) - (size_t)n,
                          "; bg%d prep %d conv %lu (dark %lu) scroll %d,%d (dark %d,%d) cnt %04x kind %d (dark %04x %d)%s",
                          bg, gPrepInfo[bg], conv[bg], darkConv[bg],
                          (int)s->lines[0].layers[bg].sx, (int)s->lines[0].layers[bg].sy, sx[bg], sy[bg],
                          s->src.layerCnt[bg], s->src.layerKind[bg], cnt[bg], kind[bg],
                          s->mapWhole[bg] ? " set up again" : "");
        Platform_Log("after %d dark frames%s", run, buf);
    }
    run = 0;
}

/* The camera's step since the last frame rendered (gShiftX, gShiftY: this
 * picture's pixel (x, y) is the last one's (x + dx, y + dy)): the scroll
 * change of the tiled layers seen on most lines, at most SHIFT_MAX pixels
 * each way, on at least half the lines' worth; 0: none (nothing moved, or
 * no step common enough). Every frame (the last scroll kept). */
#define SHIFT_MAX 32
static int32_t sLastSx[GBA_H][4], sLastSy[GBA_H][4];
static uint8_t sLastOn[GBA_H][4];
static int sShiftHistory;           /* sLast* hold the last frame's scroll */

static int ShiftPick(const struct Scene *s, int *dx, int *dy)
{
    int cx[8], cy[8], cn[8], nc = 0, y, bg, i, best = -1;

    for (y = 0; y < GBA_H; y++)
        for (bg = 0; bg < 4; bg++) {
            const struct SceneLineLayer *l = &s->lines[y].layers[bg];
            int on = l->on && s->layers[bg].kind == SCENE_LAYER_TILED;
            if (on && sLastOn[y][bg]) {
                int ddx = (int)(l->sx - sLastSx[y][bg]), ddy = (int)(l->sy - sLastSy[y][bg]);
                if ((ddx || ddy) && ddx >= -SHIFT_MAX && ddx <= SHIFT_MAX && ddy >= -SHIFT_MAX && ddy <= SHIFT_MAX) {
                    for (i = 0; i < nc && (cx[i] != ddx || cy[i] != ddy); i++)
                        ;
                    if (i == nc && nc < 8) {
                        cx[nc] = ddx;
                        cy[nc] = ddy;
                        cn[nc++] = 0;
                    }
                    if (i < nc)
                        cn[i]++;
                }
            }
            sLastOn[y][bg] = (uint8_t)on;
            sLastSx[y][bg] = l->sx;
            sLastSy[y][bg] = l->sy;
        }
    for (i = 0; i < nc; i++)
        if (best < 0 || cn[i] > cn[best])
            best = i;
    if (best < 0 || cn[best] < GBA_H / 2)
        return 0;
    *dx = cx[best];
    *dy = cy[best];
    return 1;
}

int Platform_GpuRender(const struct Scene *s, uint32_t *fb)
{
    int bg, dark;
    unsigned long conv[4];
    u64 t0, t1;

    if (!Ready())
        return 0;

    if (gInFrame) {     /* the previous frame was not presented */
        FiltBandsEnd();
        CacheStore(gVerts, (size_t)gNumVerts * sizeof(struct Vtx));
        STAGE_WAIT("gpu: C3D_FrameEnd", C3D_FrameEnd(0));
        gInFrame = 0;
    }
    /* waits until the GPU is done with the previous frame, which reads the
     * textures updated below; no C3D_FRAME_SYNCDRAW: that waits for the
     * next V-blank (citro3d's frame pacing), the present paces already.
     * Normally Platform_GpuPresent has waited already. */
    if (!gBegun) {
        STAGE_WAIT("gpu: C3D_FrameBegin (waits for the GPU)", C3D_FrameBegin(0));
        Video_ShowQueued();     /* the previous frame's screens are complete now */
    }
    gBegun = 0;
    Platform_ProfileMark(PROF_GPU_SYNC);
    t0 = svcGetSystemTick();
    DirtyBeginFrame();
    OsdUpload();
    gTcFrame++;
    gLastChecked = gStatChecked;
    gLastConverted = gStatConverted;
    gLastTiles = gStatTiles;
    gLastResized = 0;
    UpdatePalettes(s);
    t1 = svcGetSystemTick();
    gFrameStats.ticks[FS_UP_PALETTES] += t1 - t0;
    for (bg = 0; bg < 4; bg++)
        PrepareLayer(s, bg);
    t0 = svcGetSystemTick();
    gFrameStats.ticks[FS_UP_PREPARE] += t0 - t1;
    FillSolid(SLOT_BACKDROP, gConvPal[0]);
    UploadLuts(s);
    dark = FrameDark(s);
    t1 = svcGetSystemTick();
    gFrameStats.ticks[FS_UP_PALETTES] += t1 - t0;
    gStatDark += dark;
    if (dark)
        gConvertUntil = Video_FrameStart() ? Video_FrameStart() + (u64)DARK_CONVERT_MS * CPU_TICKS_PER_MSEC : 1;
    for (bg = 0; bg < 4; bg++) {
        unsigned long before = gStatConverted, checked = gStatChecked;
        ConvertLayer(s, bg, 0);
        conv[bg] = gStatConverted - before;
        gLayerChecked[bg] = gStatChecked - checked;
        gLayerConverted[bg] = conv[bg];
    }
    t0 = svcGetSystemTick();
    gFrameStats.ticks[FS_UP_CONVERT] += t0 - t1;
    for (bg = 0; dark && bg < 4; bg++) {
        unsigned long before = gStatConverted;
        ConvertLayer(s, bg, 1);
        conv[bg] += gStatConverted - before;
    }
    gFrameStats.ticks[FS_UP_AHEAD] += svcGetSystemTick() - t0;
    if (dark)
        gStatDarkCells += gStatConverted - gLastConverted;
    AfterDarkLog(s, dark, conv);
    gConvertUntil = 0;
    Platform_ProfileMark(PROF_GPU_UPLOAD);
    if (!dark)
        ConvertSprites(s);
    Platform_ProfileMark(PROF_GPU_SPRITES);

    gNumVerts = 0;
    gNumIdx = 0;
    gVertsCleaned = 0;
    gIdxCleaned = 0;
    gOverflow = 0;
    gRotW = 0;
    gStereoDrawn = 0;
    gStereo = dark || fb ? 0 : StereoStrength();
    gBanded = !dark && !fb && !gStereo && FiltBandsWanted();
    gClipBands = gBanded;
    /* the change map: against the last frame's scene if that was enlarged
     * (FilterDone); this one copied for the next if banded */
    gDiffNow = gBanded && gDiffReady > 0 && gDiffPrevOk;
    gDiffPrevOk = 0;
    gDiffCopied = gDiffMasked = 0;
    {
        /* the step is only used in bands (a change map, gShiftNow): other
         * frames (no enlarger, dark, 3D) skip the 640-entry scan and forget
         * the last scroll - the next banded frame finds no step, as after
         * a frame with no layer on (its blocks are enlarged, the same) */
        int dx = 0, dy = 0, moved = 0;
        if (gBanded && gShiftReady > 0)
            moved = ShiftPick(s, &dx, &dy);
        else if (sShiftHistory)
            memset(sLastOn, 0, sizeof(sLastOn));
        sShiftHistory = gBanded && gShiftReady > 0;
        gShiftNow = gDiffNow && gShiftReady > 0 && moved;
        gShiftX = dx;
        gShiftY = dy;
        gShiftMasked = 0;
        gFiltStats.shiftSeen += (unsigned long)moved;
    }
    ShiftPrePlan();
    gPassTrace = gWorkers && (gBanded ? gFiltMode == FILT_MODE_PASSES
                                      : !dark && !fb && !gStereo && gFiltMode == FILT_MODE_PASSES_WHOLE);
    gGpuSave = !gPassTrace || (++gLightFrames & 1);
    memset(gQtLabelAt, 0, sizeof(gQtLabelAt));
    if (dark)
        RenderDark();
    else
        RenderScene(s);
    gLastChecked = gStatChecked - gLastChecked;
    gLastConverted = gStatConverted - gLastConverted;
    gLastTiles = gStatTiles - gLastTiles;
    /* In banded mode (gBandsQueued == 3), HeapClean cleans modified textures,
     * vertices, and indices right before the GX queue runs (per band when
     * sBandEarly, or once for both in FiltBandsRun). Otherwise clean here. */
    if (!(gBanded && gBandsQueued == 3)) {
        if (gNumVerts > gVertsCleaned) {
            MarkDirty(gVerts + gVertsCleaned, (size_t)(gNumVerts - gVertsCleaned) * sizeof(struct Vtx));
            gVertsCleaned = gNumVerts;
        }
        if (gNumIdx > gIdxCleaned) {
            MarkDirty(gIdx + gIdxCleaned, (size_t)(gNumIdx - gIdxCleaned) * sizeof(uint16_t));
            gIdxCleaned = gNumIdx;
        }
        CleanDirty();
    }
    if (fb) {
        STAGE_WAIT("gpu: C3D_FrameEnd", C3D_FrameEnd(0));
    } else {
        /* Presented by the GPU: the screens follow in the same frame. The
         * split hands the scene over now, so that the GPU draws it while
         * the CPU records the screens. CVAOS_EARLY_SPLIT=0: off. */
        static int early = -1;
        if (early < 0) {
            early = EnvOn("CVAOS_EARLY_SPLIT");
            Platform_Log("gpu: early split %s", early ? "on" : "off");
        }
        if (gBanded)
            FiltBandsRun();     /* both bands queued: the GPU starts now */
        else if (early)
            C3D_FrameSplit(0);
        gSceneHanded = svcGetSystemTick();
        gInFrame = 1;
    }
    Platform_ProfileMark(PROF_GPU_SUBMIT);
    sStatDraws += gDraws;
    sStatVerts += gNumVerts;
#ifdef CVAOS_DEV
    gGpuLastDraws = gDraws;
#endif
    gDraws = 0;
    sStatGpuMs += C3D_GetDrawingTime();
    if (++gStatFrames == 600) {
        Platform_Log("gpu: %lu draw calls, %lu vertices, %lu scene pixels, GPU drawing %.2f ms per frame; "
                     "%lu tiles converted per frame",
                     sStatDraws / 600, sStatVerts / 600, gStatPixels / 600, sStatGpuMs / 600, gStatTiles / 600);
        gStatPixels = 0;
        {
            static const char *const pn[PASS_COUNT] = { "W", "P", "A", "B1", "B2", "X", "Y1", "Y2" };
            char b[700];
            int len = 0, ps, k;
            for (ps = 0; ps < PASS_COUNT; ps++) {
                unsigned long long t = 0;
                for (k = 0; k < PIX_KINDS; k++)
                    t += gPassPix[ps][k];
                if (!t)
                    continue;
                len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s %.1f (", len ? "; " : "", pn[ps],
                                t / 600000.0);
                for (k = 0; k < PIX_KINDS && len < (int)sizeof(b) - 30; k++)
                    if (gPassPix[ps][k])
                        len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s %.1f",
                                        b[len - 1] == '(' ? "" : ", ", gPixKind[k], gPassPix[ps][k] / 600000.0);
                len += snprintf(b + len, sizeof(b) - (size_t)len, ")");
            }
            Platform_Log("gpu: thousand pixels drawn per frame by pass (by kind): %s", len ? b : "-");
            memset(gPassPix, 0, sizeof(gPassPix));
        }
        if (gStat3D || gStatFlat || gStatMenu2D)
            Platform_Log("gpu: 3D slider up: %lu frames drawn for both eyes, %lu flat (no layer behind the screen, "
                         "shown 2D), %lu in menus (shown 2D)", gStat3D, gStatFlat, gStatMenu2D);
        gStat3D = gStatFlat = gStatMenu2D = 0;
        FiltStatsLog("600 frames");
        Platform_Log("gpu draw calls ended by: texture %lu, stencil %lu, combiner %lu, depth test %lu, pass %lu, "
                     "scene end %lu (per 600 frames); affine sprites without an atlas slot %lu",
                     gStatSplit[SPLIT_TEX], gStatSplit[SPLIT_STENCIL],
                     gStatSplit[SPLIT_KIND], gStatSplit[SPLIT_DEPTH], gStatSplit[SPLIT_PASS], gStatSplit[SPLIT_END],
                     gStatAffOwn);
        memset(gStatSplit, 0, sizeof(gStatSplit));
        gStatAffOwn = 0;
        {
            double f = 600.0 * CPU_TICKS_PER_MSEC;
            Platform_Log("gpu scene setup ms/frame: items %.2f, clear %.2f, regions %.2f, second layer %.2f, "
                         "geometry %.2f; %lu regions, %lu geometry records per frame; geometry per frame: "
                         "%lu item calls, %lu tiled calls walking %lu cell rows, %lu row masks built",
                         gSetupTicks[SETUP_ITEMS] / f, gSetupTicks[SETUP_CLEAR] / f, gSetupTicks[SETUP_REGIONS] / f,
                         gSetupTicks[SETUP_SECOND] / f, gSetupTicks[SETUP_GEOMETRY] / f, gSetupRegions / 600,
                         gSetupGeos / 600, gStatItemQuads / 600, gStatTiledCalls / 600, gStatTiledRows / 600,
                         gStatRowMasks / 600);
            memset(gSetupTicks, 0, sizeof(gSetupTicks));
            gSetupRegions = gSetupGeos = 0;
            gStatItemQuads = gStatTiledCalls = gStatTiledRows = gStatRowMasks = 0;
        }
        Platform_Log("gpu layers: whole layer re-checked %lu times (tiles), %lu (map); cells dropped for a new "
                     "map entry %lu, for a new tile %lu (%lu layer scans) per 600 frames; "
                     "cells checked %lu (%lu for their palette), converted %lu per frame; palette changes "
                     "without conversion %lu per frame (cells, sprites); %lu dark frames, %lu cells converted "
                     "in them", gStatTileChange, gStatMapChange, gStatMapCells, gStatTileCells, gStatTileScans,
                     gStatChecked / 600, gStatPalChange / 600, gStatConverted / 600, gStatPalSkipped / 600,
                     gStatDark, gStatDarkCells);
        gStatDark = gStatDarkCells = 0;
        gStatPalChange = gStatTileChange = gStatMapChange = gStatChecked = gStatConverted = gStatPalSkipped = 0;
        gStatMapCells = gStatTileCells = gStatTileScans = 0;
        gStatTiles = 0;
        gStatFrames = sStatDraws = sStatVerts = 0;
        sStatGpuMs = 0;
    }
    if (gOverflow)
        Platform_Log("gpu: vertex buffer full");
    if (fb)
        Readback(fb);
    else
        gRendered = 1;
    return 1;
}
