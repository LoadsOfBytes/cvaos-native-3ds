/* The enlargers among themselves (gpu_filter.c, gpu_shift.c,
 * gpu_filter_stats.c), and their statistics, which the files that hand them
 * the scene and show the result count into as well. */
#ifndef CVAOS_GPU_FILTER_H
#define CVAOS_GPU_FILTER_H

#include "gpu_internal.h"

#define FILT_W 512                  /* the output textures: FILT_W x FILT_W, RGB565 */
#define FILT_UNITS (GBA_H / 4)      /* block rows of the picture (a block: 4x4 source pixels) */
#define FILT_COLS_ALL ((((uint64_t)1 << (GBA_W / 4)) - 1))  /* the blocks of a block row */

/* bits a .. b - 1 (b <= FILT_UNITS < 64) */
static inline uint64_t UnitMask(int a, int b)
{
    return ((uint64_t)1 << b) - ((uint64_t)1 << a);
}

/* ---- gpu_filter.c ---- */

extern int gFiltParts, gFiltLast;
extern volatile int gFiltBad;
#ifdef CVAOS_DEV
extern uint16_t *gFiltSpare;
#endif
extern uint64_t gFiltWritten[FILT_PARTS];
extern uint64_t gFiltCols[FILT_PARTS][FILT_UNITS];

uint16_t *FiltBase(void);
int FiltHolds(int kind);
void FiltOutput(struct Filter2xOut *o, uint16_t *base);

/* Part part wrote these blocks of block row a: to be cleaned out of its
 * core's cache. */
static inline void FiltWrote(int part, int a, uint64_t blocks)
{
    if (blocks)
        gFiltWritten[part] |= (uint64_t)1 << a;
    gFiltCols[part][a] |= blocks;
}

/* ---- gpu_shift.c ---- */

extern int gFiltShift, gPreOn;
extern uint64_t gShiftCols;

void DiffDecodeBand(int band);
void DiffChanged(int y0, int y1, uint64_t *changed, int map);
int FiltBandReads(int band, int *lo, int *hi);
void ShiftOutputInit(void);
void ShiftBegin(int mask);
void ShiftRows(int part, int y0, int y1, uint64_t *blocks);
void ShiftVerify(int part, int y0, int y1);
int ShiftPreRow(int part);
uint64_t ShiftPreTake(int part, uint64_t rows);

/* ---- gpu_filter_stats.c ---- */

/* Counted since the last FiltStatsLog, which clears it; times are in ticks. */

/* one part's numbers, written by its own core only */
struct FiltPartStats {
    u64 work, start;            /* a thread's share, its start after the signal */
    u64 idle;                   /* at the end, waiting for the last part */
    u64 invalidate, compare, enlarge, clean;    /* where the share's time goes */
    u64 bandWaited;             /* waiting for band 1 */
    u64 shiftCopy;              /* copying kept and shifted blocks */
    unsigned long rows, pieces, fronts;         /* taken; new fronts (FiltClaim) */
    unsigned long last;         /* times it was the last to end */
    unsigned long blocks, blocksOf;             /* reusing frames: blocks enlarged, of all */
    unsigned long kept, shifted, shiftRest;     /* shifted frames: blocks kept, shifted, enlarged */
    unsigned long shiftBadIn, shiftBadOut;      /* check frames: shifted blocks that differ */
    unsigned long preRows, preHit;              /* block rows copied ahead, found copied */
    unsigned long diffMissed, diffExtra;        /* check frames: blocks changed but not in the map,
                                                 * in the map only */
};

struct FiltStats {
    unsigned long frames;           /* frames enlarged */
    unsigned long slow;             /* of them over FILT_SLOW_MS */
    /* from handing the scene to the GPU until the filter waits for it, and
     * until it is drawn */
    u64 beforeWait, sceneGpu;
    u64 wait, readBack, enlarge, enlargeMax;
    u64 mine, waitThreads;          /* this core's share, then waiting for the threads */
    struct FiltPartStats part[FILT_PARTS];
    unsigned long reused;           /* frames that enlarged only what changed: */
    unsigned long diffUsed, diffCpu, diffChecks;    /* by the GPU's map, by comparing, both */
    unsigned long shiftSeen, shiftFrames;           /* frames with a camera step, reusing it */
    unsigned long prePlans;         /* plans to copy ahead */
    unsigned long earlyTops, earlyPanels;           /* screens drawn while the cores enlarge */
    unsigned long fullChecks, fullWrong;            /* CVAOS_FULL_CHECK: frames, blocks that differ */
    u64 bandTicks[3];               /* cleaning the cache, band 0 read back after it, band 1 after band 0 */
    unsigned long bandTimeouts;     /* waits for a band given up */
};
extern struct FiltStats gFiltStats;

#define FILT_SLOW_MS 7.0

#endif
