/* 3DS GPU renderer (gpu.c): the pixel-art enlargers (SCALE2X, XBR, MMPX)
 * on the CPU cores of a New 3DS. The cores take the rows of a frame in small
 * pieces, whichever core is free first. Only the 4x4 blocks that changed
 * since the last frame are enlarged; when the camera moved, the picture
 * enlarged last is copied, shifted by the camera's step. */
#include "gpu_filter.h"

const char *const gFiltNames[FILTER_COUNT] = { "SHARP", "PIXEL", "SMOOTH", "SCALE2X", "XBR", "MMPX" };
const char *const gFiltModeNames[FILT_MODES] = {
    "cores 0 and 2, scene in two bands", "cores 0 and 2, whole scene first",
    "this core alone, two bands, the GPU's time per pass", "cores 0 and 2, whole scene first, the GPU's time per pass",
    "cores 0 and 2, two bands, every block every frame", "cores 0, 2 and 3, scene in two bands",
    "this core alone, two bands", "cores 0 and 2 into a spare buffer (picture frozen), two bands" };
const char *const gFiltModeShort[FILT_MODES] = {
    "BANDS", "WHOLE SCENE", "GPU PASS TIMES: BANDS", "GPU PASS TIMES: WHOLE", "NO REUSE", "CORE 3 TOO", "ONE CORE",
    "SPARE BUFFER (FROZEN)" };

/* tick when the scene was handed to the GPU (the early split) */
u64 gSceneHanded;
#ifdef CVAOS_DEV
int gFiltMode;
uint16_t *gFiltSpare;               /* FILT_MODE_SPARE: the texture's size, linear heap */
#endif
static volatile u64 sFiltW0[FILT_PARTS], sFiltW1[FILT_PARTS];  /* per thread: start and end of its part */
static int sFiltPrevRan;            /* the frame before was enlarged too */
int gFiltLast;                      /* the filter of the last enlarging */

/* ---- enlarger buffers and read-back cache ----
 * On New 3DS, CPU pixel-art enlargers (SCALE2X, XBR, MMPX) read the rendered
 * scene back into linear memory as RGB565 and write doubled 2x2 pixel blocks
 * directly into a 512x512 Morton-tiled RGB565 texture (linearly scaled to
 * the LCD). Cores 0 and 2 (optionally core 3) claim 4-row block units
 * dynamically (FiltClaim), each managing its own L1 cache invalidation and
 * cleaning. Falls back to SHARP in 3D or at Old 3DS speed. */
C3D_Tex gFiltTex;            /* the doubled picture */
uint16_t *gFiltIn;           /* the scene target read back: RT x RT, RGB565, linear */
/* Only what changed (FiltRows): the read-back of the picture enlarged last
 * (gFiltIn and it swap in FilterDone) and whether gFiltTex holds it
 * enlarged by sFiltPrevKind - then a frame enlarges only the 4x4 blocks
 * of source pixels that differ from it, or next to one that does
 * (Filter2x_Changed); a standing room (Manticore's) changes in a few. */
uint16_t *gFiltPrev;
static int sFiltPrevOk, sFiltPrevKind;
static int sFiltReuse;              /* this frame: only the changed blocks */
volatile int gFiltBad;              /* this frame: a band's read-back given up (the picture not known) */
static uint64_t sFiltMask[FILT_PARTS][GBA_H / 4];  /* per part: the blocks to enlarge (by source block row) */
/* Per part: the read-back buffer whose rows its core took out of its
 * cache after the GPU last wrote it (whole: both bands), so that it need
 * not again as gFiltPrev (the GPU does not write that one); sInvalBits:
 * this frame's bands of gFiltIn so far. */
static uint16_t *sInvalFor[FILT_PARTS];
static int sInvalBits[FILT_PARTS];
typedef char DiffRowsFit[DIFF_B0_IN % 16 == 0 && (GBA_H - DIFF_B1_IN0) % 16 == 0 && DIFF_B0_IN <= RT
                         && GBA_W / 2 <= DIFF_W && DIFF_B1_IN0 / 2 + (GBA_H - DIFF_B1_IN0) / 2 <= DIFF_W
                         && DIFF_W % 8 == 0 ? 1 : -1];
