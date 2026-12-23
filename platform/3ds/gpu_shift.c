/* 3DS GPU renderer (gpu.c): what the enlargers (gpu_filter.c) keep of the
 * last enlarged picture. The change map from the GPU (gpu_bands.c) says
 * which 4x4 blocks differ from the last picture and which from that picture
 * shifted by the camera's step; a block equal to the shifted one is copied
 * instead of enlarged, partly ahead of time while the GPU still draws. */
#include "gpu_filter.h"

/* ---- the change map ---- */

/* Block row by of both change maps (map 0: against the last scene, in the
 * mask's red; map 1: against it shifted by the camera's step, in its
 * green): bit bx of *m0 / *m1 where the block's 2x2 mask pixels (a u32
 * each row) are not all 0 in that channel; band 0's rows from its own map.
 * m1 NULL: map 0 only. */
static void DiffRow(int by, uint64_t *m0, uint64_t *m1)
{
    const uint32_t *a, *b;
    uint64_t r0 = 0, r1 = 0;
    int bx;

    a = (const uint32_t *)(gDiffMask + (by < FILT_BAND_ROWS / 4 ? 2 * by : 2 * by - DIFF_B1_IN0 / 2 + DIFF_B1_AT)
                           * DIFF_W);
    b = a + DIFF_W / 2;
    for (bx = 0; bx < GBA_W / 4; bx++) {
        uint32_t w = a[bx] | b[bx];
        r0 |= (uint64_t)((w & DIFF_MAP0) != 0) << bx;
        r1 |= (uint64_t)((w & DIFF_MAP1) != 0) << bx;
    }
    *m0 = r0;
    if (m1)
        *m1 = r1;
}

/* Decode the GPU change maps once per band and share across all cores:
 * bit bx of sDiffBits[map][by] is set when block (bx, by) changed. Band 0
 * decodes rows 0..FILT_BAND_ROWS/4 - 1, band 1 the rest.
 * sDiffDecoded[band]: 0 idle, 1 decoding, 2 ready. */
static uint64_t sDiffBits[2][GBA_H / 4];
static volatile int sDiffDecoded[2];

void DiffDecodeBand(int band)
{
    int exp = 0;

    if (__atomic_compare_exchange_n(&sDiffDecoded[band], &exp, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        int m0 = band ? DIFF_B1_AT : 0, m1 = band ? DIFF_ROWS : DIFF_B1_AT;
        int by0 = band ? FILT_BAND_ROWS / 4 : 0, by1 = band ? GBA_H / 4 : FILT_BAND_ROWS / 4, by;
        CacheInvalidate(gDiffMask + m0 * DIFF_W, (size_t)(m1 - m0) * DIFF_W * 2);
        for (by = by0; by < by1; by++) {
            sDiffBits[1][by] = 0;
            DiffRow(by, &sDiffBits[0][by], gFiltShift ? &sDiffBits[1][by] : NULL);
        }
        __atomic_store_n(&sDiffDecoded[band], 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&sDiffDecoded[band], __ATOMIC_ACQUIRE) != 2)
            ;   /* the other core decodes it (~2 x 1300 words) */
    }
}

static inline uint64_t DiffBits(int by, int map)
{
    return by < 0 || by >= GBA_H / 4 ? 0 : sDiffBits[map][by];
}

/* As Filter2x_Changed, from change map map: block rows y0 / 4 .. y1 / 4 -
 * 1, a block where it or one around it changed. */
void DiffChanged(int y0, int y1, uint64_t *changed, int map)
{
    uint64_t all = ((uint64_t)1 << (GBA_W / 4)) - 1, d0, d1 = DiffBits(y0 / 4 - 1, map), d2 = DiffBits(y0 / 4, map), m;
    int by;

    for (by = y0 / 4; by < y1 / 4; by++) {
        d0 = d1;
        d1 = d2;
        d2 = DiffBits(by + 1, map);
        m = d0 | d1 | d2;
        changed[by] = (m | m << 1 | m >> 1) & all;
    }
}

