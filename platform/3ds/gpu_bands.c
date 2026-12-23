/* 3DS GPU renderer (gpu.c): the scene in two bands for the pixel-art
 * enlargers - the top band is enlarged while the GPU draws the bottom
 * one - and the change map, compared on the GPU. */
#include "gpu_filter.h"

int gBanded;
int gScissorWay = -1;
/* the change map from the GPU (DiffQueue; the cores: DiffChanged) */
static C3D_Tex sPrevScene, sDiffTex, sDiffLinear, sHalfTex;  /* (sDiffLinear: sDiffTex sampled bilinear) */
static C3D_RenderTarget *sDiffTarget, *sHalfTarget;
uint16_t *gDiffMask;         /* DIFF_W x DIFF_ROWS, RGB565, linear */
int gDiffReady;              /* 1 ready, -1 off or not possible */
int gDiffNoMemory;           /* not possible for want of VRAM (3D holds it: StereoRelease) */
int gDiffNow;                /* this frame: the bands compared on the GPU */
int gDiffPrevOk;             /* sPrevScene: the scene of the frame last enlarged */
int gDiffCopied, gDiffMasked;    /* this frame: the scene copied into sPrevScene; bands compared */
int gFiltGpuMask;            /* this frame's enlarging: the blocks from gDiffMask */
int gDiffCheck;              /* this frame: compared by the cores too, the map checked against it */
static int sBandEarly = -1;         /* the queue runs once band 0 is recorded (CVAOS_BAND_EARLY=0: off) */
/* CVAOS_QUEUE_TRACE=1: core 2 traces band 0's queue every banded frame
 * (default off so core 2 stays free for ShiftPreRow pre-copying). */
static int sTraceAlways = -1;
/* the change map against the last scene shifted by the camera's step
 * (ShiftPick; gFiltShift): sPrevScene sampled at the step's offset (the
 * vertex shader's tc1off on unit 1), the difference into sDiff2Tex, halved
 * into sHalfTex's green (map 0 keeps its red) */
static C3D_Tex sDiff2Tex, sDiff2Linear;
static C3D_RenderTarget *sDiff2Target;
int gTc1OffLoc = -1;         /* the vertex shader's tc1off uniform (gpu.c) */
int gShiftReady;             /* 1 ready, -1 off or not possible */
int gShiftNow, gShiftX, gShiftY, gShiftMasked;

/* ---- the scene in two bands (RenderScene) ----
 * citro3d keeps its queue of GX commands stopped while a frame is open
 * (C3D_FrameBegin) and runs it in C3D_FrameEnd. For the bands it runs
 * from FiltBandsGo until FiltBandsEnd, which leaves it as C3D_FrameBegin
 * does: stopped and empty - before anything splits or ends the frame
 * again. FiltBandsGo comes once band 0 is recorded (sBandEarly: the GPU
 * draws it while the CPU records band 1), else once both are
 * (FiltBandsRun); what is added while it runs goes at once, so it must be
 * out of the data cache first (the linear heap cleaned, the command list
 * with GX_CMDLIST_FLUSH). The queue is the first thing in citro3d's context
 * (its internal.h); GxQueueLooksRight checks it. gBandDone[b]: band b is
 * read back once that many commands are done. */
u16 gBandDone[2];
int gBandsQueued, gBandsRun;
int gVertsCleaned, gIdxCleaned;
u64 gBandRunAt, gBandReady[2];

/* ---- banded submission and cache clean ---- */

static int GxQueueLooksRight(void)
{
    gxCmdQueue_s *q = GX_QUEUE;
    return q->entries && q->maxEntries >= 16 && q->maxEntries <= 1024 && q->numEntries <= q->maxEntries
           && q->lastEntry <= q->numEntries;
}

/* For Platform_GpuRender: whether this frame's scene goes in two bands
 * (the enlargers will run on the game picture: as FilterWanted, the
 * enlargers ready, the scissor's way known). */