static uint32_t sFiltOx[GBA_W], sFiltOy[GBA_H];
int gFiltReady;              /* 0 not tried, 1 ready, -1 not possible */
int gFiltered;               /* this frame's game picture is gFiltTex */
int gFiltKind;
float gFiltLastMs;           /* the last enlarging, ms (the status line) */
/* parts 1 (core 2) and 2 (core 3) of the rows: the helper threads */
typedef char FiltPartsFit[WORKER_PARTS <= FILT_PARTS ? 1 : -1];
int gFiltParts = 1;                 /* this frame's parts (FiltPrepare) */

/* Where this frame's doubled picture goes (FILT_MODE_*). */
uint16_t *FiltBase(void)
{
#ifdef CVAOS_DEV
    if (gFiltMode == FILT_MODE_SPARE && gFiltSpare)
        return gFiltSpare;
#endif
    return (uint16_t *)gFiltTex.data;
}

/* Whether gFiltTex holds the last picture enlarged by filter kind and that
 * picture's read-back is kept: then only what changed has to be enlarged. */
int FiltHolds(int kind)
{
    return gFiltPrev && sFiltPrevOk && sFiltPrevKind == kind && FiltBase() == (uint16_t *)gFiltTex.data
           && gFiltMode != FILT_MODE_NO_REUSE;
}

/* o: every block of the doubled picture, at base in the texture's layout. */
void FiltOutput(struct Filter2xOut *o, uint16_t *base)
{
    o->base = base;
    o->ox = sFiltOx;
    o->oy = sFiltOy;
    o->d1 = 1;
    o->d2 = 2;
    o->d3 = 3;
    o->changed = NULL;
}

static volatile int sFiltRowsNow[FILT_PARTS];   /* this frame's rows, per part */
static volatile int sFiltBandsNow;  /* this frame's rows: as the bands come (FiltShare) */
uint64_t gFiltWritten[FILT_PARTS];      /* this frame, per part: block rows written (bit y / 4) */
/* this frame, per part and block row: the blocks written (FiltCleanRows
 * cleans from the first to the last, not the whole texture row) */
uint64_t gFiltCols[FILT_PARTS][FILT_UNITS];

/* Invalidate read-back rows [r0, r1) from this core's L1 cache. With the
 * GPU change map active, decodes the band's map once (shared across cores)
 * and narrows invalidation to the exact row bounds needed by changed blocks
 * (FiltBandReads). Otherwise invalidates gFiltPrev if not already clean for
 * this core. */
static void FiltInvalidateBand(int part, int r0, int r1)
{
    u64 t0 = svcGetSystemTick();
    int lo = r0, hi = r1, whole = 1;

    if (gFiltGpuMask) {
        if (!r0)
            DiffDecodeBand(0);
        if (r1 > FILT_BAND_ROWS)
            DiffDecodeBand(1);
        if (!gDiffCheck && (r0 == 0 || r0 == FILT_BAND_ROWS) && r1 - r0 < GBA_H) {
            whole = 0;
            if (!FiltBandReads(r0 ? 1 : 0, &lo, &hi))
                lo = hi = 0;
        }
    }
    if (hi > lo)
        CacheInvalidate(gFiltIn + lo * RT, (size_t)(hi - lo) * RT * 2);
    if (sFiltReuse && ((!gFiltGpuMask && sInvalFor[part] != gFiltPrev) || gDiffCheck))
        CacheInvalidate(gFiltPrev + r0 * RT, (size_t)(r1 - r0) * RT * 2);
    if (!r0)
        sInvalBits[part] = 0;
    if (whole)
        sInvalBits[part] |= (!r0 ? 1 : 0) | (r1 == GBA_H ? 2 : 0);
    else
        sInvalFor[part] = NULL;     /* (it may name this buffer from a frame before the GPU wrote it again) */
    if (sInvalBits[part] == 3)
        sInvalFor[part] = gFiltIn;
    gFiltStats.part[part].invalidate += svcGetSystemTick() - t0;
}

/* A check frame (gDiffCheck): the cores compare too; what the map missed
 * or has beyond is counted, the blocks enlarged are both. */