/* ---- camera-step motion reuse (gFiltShift) ----
 * Because the enlargers have a 3-px radius, any 4x4 block whose 3x3 block
 * neighbourhood matches the previous frame shifted by (gShiftX, gShiftY)
 * (GPU change map 1) can copy its prior 8x8 output directly instead of
 * re-enlarging. Alternates between gFiltTex and sFiltAlt on shifted frames;
 * picture edges and out-of-bounds shifted blocks are enlarged normally. */
int gFiltShift;                     /* this frame: the shifted output reused */
int gFiltAltOk;                     /* the second output texture is there */
static C3D_Tex sFiltAlt;            /* it; swapped with gFiltTex on shifted frames */
static uint16_t *sFiltOld;          /* this frame's old output (its texels) */
static int sShiftQx, sShiftQy;      /* the source tile of block (bx, a): (bx + sShiftQx, a + sShiftQy) */
static uint16_t sShiftOff[32];      /* per texel pair of a tile (Morton order): from that source tile */
static uint16_t sShiftOff4[16];     /* per 2x2 texels of a tile (Morton 4k .. 4k + 3): the same of the first */
static int sShiftRx, sShiftRy;      /* the step within a tile, texels: 0, 2, 4 or 6 each */
uint64_t gShiftCols;                /* block columns that may be copied shifted */
static int sShiftA0, sShiftA1;      /* block rows that may */
static uint64_t sShiftChk[FILT_PARTS][GBA_H / 4][2];   /* check frames: blocks kept, shifted (enlarged too, then compared) */