int FiltBandsWanted(void)
{
    static int checked;
    gBandsQueued = 0;
    if (gScissorWay < 0 || gFiltReady <= 0 || gFiltMode == FILT_MODE_WHOLE || gFiltMode == FILT_MODE_PASSES_WHOLE
        || !FilterWanted(gScreenLayout.gameOnTop ? 0 : 1))
        return 0;
    if (!checked) {
        const char *qt = Dev_Env("CVAOS_QUEUE_TRACE");
        checked = GxQueueLooksRight() ? 1 : -1;
        sBandEarly = EnvOn("CVAOS_BAND_EARLY");
        sTraceAlways = qt && *qt == '1';
        Platform_Log("gpu: the scene in two bands %s; the GPU starts %s; queue trace %s", checked > 0 ? "on" :
                     "off (citro3d's queue not as expected)", sBandEarly ? "once band 0 is recorded" : "once both are",
                     sTraceAlways ? "every frame (CVAOS_QUEUE_TRACE=1)" : "with GPU PASS TIMES only");
    }
    return checked > 0;
}

/* Flush CPU writes (dirty textures plus any newly written scene vertices and
 * indices) by exact address before running or appending to the live GX queue.
 * Each command list split passes GX_CMDLIST_FLUSH so GSP flushes citro3d's
 * own command buffer slice as well. */
void HeapClean(void)
{
    u64 t0 = svcGetSystemTick();

    if (gNumVerts > gVertsCleaned) {
        MarkDirty(gVerts + gVertsCleaned, (size_t)(gNumVerts - gVertsCleaned) * sizeof(struct Vtx));
        gVertsCleaned = gNumVerts;
    }
    if (gNumIdx > gIdxCleaned) {
        MarkDirty(gIdx + gIdxCleaned, (size_t)(gNumIdx - gIdxCleaned) * sizeof(uint16_t));
        gIdxCleaned = gNumIdx;
    }
    CleanDirty();
    gFiltStats.bandTicks[0] += svcGetSystemTick() - t0;
}

/* ---- GPU-computed 2-channel change map ---- */

/* The change map's resources (FilterInit; CVAOS_GPU_DIFF=0: none): two RT
 * x RT RGBA8 textures and the DIFF_W x DIFF_W halved one (VRAM if there is
 * room), two of them targets. */
static int DiffTexInit(C3D_Tex *t, int size)
{
    return C3D_TexInitVRAM(t, size, size, GPU_RGBA8) || C3D_TexInit(t, size, size, GPU_RGBA8);
}

static void ShiftInit(void);

/* Outside a frame, the GPU idle (OutOfFrame): what was made is deleted again
 * when the rest does not fit. A target can be made and another not: citro3d
 * takes only textures in VRAM, and the small halved one may still fit there
 * when sDiffTex went to FCRAM. */