static void DiffCheck(int part, int y0, int y1)
{
    uint64_t c[GBA_H / 4], *m = sFiltMask[part];
    int a;

    Filter2x_Changed(gFiltIn, gFiltPrev, RT, GBA_W, GBA_H, y0, y1, c);
    for (a = y0 / 4; a < y1 / 4; a++) {
        gFiltStats.part[part].diffMissed += (unsigned long)__builtin_popcountll(c[a] & ~m[a]);
        gFiltStats.part[part].diffExtra += (unsigned long)__builtin_popcountll(m[a] & ~c[a]);
        m[a] |= c[a];
    }
}

/* Enlarges source rows y0 .. y1 - 1 (multiples of 4: whole tile rows of the
 * texture, no cache line shared with another core's rows) on the core of
 * part part (parts 0, 1, 2: cores 0, 2, 3). Its cache is kept in step around this: the
 * read-back rows are invalidated once per band before (FiltInvalidateBand),
 * the texture rows written are cleaned after (FiltCleanWritten). */
static void FiltRows(int part, int y0, int y1)
{
    struct Filter2xOut o;
    int a;
    u64 t0 = svcGetSystemTick(), t1, t2;

    FiltOutput(&o, FiltBase());
    if (sFiltReuse) {
        unsigned long n = 0;
        if (gFiltGpuMask) {
            DiffChanged(y0, y1, sFiltMask[part], 0);
            if (gDiffCheck)
                DiffCheck(part, y0, y1);
            if (gFiltShift)
                ShiftRows(part, y0, y1, sFiltMask[part]);
        } else {
            Filter2x_Changed(gFiltIn, gFiltPrev, RT, GBA_W, GBA_H, y0, y1, sFiltMask[part]);
        }
        o.changed = sFiltMask[part];
        for (a = y0 / 4; a < y1 / 4; a++) {
            n += (unsigned long)__builtin_popcountll(o.changed[a]);
            FiltWrote(part, a, o.changed[a]);
        }
        gFiltStats.part[part].blocks += n;
        gFiltStats.part[part].blocksOf += (unsigned long)(y1 - y0) / 4 * (GBA_W / 4);
    } else {
        for (a = y0 / 4; a < y1 / 4; a++)
            FiltWrote(part, a, FILT_COLS_ALL);
    }
    t1 = svcGetSystemTick();
    Filter2x_Rows(gFiltKind, part, gFiltIn, RT, GBA_W, GBA_H, y0, y1, &o);
    t2 = svcGetSystemTick();
    gFiltStats.part[part].compare += t1 - t0;
    gFiltStats.part[part].enlarge += t2 - t1;
    if (gFiltShift && gDiffCheck)
        ShiftVerify(part, y0, y1);
    sFiltRowsNow[part] += y1 - y0;
    gFiltStats.part[part].pieces++;
}

/* ---- output cache cleaning ---- */

/* The blocks part wrote in block row a (all, if that is not known). */
static uint64_t RowCols(int part, int a, uint64_t pre)
{
    uint64_t c = gFiltCols[part][a] | (pre >> a & 1 ? gShiftCols : 0);

    return c ? c : FILT_COLS_ALL;
}

/* Clean texture block rows w written by part (including pre-copied rows pre),
 * bounded by the first and last modified block column in each contiguous run
 * to avoid cleaning untouched columns. */
static void FiltCleanRows(int part, uint64_t w, uint64_t pre)
{
    uint16_t *base = FiltBase();
    int a, b, lo, hi;

    for (a = 0; a < FILT_UNITS; a = b) {
        if (!(w >> a & 1)) {
            b = a + 1;
            continue;
        }
        for (b = a; b < FILT_UNITS && (w >> b & 1); b++)
            ;
        lo = __builtin_ctzll(RowCols(part, a, pre));
        hi = 63 - __builtin_clzll(RowCols(part, b - 1, pre));
        CacheStore(base + (size_t)a * (FILT_W / 8) * 64 + (size_t)lo * 64,
                   ((size_t)(b - 1 - a) * (FILT_W / 8) + (size_t)(hi + 1 - lo)) * 128);
    }
}

/* The texture rows part wrote this frame out of its core's cache, in runs
 * of block rows (with sFiltReuse only those with a block enlarged), and
 * those it copied ahead. */