static unsigned Morton8(int x, int y)
{
    return (unsigned)((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3);
}

/* The tables for this step. */
static void ShiftTable(void)
{
    int sx2 = 2 * gShiftX, sy2 = 2 * gShiftY, rx, ry, i, j, bx, a;

    sShiftQx = sx2 >> 3;    /* (floor: an arithmetic shift) */
    sShiftQy = sy2 >> 3;
    rx = sx2 - 8 * sShiftQx;
    ry = sy2 - 8 * sShiftQy;
    for (j = 0; j < 8; j++)
        for (i = 0; i < 8; i += 2) {
            int lx = rx + i, ly = ry + j;
            sShiftOff[Morton8(i, j) / 2] = (uint16_t)((lx >> 3) * 64 + (ly >> 3) * (FILT_W / 8) * 64
                                                      + Morton8(lx & 7, ly & 7));
        }
    /* rx, ry even: a 2x2 of the new tile (even x, y) is a 2x2 of the old
     * picture at even x, y - four texels in a row there too (Morton order),
     * 8-byte aligned */
    for (i = 0; i < 16; i++)
        sShiftOff4[i] = sShiftOff[2 * i];
    sShiftRx = rx;
    sShiftRy = ry;
    gShiftCols = 0;
    for (bx = 1; bx < GBA_W / 4 - 1; bx++)
        if (4 * bx - 4 + gShiftX >= 0 && 4 * bx + 8 + gShiftX <= GBA_W)
            gShiftCols |= (uint64_t)1 << bx;
    sShiftA0 = GBA_H / 4;
    sShiftA1 = 0;
    for (a = 1; a < GBA_H / 4 - 1; a++)
        if (4 * a - 4 + gShiftY >= 0 && 4 * a + 8 + gShiftY <= GBA_H) {
            if (a < sShiftA0)
                sShiftA0 = a;
            sShiftA1 = a + 1;
        }
}

/* Compute the source read-back row bounds [*lo, *hi) needed by band's
 * changed blocks (including the 3-row filter halo), excluding blocks that
 * ShiftRows will copy from sFiltOld. Returns 0 if no blocks need enlarging. */
int FiltBandReads(int band, int *lo, int *hi)
{
    uint64_t all = ((uint64_t)1 << (GBA_W / 4)) - 1, m, c, sc;
    int a0 = band ? FILT_TOP / 4 : 0, a1 = band ? GBA_H / 4 : FILT_TOP / 4, a, first = -1, last = -1;

    for (a = a0; a < a1; a++) {
        m = DiffBits(a - 1, 0) | DiffBits(a, 0) | DiffBits(a + 1, 0);
        if (!m)
            continue;
        c = (m | m << 1 | m >> 1) & all;
        if (gFiltShift && a >= sShiftA0 && a < sShiftA1) {
            m = DiffBits(a - 1, 1) | DiffBits(a, 1) | DiffBits(a + 1, 1);
            sc = (m | m << 1 | m >> 1) & all;
            c &= ~(~sc & gShiftCols);
        }
        if (!c)
            continue;
        if (first < 0)
            first = a;
        last = a;
    }
    if (first < 0)
        return 0;
    *lo = 4 * first - 3 < 0 ? 0 : 4 * first - 3;
    *hi = 4 * last + 4 + 3 > GBA_H ? GBA_H : 4 * last + 4 + 3;
    return 1;
}

/* A check frame: block (bx, a)'s pixels and those around it equal the
 * last picture's shifted (the read-backs, both out of the cache). */
static int ShiftSame(int bx, int a)
{
    int x, y;

    for (y = 4 * a - 4; y < 4 * a + 8; y++)
        for (x = 4 * bx - 4; x < 4 * bx + 8; x++)
            if (gFiltIn[y * RT + x] != gFiltPrev[(y + gShiftY) * RT + x + gShiftX])
                return 0;
    return 1;
}

typedef uint64_t __attribute__((may_alias, aligned(8))) ShiftWord;
#define SHIFT_ROW ((FILT_W / 8) * 64)   /* texels per tile row */

/* 8 bytes (8-byte aligned) through two core registers: LDRD, STRD (for a
 * plain uint64_t copy GCC took VFP registers) */
static inline __attribute__((always_inline)) uint64_t ShiftLoad(const uint16_t *s)
{
#ifdef __arm__
    uint64_t v;
    __asm__ volatile("ldrd %0, %H0, [%1]" : "=&r"(v) : "r"(s));
    return v;
#else
    return *(const ShiftWord *)(const void *)s;
#endif
}

static inline __attribute__((always_inline)) void ShiftStore(uint16_t *d, uint64_t v)
{
#ifdef __arm__
    __asm__ volatile("strd %1, %H1, [%0]" : : "r"(d), "r"(v) : "memory");
#else
    *(ShiftWord *)(void *)d = v;
#endif
}

/* Copy the given blocks of block row a from the old output, shifted by the
 * camera's step, into the new one.
 * Because (rx, ry) are even texel offsets, copies proceed in 2x2 texel
 * (8-byte) LDRD/STRD units, or 4x4 quadrants / whole-tile memcpy runs when
 * aligned, with prefetching across the 8 KiB tile-row stride. */
static void ShiftCopy(uint16_t *nw, const uint16_t *old, int a, uint64_t blocks)
{
    const uint16_t *srow = old + (size_t)(a + sShiftQy) * SHIFT_ROW + sShiftQx * 64;
    uint16_t *drow = nw + (size_t)a * SHIFT_ROW;
    uint64_t m;
    int k;

    if (!sShiftRx && !sShiftRy) {
        for (m = blocks; m;) {
            int b0 = __builtin_ctzll(m), b1;
            uint64_t rest = ~(m >> b0);
            b1 = rest ? b0 + __builtin_ctzll(rest) : 64;
            memcpy(drow + b0 * 64, srow + b0 * 64, (size_t)(b1 - b0) * 128);
            m = b1 >= 64 ? 0 : m & ~(((uint64_t)1 << b1) - 1);
        }
        return;
    }
    for (m = blocks; m; m &= m - 1) {
        int bx = __builtin_ctzll(m);
        const uint16_t *src = srow + bx * 64;
        uint16_t *dst = drow + bx * 64;
        /* the source tiles two blocks on, both tile rows (a tile is four
         * cache lines) */
        __builtin_prefetch(src + 128);
        __builtin_prefetch(src + 128 + 16);
        __builtin_prefetch(src + 128 + 32);
        __builtin_prefetch(src + 128 + 48);
        __builtin_prefetch(src + SHIFT_ROW + 128);
        __builtin_prefetch(src + SHIFT_ROW + 128 + 16);
        __builtin_prefetch(src + SHIFT_ROW + 128 + 32);
        __builtin_prefetch(src + SHIFT_ROW + 128 + 48);
        if (!(sShiftRx & 3) && !(sShiftRy & 3)) {
            for (k = 0; k < 4; k++) {   /* a quadrant: 16 texels in a row in both */
                const uint16_t *q = src + sShiftOff4[4 * k];
                uint64_t w0 = ShiftLoad(q), w1 = ShiftLoad(q + 4), w2 = ShiftLoad(q + 8), w3 = ShiftLoad(q + 12);
                ShiftStore(dst + 16 * k, w0);
                ShiftStore(dst + 16 * k + 4, w1);
                ShiftStore(dst + 16 * k + 8, w2);
                ShiftStore(dst + 16 * k + 12, w3);
            }
        } else {
            for (k = 0; k < 16; k += 4) {
                uint64_t w0 = ShiftLoad(src + sShiftOff4[k]), w1 = ShiftLoad(src + sShiftOff4[k + 1]);
                uint64_t w2 = ShiftLoad(src + sShiftOff4[k + 2]), w3 = ShiftLoad(src + sShiftOff4[k + 3]);
                ShiftStore(dst + 4 * k, w0);
                ShiftStore(dst + 4 * k + 4, w1);
                ShiftStore(dst + 4 * k + 8, w2);
                ShiftStore(dst + 4 * k + 12, w3);
            }
        }
    }
}

/* ---- speculative camera-step pre-copy ----
 * Since the camera step is known at scene setup (ShiftPrePlan), helper cores
 * and the main core pre-copy shifted rows into sFiltAlt while waiting for
 * band 0's read-back. Changed blocks are later overwritten by enlarging;
 * unused plans are harmlessly discarded. CVAOS_SHIFT_EARLY=0 disables. */
int gPreOn = -1;                 /* CVAOS_SHIFT_EARLY */
volatile int gPreLive;           /* the plan of frame sPreFrame stands */
static unsigned sPreFrame;
static int sPreUse;                     /* this frame's enlarging uses it (ShiftBegin) */
static uint16_t *sPreNew;
static const uint16_t *sPreOld;
/* Directional row fronts: core 0 claims top-down (sPreLo) and helper cores
 * claim bottom-up (sPreHi - 1) so each core writes contiguous runs for
 * single-call cache cleaning without cross-core cache-line bouncing. */
static volatile int sPreLo, sPreHi;
/* per block row: PRE_FREE, being copied ahead, copied ahead, or PRE_SHUT (ShiftRows does it, not ahead) */
enum { PRE_FREE, PRE_COPYING, PRE_COPIED, PRE_SHUT };
static volatile uint8_t sPreState[GBA_H / 4];
static uint64_t sPreWritten[FILT_PARTS];    /* rows copied ahead, per part (its core cleans them) */

/* The plan for this frame, once its step is known (the scene is being set
 * up); the helper threads are woken and start on it. */
void ShiftPrePlan(void)
{
    if (gPreOn < 0)
        gPreOn = EnvOn("CVAOS_SHIFT_EARLY");
    __atomic_store_n(&gPreLive, 0, __ATOMIC_SEQ_CST);
    WorkersCalm();     /* (none still copying the last plan) */
    if (!gPreOn || !gShiftNow || gFiltReady <= 0 || !gFiltAltOk || gFiltMode == FILT_MODE_SPARE
        || !FiltHolds(gOptions.filter))
        return;
    sPreOld = (const uint16_t *)gFiltTex.data;
    sPreNew = (uint16_t *)sFiltAlt.data;
    ShiftTable();
    memset((void *)sPreState, PRE_FREE, sizeof(sPreState));
    memset(sPreWritten, 0, sizeof(sPreWritten));
    sPreLo = sShiftA0;
    sPreHi = sShiftA1;
    sPreFrame = gTcFrame;
    gFiltStats.prePlans++;
    __atomic_store_n(&gPreLive, 1, __ATOMIC_SEQ_CST);
    WorkersWake(FiltPartsWanted());
}

/* A row of the plan copied by part; 0: none left (or no plan). */
int ShiftPreRow(int part)
{
    int a;

    if (!__atomic_load_n(&gPreLive, __ATOMIC_ACQUIRE)
        || __atomic_load_n(&sPreLo, __ATOMIC_SEQ_CST) >= __atomic_load_n(&sPreHi, __ATOMIC_SEQ_CST))
        return 0;
    uint8_t exp = PRE_FREE;

    /* (the two ends may meet on a row: the state decides; or both give it
     * up - then ShiftRows copies it, as any row not copied ahead) */
    if (!part) {
        a = __atomic_fetch_add(&sPreLo, 1, __ATOMIC_SEQ_CST);
        if (a >= __atomic_load_n(&sPreHi, __ATOMIC_SEQ_CST))
            return 0;
    } else {
        a = __atomic_sub_fetch(&sPreHi, 1, __ATOMIC_SEQ_CST);
        if (a < __atomic_load_n(&sPreLo, __ATOMIC_SEQ_CST))
            return 0;
    }
    if (!__atomic_compare_exchange_n(&sPreState[a], &exp, PRE_COPYING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return 1;   /* shut already: the next one */
    ShiftCopy(sPreNew, sPreOld, a, gShiftCols);
    sPreWritten[part] |= (uint64_t)1 << a;
    gFiltStats.part[part].preRows++;
    __atomic_store_n(&sPreState[a], PRE_COPIED, __ATOMIC_RELEASE);
    return 1;
}

/* Row a as ShiftRows takes it: 1 copied ahead (waited for if being
 * copied), 0 not - and no longer to be. */
static int ShiftPreShut(int a)
{
    for (;;) {
        uint8_t exp = PRE_FREE;
        if (__atomic_compare_exchange_n(&sPreState[a], &exp, PRE_SHUT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return 0;
        if (exp == PRE_COPIED)
            return 1;
        if (exp == PRE_SHUT)
            return 0;
    }
}

/* The plan dropped while core 2 (3) may still be copying by it: it spins in
 * WorkerIdle until WorkersGo hands it the enlarging job, which ShiftBegin
 * precedes. Every row is shut, so no copy starts after this and one under
 * way is finished before ShiftTable may rewrite the tables it reads. */
static void ShiftPreStop(void)
{
    int a;

    if (!__atomic_exchange_n(&gPreLive, 0, __ATOMIC_SEQ_CST))
        return;
    for (a = 0; a < GBA_H / 4; a++)
        (void)ShiftPreShut(a);
}

/* What a helper thread does while it waits for its job (gpu_cores.c). */
int WorkerIdle(int part)
{
    return ShiftPreRow(part);
}

/* The block rows of source rows y0 .. y1 - 1 on a shifted frame: the blocks
 * that did not change are copied from the old output, those equal to the
 * last picture shifted by the step from where they were there. blocks, per
 * block row: in the changed blocks, out those left to enlarge. */
void ShiftRows(int part, int y0, int y1, uint64_t *blocks)
{
    uint64_t all = ((uint64_t)1 << (GBA_W / 4)) - 1, sc[GBA_H / 4], *c = blocks, keep, sh, m;
    uint16_t *nw = (uint16_t *)gFiltTex.data;
    const uint16_t *old = sFiltOld;
    u64 t0 = svcGetSystemTick();
    int a, bx;

    DiffChanged(y0, y1, sc, 1);
    for (a = y0 / 4; a < y1 / 4; a++) {
        size_t row = (size_t)a * (FILT_W / 8) * 64;
        uint64_t ok = a >= sShiftA0 && a < sShiftA1 ? ~sc[a] & gShiftCols : 0;  /* unchanged against the shifted */
        int pre = sPreUse && ShiftPreShut(a);
        if (pre) {
            /* copied ahead: those may stay (the rest of the row is
             * enlarged or copied where it is over it) */
            keep = ~c[a] & all & ~ok;
            sh = ok;
            gFiltStats.part[part].preHit++;
        } else {
            keep = ~c[a] & all;
            sh = ok & ~keep;
        }
        if (sh && gDiffCheck)
            for (m = sh; m; m &= m - 1)
                if (!ShiftSame(__builtin_ctzll(m), a)) {
                    sh &= ~((uint64_t)1 << __builtin_ctzll(m));
                    gFiltStats.part[part].shiftBadIn++;
                }
        for (m = keep; m; m &= m - 1) {
            bx = __builtin_ctzll(m);
            memcpy(nw + row + bx * 64, old + row + bx * 64, 64 * 2);
        }
        if (sh && !pre)
            ShiftCopy(nw, old, a, sh);
        c[a] = all & ~keep & ~sh;
        gFiltStats.part[part].shiftRest += (unsigned long)__builtin_popcountll(c[a]);
        if (gDiffCheck) {
            sShiftChk[part][a][0] = keep;
            sShiftChk[part][a][1] = sh;
            c[a] = all;
        }
        FiltWrote(part, a, keep | sh);
        gFiltStats.part[part].kept += (unsigned long)__builtin_popcountll(keep);
        gFiltStats.part[part].shifted += (unsigned long)__builtin_popcountll(sh);
    }
    gFiltStats.part[part].shiftCopy += svcGetSystemTick() - t0;
}

/* A check frame: the blocks ShiftRows would have copied were enlarged
 * instead - each must equal what the copy gives (kept: the old output where
 * it is; shifted: from where it was). */
void ShiftVerify(int part, int y0, int y1)
{
    const uint16_t *nw = (const uint16_t *)gFiltTex.data, *old = sFiltOld;
    uint64_t m;
    int a, bx, k;

    for (a = y0 / 4; a < y1 / 4; a++) {
        size_t row = (size_t)a * (FILT_W / 8) * 64;
        for (m = sShiftChk[part][a][0]; m; m &= m - 1) {
            bx = __builtin_ctzll(m);
            if (memcmp(nw + row + bx * 64, old + row + bx * 64, 64 * 2))
                gFiltStats.part[part].shiftBadOut++;
        }
        for (m = sShiftChk[part][a][1]; m; m &= m - 1) {
            const uint32_t *dst;
            const uint16_t *src;
            bx = __builtin_ctzll(m);
            src = old + (size_t)(a + sShiftQy) * (FILT_W / 8) * 64 + (bx + sShiftQx) * 64;
            dst = (const uint32_t *)(const void *)(nw + row + bx * 64);
            for (k = 0; k < 32; k++)
                if (dst[k] != *(const uint32_t *)(const void *)(src + sShiftOff[k])) {
                    gFiltStats.part[part].shiftBadOut++;
                    break;
                }
        }
        sShiftChk[part][a][0] = sShiftChk[part][a][1] = 0;
    }
}

/* ---- the frame ---- */

/* The second output texture (FilterInit); without it no step is reused. */
void ShiftOutputInit(void)
{
    gFiltAltOk = C3D_TexInit(&sFiltAlt, FILT_W, FILT_W, GPU_RGB565);
    if (gFiltAltOk) {
        memset(sFiltAlt.data, 0, FILT_W * FILT_W * 2);
        CacheStore(sFiltAlt.data, FILT_W * FILT_W * 2);
        C3D_TexSetFilter(&sFiltAlt, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&sFiltAlt, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }
}

/* Before the cores enlarge a frame (FiltPrepare; the threads see all this
 * once WorkersGo hands them the job): whether the camera's step is reused
 * (gFiltShift; mask: the frame has a change map to go by). If so, the other
 * output texture becomes gFiltTex, to be written, and the last one is read. */
void ShiftBegin(int mask)
{
    __atomic_store_n(&sDiffDecoded[0], 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&sDiffDecoded[1], 0, __ATOMIC_SEQ_CST);
    gFiltShift = mask && gShiftNow && gShiftMasked == 3 && gFiltAltOk && gFiltMode != FILT_MODE_SPARE;
    if (gFiltShift) {
        C3D_Tex t = gFiltTex;
        gFiltTex = sFiltAlt;
        sFiltAlt = t;
        sFiltOld = (uint16_t *)sFiltAlt.data;
        /* (sPreOld / sPreNew are the plan's own pointers: the swap does not
         * move what a helper core copying ahead reads or writes) */
        sPreUse = __atomic_load_n(&gPreLive, __ATOMIC_ACQUIRE) && sPreFrame == gTcFrame
                  && sPreNew == (uint16_t *)gFiltTex.data;
        gFiltStats.shiftFrames++;
    } else {
        sPreUse = 0;
    }
    if (!sPreUse)
        ShiftPreStop();
    if (gFiltShift && !sPreUse)
        ShiftTable();   /* (else done by ShiftPrePlan - the threads read it now) */
}

/* Those of the block rows in rows that part copied ahead for this frame;
 * from now on the caller's to clean out of the cache. */
uint64_t ShiftPreTake(int part, uint64_t rows)
{
    uint64_t pre = sPreUse ? sPreWritten[part] & rows : 0;

    sPreWritten[part] &= ~pre;
    return pre;
}