void DiffInit(void)
{
    int prev = 0, diff = 0, half = 0;

    gDiffReady = -1;
    gDiffNoMemory = 0;
    if (!EnvOn("CVAOS_GPU_DIFF") || !gFiltPrev) {
        Platform_Log("gpu: change map from the GPU off");
        return;
    }
    if ((prev = DiffTexInit(&sPrevScene, RT)) && (diff = DiffTexInit(&sDiffTex, RT))
        && (half = DiffTexInit(&sHalfTex, DIFF_W))) {
        sDiffTarget = C3D_RenderTargetCreateFromTex(&sDiffTex, GPU_TEXFACE_2D, 0, -1);
        sHalfTarget = C3D_RenderTargetCreateFromTex(&sHalfTex, GPU_TEXFACE_2D, 0, -1);
        gDiffMask = linearAlloc(DIFF_W * DIFF_ROWS * 2);
    }
    if (!sDiffTarget || !sHalfTarget || !gDiffMask) {
        Platform_Log("gpu: change map: textures %d %d %d, targets %d %d, mask %d (VRAM %lu KiB, linear heap %lu KiB free)",
                     prev, diff, half, sDiffTarget != NULL, sHalfTarget != NULL, gDiffMask != NULL,
                     (unsigned long)vramSpaceFree() >> 10, (unsigned long)linearSpaceFree() >> 10);
        if (sDiffTarget)
            C3D_RenderTargetDelete(sDiffTarget);
        if (sHalfTarget)
            C3D_RenderTargetDelete(sHalfTarget);
        if (gDiffMask)
            linearFree(gDiffMask);
        sDiffTarget = sHalfTarget = NULL;
        gDiffMask = NULL;
        if (half)
            C3D_TexDelete(&sHalfTex);
        if (diff)
            C3D_TexDelete(&sDiffTex);
        if (prev)
            C3D_TexDelete(&sPrevScene);
        gDiffNoMemory = 1;
        Platform_Log("gpu: no memory for the change map from the GPU; the cores compare");
        return;
    }
    C3D_TexSetFilter(&sPrevScene, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&sPrevScene, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    C3D_TexSetWrap(&sDiffTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    sDiffLinear = sDiffTex;     /* the same texels */
    C3D_TexSetFilter(&sDiffLinear, GPU_LINEAR, GPU_LINEAR);
    gDiffReady = 1;
    Platform_Log("gpu: change map from the GPU ready (scene copy in %s)",
                 sPrevScene.data >= (void *)0x1F000000 && sPrevScene.data < (void *)0x1F600000 ? "VRAM" : "FCRAM");
    ShiftInit();
}

/* The combiners for the change map (all six stages; DiffQueue sets stages
 * 1 - 5 back to passing stage 0 on, as the scene and the screens expect).
 * Exact 8-bit operations only: SUBTRACT saturates at 0, ADD at 1, each
 * stage's x4 scale saturates at 1.
 *
 * DiffEnv, one draw (no blending) of |a - b| for a = unit 0, b = unit 1:
 *   stage 0: rgb = (a - b) x4 per channel; alpha = (b.r - a.r) x4
 *   stage 1: rgb = (prev.rgb + prev.alpha) x4; alpha = (b.g - a.g) x4
 *   stage 2: rgb = (prev.rgb + prev.alpha) x4; alpha = (b.b - a.b) x4
 *   stage 3: rgb = (prev.rgb + prev.alpha) x4
 *   stages 4, 5: rgb = prev.rgb x4
 * Each of the six one-sided differences enters an RGB lane at stage 0 (a >
 * b) or through the alpha lane at stages 1 - 3 (b > a) and is then scaled
 * by at least 4^3: a difference of 1 / 255 in any channel ends as 255 in
 * at least one lane, equal texels as 0 in all (no buffer stage or blending).
 *
 * HalfEnv, the 2x2 halving of that (a bilinear sample at the 2x2's corner
 * is the average of the four):
 *   stage 0: rgb = (t.r + t.g) x4; alpha = t.b x4
 *   stage 1: rgb = (prev.rgb + prev.alpha) x4
 *   stage 2: rgb = prev.rgb x4
 * The lanes summed into all three: one full lane of one texel of the four
 * (an average of 255 / 4) gives 255; an average of 1 / 255 still 64. */
static void DiffEnv(void)
{
    static const GPU_TEVOP_A diffA[3] = { GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B };
    C3D_TexEnv *env;
    int i;

    for (i = 0; i < 6; i++) {
        env = C3D_GetTexEnv(i);
        C3D_TexEnvInit(env);
        if (!i) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_SUBTRACT);
        } else if (i < 4) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_ADD);
        }
        if (i < 3) {
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE1, GPU_TEXTURE0, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpAlpha(env, diffA[i], diffA[i], GPU_TEVOP_A_SRC_ALPHA);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_SUBTRACT);
            C3D_TexEnvScale(env, C3D_Alpha, GPU_TEVSCALE_4);
        }
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_4);
    }
}