static void FiltCleanWritten(int part)
{
    u64 t0 = svcGetSystemTick();
    uint64_t pre = ShiftPreTake(part, ~(uint64_t)0);

    FiltCleanRows(part, gFiltWritten[part] | pre, pre);
    gFiltStats.part[part].clean += svcGetSystemTick() - t0;
}

/* ---- dynamic work-stealing row scheduler ----
 * Cores claim 4-row block units dynamically from sFiltFree rather than using
 * fixed splits, so scheduling jitter on one core does not stall the frame.
 * Each core advances its own directional front (keeping Filter2x_Rows'
 * sliding row buffers warm) and takes a quarter of the remaining free run
 * (1..FILT_PIECE_MAX units): coarse early, fine at the tail so cores finish
 * together. */
#define FILT_PIECE_MAX 6
static LightLock sFiltClaimLock;
static uint64_t sFiltFree;
static struct { int next, dir; } sFiltFront[FILT_PARTS];  /* dir 1: down from unit next; -1: up from next - 1 */

/* A piece of units u0 .. u1 - 1 for part (slot: its place there for a new
 * front): source rows *y0 .. *y1 - 1; 0 when none is left. */
static int FiltClaim(int part, int u0, int u1, int slot, int *y0, int *y1)
{
    uint64_t free;
    int a = 0, n = 0, dir = 1, len, s;

    LightLock_Lock(&sFiltClaimLock);
    free = sFiltFree & UnitMask(u0, u1);
    if (free) {
        int nx = sFiltFront[part].next, d = sFiltFront[part].dir, mid = (u0 + u1) / 2;
        if (d > 0 && nx >= u0 && nx < u1 && (free >> nx & 1)) {
            a = nx;
        } else if (d < 0 && nx - 1 >= u0 && nx <= u1 && (free >> (nx - 1) & 1)) {
            a = nx - 1;
            dir = -1;
        } else {
            switch (slot & 3) {
            case 0: a = u0; break;
            case 1: a = u1 - 1, dir = -1; break;
            case 2: a = mid; break;
            default: a = mid - 1, dir = -1; break;
            }
            if (!(free >> a & 1)) {     /* the middle of the longest free run */
                int best = 0, at = u0, u = u0, e;
                while (u < u1) {
                    if (!(free >> u & 1)) {
                        u++;
                        continue;
                    }
                    for (e = u; e < u1 && (free >> e & 1); e++)
                        ;
                    if (e - u > best)
                        best = e - u, at = u;
                    u = e;
                }
                a = at + best / 2;
                dir = 1;
            }
            gFiltStats.part[part].fronts++;
        }
        for (len = 0, s = a; s >= u0 && s < u1 && (free >> s & 1); s += dir)
            len++;
        n = (len + 3) / 4;      /* (1 .. len) */
        if (n > FILT_PIECE_MAX)
            n = FILT_PIECE_MAX;
        if (dir > 0) {
            *y0 = a * 4;
            *y1 = (a + n) * 4;
            sFiltFront[part].next = a + n;
        } else {
            *y0 = (a - n + 1) * 4;
            *y1 = (a + 1) * 4;
            sFiltFront[part].next = a - n + 1;
        }
        sFiltFront[part].dir = dir;
        sFiltFree &= ~UnitMask(*y0 / 4, *y1 / 4);
    }
    LightLock_Unlock(&sFiltClaimLock);
    return n;
}

/* Number of cores sharing the enlarging (core 0 + helper threads). */
int FiltPartsWanted(void)
{
    int n = 1 + gWorkers;

    if (gFiltMode == FILT_MODE_ONE_CORE || gFiltMode == FILT_MODE_PASSES)
        n = 1;
    else if (gFiltMode != FILT_MODE_CORE3 && n > 2)
        n = 2;
    return n;
}

/* Prepare per-frame scheduler state, reuse/shift flags, and diff-map sync. */
static void FiltPrepare(int bands)
{
    int p;

    gFiltParts = FiltPartsWanted();
    for (p = 0; p < FILT_PARTS; p++) {
        sFiltRowsNow[p] = 0;
        gFiltWritten[p] = 0;
        sFiltFront[p].dir = 0;
    }
    memset(gFiltCols, 0, sizeof(gFiltCols));
    sFiltFree = UnitMask(0, FILT_UNITS);
    sFiltBandsNow = bands;
    /* only the changed blocks, if the texture holds the last picture; which
     * they are says the GPU's change map, else the cores compare */
    sFiltReuse = FiltHolds(gFiltKind);
    gFiltGpuMask = sFiltReuse && bands && gDiffNow && gDiffMasked == 3;
    ShiftBegin(gFiltGpuMask);
    {
        /* CVAOS_DIFF_CHECK=N: verify GPU change map against CPU compare every
         * N frames (off by default due to full-block check overhead). */
        static unsigned n;
        static int every = -1;
        if (every < 0) {
            const char *e = Dev_Env("CVAOS_DIFF_CHECK");
            every = e && atoi(e) > 0 ? atoi(e) : 0;
        }
        gDiffCheck = every && gFiltGpuMask && !(++n % (unsigned)every);
        gFiltStats.diffChecks += (unsigned long)gDiffCheck;
    }
    /* a part not running: its core does not take this frame's read-back
     * out of its cache */
    for (p = gFiltParts; p < FILT_PARTS; p++)
        sInvalFor[p] = NULL;
    sFiltPrevOk = 0;
    gFiltBad = 0;
}

/* The parts' numbers of this frame: the enlarging started at t, this
 * core's part ended at tm (the threads': sFiltW0/sFiltW1). */
static void FiltPartsCount(u64 t, u64 tm)
{
    u64 end[FILT_PARTS], last = tm;
    int p;

    for (p = 0; p < gFiltParts; p++) {
        end[p] = p ? sFiltW1[p] : tm;
        if (end[p] > last)
            last = end[p];
        if (p) {
            gFiltStats.part[p].work += sFiltW1[p] - sFiltW0[p];
            gFiltStats.part[p].start += sFiltW0[p] > t ? sFiltW0[p] - t : 0;
        }
        gFiltStats.part[p].rows += (unsigned long)sFiltRowsNow[p];
    }
    for (p = 0; p < gFiltParts; p++) {
        gFiltStats.part[p].idle += last - end[p];
        gFiltStats.part[p].last += end[p] == last;
    }
}

/* ms of thread p's share this frame (0: not in it) */
static double FiltThreadMs(int p)
{
    return p < gFiltParts ? (double)(sFiltW1[p] - sFiltW0[p]) / CPU_TICKS_PER_MSEC : 0;
}

/* ---- overlapped early screen presentation ----
 * Submits screen drawing into the active GX queue while CPU cores upscale so
 * the GPU does not sit idle: EarlyPanel runs at upscale start, and EarlyTop
 * submits the game top band once all cores finish and clean band 0.
 * CVAOS_EARLY_SCREEN=0 disables. */
int gEarlyOn = -1;
int gEarlyGame = -1, gEarlyPanelScr = -1;    /* this frame: the screens that may go early */
int gEarlyTopDone, gEarlyPanelDone;
volatile int gBand0Parts;    /* parts done with band 0 (and its rows cleaned) */
int gPresPic[2], gPresPanel[2], gPresMode[2];
int gGameY0 = -100000, gGameY1 = 100000;    /* PresentGame: the picture's screen rows only */
int gEarlySet = -1;           /* the framebuffer set EarlyPanel claimed (-1 none) */
u32 *gEarlyFb[2];

/* Part part done with band 0: the texture rows it wrote there (and the
 * camera's step copied ahead) cleaned now. */
static void FiltBand0Done(int part)
{
    uint64_t band0 = UnitMask(0, FILT_TOP / 4), pre = ShiftPreTake(part, band0);

    FiltCleanRows(part, (gFiltWritten[part] & band0) | pre, pre);
    gFiltWritten[part] &= ~band0;
    __atomic_add_fetch(&gBand0Parts, 1, __ATOMIC_SEQ_CST);
}

/* This core, between its pieces: the game picture's top part to the GPU
 * once all parts are done with band 0. */
static void EarlyTopMaybe(void)
{
    if (gEarlyGame >= 0 && !gEarlyTopDone && __atomic_load_n(&gBand0Parts, __ATOMIC_SEQ_CST) >= gFiltParts)
        EarlyTop();
}

/* Per-core enlarging worker: claims band 0 rows once read back, cleans band 0
 * for EarlyTop, then claims band 1 rows (or the full frame when unbanded),
 * and cleans all written texture rows before returning. */