static void HalfEnv(void)
{
    C3D_TexEnv *env;
    int i;

    for (i = 0; i < 6; i++) {
        env = C3D_GetTexEnv(i);
        C3D_TexEnvInit(env);
        if (!i) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE0, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_G, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_ADD);
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
            C3D_TexEnvScale(env, C3D_Alpha, GPU_TEVSCALE_4);
        } else if (i == 1) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvFunc(env, C3D_RGB, GPU_ADD);
        }
        if (i < 3)
            C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_4);
    }
}

/* Band band's change map (FiltBandQueue, after its read-back): |scene -
 * sPrevScene| over its rows into sDiffTex in one draw (DiffEnv: a
 * difference of 1 / 255 becomes full); with the camera's step the same
 * against sPrevScene at the step's offset into sDiff2Tex (texel (x, y) of
 * the last scene's (x + gShiftX, y + gShiftY), clamped to its edge: the
 * vertex shader adds tc1off to unit 1's coordinates). Neither target reads
 * the other, so no split between them. Then halved into sHalfTex (DIFF_W x
 * DIFF_W, the same quad on a target half the size: a bilinear sample at
 * each 2x2's corner, HalfEnv: full where any of the four was) - map 0 into
 * all channels, map 1 into green only - its rows read back into gDiffMask
 * (RGB565: map 0 in red, map 1 in green); the scene's state set again
 * after (band 1 sets its own anyway). */
static void DiffQueue(int band)
{
    struct TexMap m = { 1, 0, 0, 0, 1, 0, RT, RT, 0, 0 };
    int r0 = band ? FILT_BAND_ROWS : 0, r1 = band ? GBA_H : FILT_BAND_ROWS, first = gNumVerts, i;
    int t0 = band ? DIFF_B1_IN0 / 2 : 0, tn = band ? (GBA_H - DIFF_B1_IN0) / 2 : DIFF_B0_IN / 2, e;

    gQuadUnit = UNIT_BG;
    Quad(0, (float)r0, GBA_W, (float)r1, 0.5f, &m);
    if (gNumVerts != first + 4) {
        gNumVerts = first;
        return;
    }
    for (i = 0; i < 4; i++)
        gVerts[first + i].sel[1] = 1;   /* both units at the same texel */
    CacheStore(gVerts + first, 4 * sizeof(struct Vtx));
    if (gVertsCleaned == first)
        gVertsCleaned = gNumVerts;
    C3D_FrameDrawOn(sDiffTarget);
    C3D_SetViewport(0, 0, RT, RT);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_LightEnvBind(NULL);
    gLightOn = 0;
    C3D_TexBind(0, &gTargetTex);
    C3D_TexBind(1, &sPrevScene);
    C3D_TexBind(2, &gDummyTex);
    gCurOwn = &gDummyTex;
    DiffEnv();
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
    gDraws++;
    if (gShiftNow) {
        C3D_FrameDrawOn(sDiff2Target);
        C3D_SetViewport(0, 0, RT, RT);
        /* u = (x + gShiftX) / RT, v = 1 - (y + gShiftY) / RT (Vertex):
         * exact in the shader's 24-bit floats (|step| <= SHIFT_MAX) */
        C3D_FVUnifSet(GPU_VERTEX_SHADER, gTc1OffLoc, (float)gShiftX / RT, -(float)gShiftY / RT, 0, 0);
        C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, gTc1OffLoc, 0, 0, 0, 0);
        gDraws++;
    }
    /* (the split flushes sDiffTex out of the framebuffer cache before it
     * is sampled) */
    e = GX_QUEUE->numEntries;
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    if (gPassTrace && GX_QUEUE->numEntries > e && e < 64)
        gQtLabelAt[e] = (u8)(gGpuSave * 32 + band * 16 + 9 + 1);
    C3D_FrameDrawOn(sHalfTarget);
    C3D_SetViewport(0, 0, DIFF_W, DIFF_W);
    C3D_TexBind(0, &sDiffLinear);
    HalfEnv();
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
    gDraws++;
    if (gShiftNow) {
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_GREEN);
        C3D_TexBind(0, &sDiff2Linear);
        C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
        gDraws++;
        gShiftMasked |= 1 << band;
    }
    for (i = 1; i < 6; i++)
        C3D_TexEnvInit(C3D_GetTexEnv(i));
    e = GX_QUEUE->numEntries;
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    if (gPassTrace && GX_QUEUE->numEntries > e && e < 64)
        gQtLabelAt[e] = (u8)(gGpuSave * 32 + band * 16 + 9 + 1);
    GX_DisplayTransfer((u32 *)sHalfTex.data + t0 * DIFF_W, GX_BUFFER_DIM(DIFF_W, tn),
                       (u32 *)(gDiffMask + (band ? DIFF_B1_AT : 0) * DIFF_W), GX_BUFFER_DIM(DIFF_W, tn), DIFF_TRANSFER);
    gDiffMasked |= 1 << band;
    C3D_FrameDrawOn(gTarget);
    C3D_SetViewport(0, 0, RT, RT);
    gCurValid = 0;
}