static void FiltShare(int part)
{
    u64 t;
    int y0, y1;

    if (sFiltBandsNow) {
        /* the camera's step copied ahead while band 0 is drawn */
        while (*(volatile u16 *)&GX_QUEUE->lastEntry < gBandDone[0] && ShiftPreRow(part))
            ;
        if (!FiltBandWait(0))
            gFiltStats.bandTimeouts++, gFiltBad = 1;
        if (!part)
            gBandReady[0] = svcGetSystemTick();
        FiltInvalidateBand(part, 0, FILT_BAND_ROWS);
        while (FiltClaim(part, 0, FILT_TOP / 4, part, &y0, &y1))
            FiltRows(part, y0, y1);
        if (gEarlyGame >= 0)
            FiltBand0Done(part);
        if (!part)
            EarlyTopMaybe();
        t = svcGetSystemTick();
        if (!FiltBandWait(1))
            gFiltStats.bandTimeouts++, gFiltBad = 1;
        if (!part)
            gBandReady[1] = svcGetSystemTick();
        gFiltStats.part[part].bandWaited += svcGetSystemTick() - t;
        FiltInvalidateBand(part, FILT_BAND_ROWS, GBA_H);
        /* band 1: this core from the bottom, core 2 from the top */
        while (FiltClaim(part, FILT_TOP / 4, FILT_UNITS, part < 2 ? part ^ 1 : part, &y0, &y1)) {
            FiltRows(part, y0, y1);
            if (!part)
                EarlyTopMaybe();
        }
    } else {
        FiltInvalidateBand(part, 0, GBA_H);
        while (FiltClaim(part, 0, FILT_UNITS, part, &y0, &y1))
            FiltRows(part, y0, y1);
    }
    FiltCleanWritten(part);
}

/* ---- initialization and the frame ---- */

/* A helper thread's part of the enlarging (WorkersGo). */
static void FiltJob(int part)
{
    sFiltW0[part] = svcGetSystemTick();
    FiltShare(part);
    sFiltW1[part] = svcGetSystemTick();
}