/* The shifted map's resources (DiffInit; CVAOS_GPU_SHIFT=0: none). */
static void ShiftInit(void)
{
    int diff = 0;

    gShiftReady = -1;
    if (!EnvOn("CVAOS_GPU_SHIFT") || !gFiltAltOk || gTc1OffLoc < 0) {
        Platform_Log("gpu: the camera's step reused %s", !gFiltAltOk ? "off (no memory for a second output)"
                     : gTc1OffLoc < 0 ? "off (no tc1off in the vertex shader)" : "off");
        return;
    }
    if ((diff = DiffTexInit(&sDiff2Tex, RT)))
        sDiff2Target = C3D_RenderTargetCreateFromTex(&sDiff2Tex, GPU_TEXFACE_2D, 0, -1);
    if (!sDiff2Target) {
        if (diff)
            C3D_TexDelete(&sDiff2Tex);
        Platform_Log("gpu: no memory for the shifted change map; the camera's step not reused");
        return;
    }
    C3D_TexSetWrap(&sDiff2Tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    sDiff2Linear = sDiff2Tex;
    C3D_TexSetFilter(&sDiff2Linear, GPU_LINEAR, GPU_LINEAR);
    gShiftReady = 1;
    Platform_Log("gpu: the camera's step reused (shifted change map ready)");
}

/* The change map's and the shifted map's resources freed (StereoInit: 3D
 * draws without the enlargers, which use them, and needs their VRAM);
 * DiffInit makes them again in the memory left. Outside a frame, the GPU
 * done with them (StereoInit; the queue of the bands stopped by then). */
void DiffFree(void)
{
    if (gShiftReady > 0) {
        C3D_RenderTargetDelete(sDiff2Target);
        C3D_TexDelete(&sDiff2Tex);
        sDiff2Target = NULL;
    }
    if (gDiffReady > 0) {
        C3D_RenderTargetDelete(sDiffTarget);
        C3D_RenderTargetDelete(sHalfTarget);
        linearFree(gDiffMask);
        C3D_TexDelete(&sHalfTex);
        C3D_TexDelete(&sDiffTex);
        C3D_TexDelete(&sPrevScene);
        sDiffTarget = sHalfTarget = NULL;
        gDiffMask = NULL;
    }
    gShiftReady = gDiffReady = -1;
    gDiffPrevOk = 0;
}

/* ---- band queue control ---- */

/* The queue runs from here (the data cache cleaned first). Core 2 watches
 * it only for GPU PASS TIMES or CVAOS_QUEUE_TRACE=1 (sTraceAlways); otherwise
 * it stays on what it was woken for (FiltBandQueue, ShiftPrePlan: spinning
 * in WorkerIdle, the camera's step copied ahead) and takes the enlarging
 * job the moment FilterBands hands it over. */
static void FiltBandsGo(void)
{
    int trace = gPassTrace || sTraceAlways > 0;

    HeapClean();
    gBandRunAt = svcGetSystemTick();
    gBandReady[0] = gBandReady[1] = 0;
    gBandsRun = 1;
    if (trace)
        QueueTraceStart(gBandDone[gPassTrace ? 1 : 0], gPassTrace ? 1 : 0);
    gQtStart = svcGetSystemTick();
    gxCmdQueueRun(GX_QUEUE);
    if (trace)
        QueueTraceGo();
}

/* For RenderScene: band band drawn (scissor off again) - its drawing a
 * command list of its own, then its picture rows read back into gFiltIn
 * (whole tile rows: FILT_BAND_ROWS a multiple of 8), its change map
 * (gDiffNow), after band 1 the scene copied for the next frame's. */
void FiltBandQueue(int band)
{
    int r0 = band ? FILT_BAND_ROWS : 0, r1 = band ? GBA_H : FILT_BAND_ROWS, e = GX_QUEUE->numEntries;

    if (gBandsRun)      /* (sBandEarly: band 1 goes at once) */
        HeapClean();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    if (gPassTrace && GX_QUEUE->numEntries > e && e < 64)
        gQtLabelAt[e] = (u8)(gGpuSave * 32 + band * 16 + 8 + 1);
    GX_DisplayTransfer((u32 *)gTargetTex.data + r0 * RT, GX_BUFFER_DIM(RT, r1 - r0), (u32 *)(gFiltIn + r0 * RT),
                       GX_BUFFER_DIM(RT, r1 - r0), FILT_TRANSFER);
    if (gDiffNow)
        DiffQueue(band);
    gBandDone[band] = GX_QUEUE->numEntries;
    if (band && gDiffReady > 0) {
        /* this scene for the next frame's change map (rows 0 .. GBA_H - 1:
         * whole tile rows of 8 x RT texels) */
        GX_TextureCopy((u32 *)gTargetTex.data, GX_BUFFER_DIM(RT * 8 * 4 / 16, 0), (u32 *)sPrevScene.data,
                       GX_BUFFER_DIM(RT * 8 * 4 / 16, 0), GBA_H * RT * 4, GX_TRANSFER_RAW_COPY(1));
        gDiffCopied = 1;
    }
    gBandsQueued |= 1 << band;
    if (!band && !gPassTrace)
        WorkersWake(FiltPartsWanted());    /* (core 2 there before band 0) */
    if (!band && sBandEarly && !gPassTrace)
        FiltBandsGo();
}

/* Both bands recorded (and the vertices cleaned): the queue runs unless it
 * does already (sBandEarly). */
void FiltBandsRun(void)
{
    if (gBandsQueued != 3) {    /* (no scene drawn: GPU_EXP_NO_SCENE) */
        gBanded = 0;
        return;
    }
    if (!gBandsRun)
        FiltBandsGo();
}

/* Until band band is read back (0: gave up after FILT_BAND_TIMEOUT_MS). */
int FiltBandWait(int band)
{
    volatile u16 *done = &GX_QUEUE->lastEntry;
    u64 t0 = svcGetSystemTick();
    unsigned spins = 0;

    /* (the clock - a system call - every 256 rounds only) */
    while (*done < gBandDone[band]) {
        SpinPause();
        if (!(++spins & 255) && svcGetSystemTick() - t0 > (u64)FILT_BAND_TIMEOUT_MS * CPU_TICKS_PER_MSEC)
            return 0;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return 1;
}

/* The queue as C3D_FrameBegin leaves it, once it has done what it has. */
void FiltBandsEnd(void)
{
    __atomic_store_n(&gPreLive, 0, __ATOMIC_SEQ_CST);
    WorkersCalm();
    QueueTraceEnd();
    if (!gBandsRun)
        return;
    gxCmdQueueWait(GX_QUEUE, -1);
    gxCmdQueueStop(GX_QUEUE);
    gxCmdQueueClear(GX_QUEUE);
    gBandsRun = 0;
}