static int FilterInit(void)
{
    static const uint8_t kx[4] = { 0, 4, 16, 20 }, ky[4] = { 0, 8, 32, 40 };  /* Morton, even x / y */
    int i;

    if (!C3D_TexInit(&gFiltTex, FILT_W, FILT_W, GPU_RGB565)) {
        Platform_Log("gpu: no memory for the enlarger's texture; SHARP");
        return 0;
    }
    if (!(gFiltIn = linearAlloc(RT * RT * 2))) {
        C3D_TexDelete(&gFiltTex);
        Platform_Log("gpu: no memory for the enlarger's read-back; SHARP");
        return 0;
    }
    if (!(gFiltPrev = linearAlloc(RT * RT * 2)))
        Platform_Log("gpu: no memory for the enlarger's second read-back; every block every frame");
    ShiftOutputInit();
    /* out of the frame the screens are being recorded in: DiffInit deletes
     * the render targets it made when the rest does not fit (3D up since the
     * start holds the VRAM), and citro3d panics on that inside a frame. */
    OutOfFrame();
    DiffInit();
    C3D_FrameBegin(0);
    memset(gFiltTex.data, 0, FILT_W * FILT_W * 2);
    CacheStore(gFiltTex.data, FILT_W * FILT_W * 2);
    LightLock_Init(&sFiltClaimLock);
    C3D_TexSetFilter(&gFiltTex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&gFiltTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    /* source pixel (x, y) -> texel (2x, 2y): tile (x / 4, y / 4) */
    for (i = 0; i < GBA_W; i++)
        sFiltOx[i] = (uint32_t)(i / 4) * 64 + kx[i & 3];
    for (i = 0; i < GBA_H; i++)
        sFiltOy[i] = (uint32_t)(i / 4) * (FILT_W / 8) * 64 + ky[i & 3];
    Filter2x_Prepare(FILTER_XBR);   /* (made at the start already: gpu.c) */
    Platform_Log("gpu: pixel-art enlargers ready (%d core(s) share the rows; linear heap %lu KiB free)",
                 gWorkers ? 2 : 1, (unsigned long)linearSpaceFree() >> 10);
    return 1;
}

static void FilterDone(u64 t0, u64 t1, u64 t2, u64 t3);
static int FilterBands(u64 t0);

/* The frame's scene to the GPU, its picture read back and doubled into
 * gFiltTex by the enlarger chosen in OPTIONS. Returns 0 when that is not
 * possible (then SHARP is shown). */
int FilterGame(void)
{
    u64 t0, t1, t2, t3;

    if (!gFiltReady)
        gFiltReady = FilterInit() ? 1 : -1;
    if (gFiltReady < 0)
        return 0;
    if (gFiltStats.frames && gFiltLast != gOptions.filter)
        FiltStatsLog("the filter changes");
    gFiltKind = gOptions.filter;
    Filter2x_Prepare(gFiltKind);
    t0 = svcGetSystemTick();
    if (gBandsRun)
        return FilterBands(t0);
    if (gPassTrace) {
        int e = GX_QUEUE->numEntries;
        C3D_FrameSplit(0);
        if (GX_QUEUE->numEntries > e && e < 64)
            gQtLabelAt[e] = (u8)(gGpuSave * 32 + 8 + 1);
        QueueTraceStart(GX_QUEUE->numEntries, 2);
        gQtStart = svcGetSystemTick();
    }
    C3D_FrameEnd(0);            /* the scene to the GPU */
    if (gPassTrace) {
        QueueTraceGo();
        QueueTraceAt(0, 0);     /* (this core is here before the run) */
        QueueTraceEnd();        /* (before the begin clears the queue) */
    }
    C3D_FrameBegin(0);          /* waits for it */
    t1 = svcGetSystemTick();
    /* queued while the frame is open, run by the end of this empty frame,
     * waited for by the next begin (citro3d's queue: no stale wait) */
    GX_DisplayTransfer((u32 *)gTargetTex.data, GX_BUFFER_DIM(RT, RT), (u32 *)gFiltIn, GX_BUFFER_DIM(RT, RT),
                       FILT_TRANSFER);
    C3D_FrameEnd(0);
    C3D_FrameBegin(0);
    t2 = svcGetSystemTick();
    if (gSceneHanded && gSceneHanded < t0) {
        gFiltStats.beforeWait += t0 - gSceneHanded;
        gFiltStats.sceneGpu += t1 - gSceneHanded;
    }
    Filter2x_Begin();
    FiltPrepare(0);
    {
        u64 tm;
        WorkersGo(FiltJob, gFiltParts);
        FiltShare(0);
        tm = svcGetSystemTick();
        WorkersWait(gFiltParts);
        t3 = svcGetSystemTick();
        gFiltStats.mine += tm - t2;
        gFiltStats.waitThreads += t3 - tm;
        FiltPartsCount(t2, tm);
        if ((double)(t3 - t2) / CPU_TICKS_PER_MSEC > FILT_SLOW_MS && gFiltStats.slow++ < 4)
            Platform_Log("gpu: slow enlarging %s %.2f ms: this core %.2f, core 2 %.2f, core 3 %.2f, waited %.2f; "
                         "rows %d / %d / %d; frame before %s, status text %s", gFiltNames[gFiltKind],
                         (double)(t3 - t2) / CPU_TICKS_PER_MSEC, (double)(tm - t2) / CPU_TICKS_PER_MSEC,
                         FiltThreadMs(1), FiltThreadMs(2), (double)(t3 - tm) / CPU_TICKS_PER_MSEC,
                         sFiltRowsNow[0], sFiltRowsNow[1], sFiltRowsNow[2], sFiltPrevRan ? "enlarged" : "not",
                         gOsdLines > 0 ? "shown" : "hidden");
    }
    FilterDone(t0, t1, t2, t3);
    return 1;
}

/* The numbers of an enlarging: started at t0, the scene there at t1, read
 * back at t2, enlarged at t3. */
static void FilterDone(u64 t0, u64 t1, u64 t2, u64 t3)
{
    sFiltPrevRan = 1;
    gFiltStats.wait += t1 - t0;
    gFiltStats.readBack += t2 - t1;
    gFiltStats.enlarge += t3 - t2;
    if (t3 - t2 > gFiltStats.enlargeMax)
        gFiltStats.enlargeMax = t3 - t2;
    gFiltStats.frames++;
    gFiltLast = gFiltKind;
    gFiltLastMs = (float)((double)(t3 - t2) / CPU_TICKS_PER_MSEC);
#ifdef CVAOS_DEV
    FiltDiag();             /* (on gFiltIn: before the swap) */
#endif
    gFiltStats.reused += (unsigned long)sFiltReuse;
    if (sFiltReuse) {
        gFiltStats.diffUsed += (unsigned long)gFiltGpuMask;
        gFiltStats.diffCpu += (unsigned long)!gFiltGpuMask;
    }
    /* the next frame's change map: against this scene, if it was copied */
    gDiffPrevOk = gDiffCopied && !gFiltBad;
    if (gFiltBad)       /* a read-back given up: the GPU may write it still */
        memset(sInvalFor, 0, sizeof(sInvalFor));
    if (gFiltPrev) {
        uint16_t *t = gFiltIn;
        gFiltIn = gFiltPrev;    /* the next read-back goes into the older one */
        gFiltPrev = t;
        sFiltPrevOk = !gFiltBad && FiltBase() == (uint16_t *)gFiltTex.data;
        sFiltPrevKind = gFiltKind;
    }
}

/* FilterGame with the scene in two bands (FiltBandsRun), from t0: both
 * cores start on the top half once band 0 is read back, while the GPU
 * draws band 1. In the numbers: the scene there = band 0 read back, read
 * back = band 1 after it, enlarged = the end. */
static int FilterBands(u64 t0)
{
    u64 tm, t3;

    QueueTraceAt(t0, GX_QUEUE->lastEntry >= gBandDone[0]);
    if (!gPassTrace)
        QueueTraceEnd();
    Filter2x_Begin();
    FiltPrepare(1);
    WorkersGo(FiltJob, gFiltParts);
    if (gEarlyPanelScr >= 0)
        EarlyPanel();
    FiltShare(0);
    tm = svcGetSystemTick();
    WorkersWait(gFiltParts);
    t3 = svcGetSystemTick();
    sFiltBandsNow = 0;
    FiltBandsEnd();
    if (gSceneHanded && gSceneHanded < t0) {
        gFiltStats.beforeWait += t0 - gSceneHanded;
        gFiltStats.sceneGpu += gBandReady[1] - gSceneHanded;
    }
    gFiltStats.bandTicks[1] += gBandReady[0] - gBandRunAt;
    gFiltStats.bandTicks[2] += gBandReady[1] - gBandReady[0];
    gFiltStats.mine += tm - gBandReady[0];
    gFiltStats.waitThreads += t3 - tm;
    FiltPartsCount(t0, tm);
    if ((double)(t3 - gBandReady[0]) / CPU_TICKS_PER_MSEC > FILT_SLOW_MS && gFiltStats.slow++ < 4)
        Platform_Log("gpu: slow enlarging %s in bands %.2f ms: band 0 read back %.2f ms after the queue ran (%.2f "
                     "after this core came), band 1 %.2f after it; this core %.2f, core 2 %.2f, core 3 %.2f; rows "
                     "%d / %d / %d", gFiltNames[gFiltKind], (double)(t3 - gBandReady[0]) / CPU_TICKS_PER_MSEC,
                     (double)(gBandReady[0] - gBandRunAt) / CPU_TICKS_PER_MSEC,
                     (double)(gBandReady[0] - t0) / CPU_TICKS_PER_MSEC,
                     (double)(gBandReady[1] - gBandReady[0]) / CPU_TICKS_PER_MSEC,
                     (double)(tm - gBandReady[0]) / CPU_TICKS_PER_MSEC, FiltThreadMs(1), FiltThreadMs(2),
                     sFiltRowsNow[0], sFiltRowsNow[1], sFiltRowsNow[2]);
    __atomic_store_n(&gPreLive, 0, __ATOMIC_SEQ_CST);
#ifdef CVAOS_DEV
    FiltFullCheck();
#endif
    FilterDone(t0, gBandReady[0], gBandReady[1], t3);
    /* (the status line: from band 0 read back to the end) */
    gFiltLastMs = (float)((double)(t3 - gBandReady[0]) / CPU_TICKS_PER_MSEC);
    return 1;
}
