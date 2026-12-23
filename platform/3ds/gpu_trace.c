/* 3DS GPU renderer (gpu.c): how long the GPU takes, command by command.
 * Core 2 watches the queue of GX commands, of a scene in two bands
 * (CVAOS_QUEUE_TRACE=1) or pass by pass (GPU PASS TIMES, FILT_MODE_PASSES).
 * Only a development build starts it. */
#include "gpu_internal.h"

/* GPU PASS TIMES (FILT_MODE_PASSES): each pass of this frame is a command
 * list of its own (QueueLabel). gQtLabelAt[queue entry] is its label, 0 for
 * none, else 1 + GPU savings * 32 + band * 16 + what it draws: PASS_*, 8 the
 * rest of the band, 9 the band's change map. */
int gPassTrace;
u8 gQtLabelAt[64];
static u16 sQtDrawsAt[64];

/* ---- the scene's queue ---- */

#define QT_LABELS 64                    /* GPU savings * 32 + band * 16 + PASS_* (8: the rest) */
static const char *const sQtKind[QT_KINDS + 1] = { "DMA", "draw list", "fill", "transfer", "copy", "flush", "?" };
static const char *const sQtPass[10] = { "window", "single", "A", "B1", "B2", "X", "Y1", "Y2", "rest", "change map" };
u64 gQtStart;
static u64 sQtDone[QT_MAX];      /* ticks after gQtStart when command i ended */
static u8 sQtType[QT_MAX], sQtLab[QT_MAX];
static int sQtFirst, sQtN, sQtOn, sQtSeen;
static u64 sQtKindTicks[QT_KINDS + 1], sQtCore0, sQtWorst, sQtWorstCore0, sQtAt;
static unsigned long sQtKindN[QT_KINDS + 1], sQtFrames, sQtEarly, sQtCmds;
static int sQtWorstN, sQtEarlyNow;
static u8 sQtWorstType[QT_MAX], sQtWorstLab[QT_MAX];
static u64 sQtWorstDone[QT_MAX];
/* GPU PASS TIMES (gQtLabelAt: RenderScene): per 600 frames: ticks,
 * command lists, draws per label */
static u16 sQtDraws[QT_MAX];
static u64 sQtLabTicks[QT_LABELS];
static unsigned long sQtLabN[QT_LABELS], sQtLabDraws[QT_LABELS];

/* RenderScene, GPU PASS TIMES: what was recorded since the last split, a
 * command list of its own, labelled (a full queue: it goes with the next). */
void QueueLabel(int label, int draws)
{
    int e;

    if (!gPassTrace || GX_QUEUE->numEntries + 3 >= GX_QUEUE->maxEntries)
        return;
    e = GX_QUEUE->numEntries;
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    if (GX_QUEUE->numEntries > e && e < 64) {
        gQtLabelAt[e] = (u8)(label + 1);
        sQtDrawsAt[e] = (u16)draws;
    }
}

static void QueueTrace(int part)
{
    volatile u16 *done = &GX_QUEUE->lastEntry;
    u64 limit = (u64)FILT_BAND_TIMEOUT_MS * CPU_TICKS_PER_MSEC;
    int i = 0, spins = 0;

    (void)part;
    while (i < sQtN) {
        int d = (int)*done - sQtFirst;
        if (d > i) {
            u64 t = svcGetSystemTick() - gQtStart;
            while (i < d && i < sQtN)
                sQtDone[i++] = t;
        } else if (++spins >= 256) {
            spins = 0;
            if (svcGetSystemTick() - gQtStart > limit)
                break;
        }
    }
    sQtSeen = i;
}

static const char *const sQtScope[3] = { "band 0 is read back", "band 1 is read back", "the whole scene is drawn" };
static int sQtScopeNow;

/* Before the queue runs: the commands up to until (scope: 0 band 0's
 * read-back, 1 band 1's, 2 the whole scene). */
void QueueTraceStart(int until, int scope)
{
    int i, e;

    sQtN = 0;
    if (gWorkers && !sQtOn) {
        sQtScopeNow = scope;
        sQtFirst = GX_QUEUE->lastEntry;
        sQtN = until - sQtFirst;
        sQtN = sQtN < 0 ? 0 : sQtN > QT_MAX ? QT_MAX : sQtN;
        for (i = 0; i < sQtN; i++) {
            e = sQtFirst + i;
            sQtType[i] = GX_QUEUE->entries[e].type;
            sQtLab[i] = e < 64 ? gQtLabelAt[e] : 0;
            sQtDraws[i] = e < 64 ? sQtDrawsAt[e] : 0;
        }
    }
}

/* The queue running (since gQtStart): core 2 watches it. */
void QueueTraceGo(void)
{
    sQtAt = 0;
    if (!sQtN)
        return;
    sQtSeen = 0;
    sQtOn = 1;
    WorkersGo(QueueTrace, 2);
}

/* When this core came to the filter (early: band 0 was there then). */
void QueueTraceAt(u64 at, int early)
{
    sQtAt = at;
    sQtEarlyNow = early;
}

/* The watch over (band 0 read back; GPU PASS TIMES: band 1), its numbers
 * counted. */
void QueueTraceEnd(void)
{
    u64 prev = 0;
    int i;

    if (!sQtOn)
        return;
    WorkersWait(2);
    sQtOn = 0;
    sQtFrames++;
    sQtCmds += (unsigned long)sQtSeen;
    for (i = 0; i < sQtSeen; i++) {
        int k = sQtType[i] < QT_KINDS ? sQtType[i] : QT_KINDS;
        sQtKindTicks[k] += sQtDone[i] - prev;
        sQtKindN[k]++;
        if (sQtLab[i] && sQtLab[i] <= QT_LABELS) {
            sQtLabTicks[sQtLab[i] - 1] += sQtDone[i] - prev;
            sQtLabN[sQtLab[i] - 1]++;
            sQtLabDraws[sQtLab[i] - 1] += sQtDraws[i];
        }
        prev = sQtDone[i];
    }
    if (sQtAt) {
        sQtCore0 += sQtAt - gQtStart;
        sQtEarly += (unsigned long)sQtEarlyNow;
    }
    if (sQtSeen && sQtDone[sQtSeen - 1] > sQtWorst) {
        sQtWorst = sQtDone[sQtSeen - 1];
        sQtWorstN = sQtSeen;
        memcpy(sQtWorstType, sQtType, sizeof(sQtType));
        memcpy(sQtWorstLab, sQtLab, sizeof(sQtLab));
        memcpy(sQtWorstDone, sQtDone, sizeof(sQtDone));
        sQtWorstCore0 = sQtAt ? sQtAt - gQtStart : 0;
    }
}

/* Into the log (FiltStatsLog), then cleared. */
void QueueTraceLog(const char *name)
{
    char b[1400];
    double f = (double)sQtFrames * CPU_TICKS_PER_MSEC / 2;  /* (each half of the frames: lighting on / off) */
    int len = 0, k, i, band, lab;

    if (sQtFrames) {
        for (k = 0; k <= QT_KINDS && len < (int)sizeof(b) - 40; k++)
            if (sQtKindN[k])
                len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s %.2f (%.1f)", len ? ", " : "", sQtKind[k],
                                sQtKindTicks[k] / f / 2, (double)sQtKindN[k] / sQtFrames);
        Platform_Log("gpu: filter %s %s queue, per frame: %.1f commands until %s, ms (count) by kind: %s; this "
                     "core came to the filter %.2f ms after the start (band 0 there already in %lu of %lu frames)",
                     name, gFiltModeShort[gFiltMode], (double)sQtCmds / sQtFrames, sQtScope[sQtScopeNow],
                     len ? b : "-", sQtCore0 / f / 2, sQtEarly, sQtFrames);
        for (band = 0; band < 4; band++) {
            len = 0;
            for (k = 0; k < 10; k++) {
                lab = (band >> 1) * 32 + (band & 1) * 16 + k;
                if (sQtLabN[lab] && len < (int)sizeof(b) - 60)
                    len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s %.3f (%.2f lists, %.1f draws)",
                                    len ? ", " : "", sQtPass[k], sQtLabTicks[lab] / f,
                                    2.0 * sQtLabN[lab] / sQtFrames, 2.0 * sQtLabDraws[lab] / sQtFrames);
            }
            if (len)
                Platform_Log("gpu: filter %s %s per pass, %s, GPU savings %s, ms per frame of those frames "
                             "(command lists, draws): %s", name, gFiltModeShort[gFiltMode],
                             sQtScopeNow == 2 ? "whole scene" : band & 1 ? "band 1" : "band 0",
                             band >> 1 ? "on" : "off", b);
        }
        len = 0;
        for (i = 0; i < sQtWorstN && len < (int)sizeof(b) - 40; i++) {
            lab = sQtWorstLab[i] ? sQtWorstLab[i] - 1 : -1;
            if (lab >= 0)
                len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%d %s%s to %.2f", i ? ", " : "", lab / 16 & 1,
                                sQtPass[lab % 16 < 10 ? lab % 16 : 8], lab >= 32 ? " (saving)" : "",
                                (double)sQtWorstDone[i] / CPU_TICKS_PER_MSEC);
            else
                len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s to %.2f", i ? ", " : "",
                                sQtKind[sQtWorstType[i] < QT_KINDS ? sQtWorstType[i] : QT_KINDS],
                                (double)sQtWorstDone[i] / CPU_TICKS_PER_MSEC);
        }
        Platform_Log("gpu: filter %s %s slowest: %s %.2f ms after the start - %s; this core came at %.2f", name,
                     gFiltModeShort[gFiltMode], sQtScope[sQtScopeNow], (double)sQtWorst / CPU_TICKS_PER_MSEC,
                     len ? b : "-", (double)sQtWorstCore0 / CPU_TICKS_PER_MSEC);
    }
    memset(sQtKindTicks, 0, sizeof(sQtKindTicks));
    memset(sQtKindN, 0, sizeof(sQtKindN));
    memset(sQtLabTicks, 0, sizeof(sQtLabTicks));
    memset(sQtLabN, 0, sizeof(sQtLabN));
    memset(sQtLabDraws, 0, sizeof(sQtLabDraws));
    sQtCore0 = sQtWorst = sQtWorstCore0 = 0;
    sQtFrames = sQtEarly = sQtCmds = 0;
    sQtWorstN = 0;
}

/* ---- the screens' queue ---- */

/* GPU PASS TIMES: the screens' queue, which C3D_FrameEnd runs (gPresAt
 * just before), command by command - the wait at the end of the frame
 * ("gpu sync") is this. This core spins on it (instead of waiting in
 * C3D_FrameBegin). */
u64 gPresAt;
static u64 sPresTicks[QT_KINDS + 1], sPresAll, sPresWorst;
static unsigned long sPresN[QT_KINDS + 1], sPresFrames, sPresScreens, sPresCmds;

void PresentTrace(int screens)
{
    gxCmdQueue_s *q = GX_QUEUE;
    volatile u16 *done = &q->lastEntry;
    u64 prev = gPresAt, t;
    int seen = 0, n = q->numEntries, d, k = QT_KINDS;

    while (seen < n) {
        if (svcGetSystemTick() - gPresAt > (u64)FILT_BAND_TIMEOUT_MS * CPU_TICKS_PER_MSEC)
            return;
        d = *done;
        if (d <= seen)
            continue;
        t = svcGetSystemTick();
        for (; seen < d; seen++)
            k = q->entries[seen].type < QT_KINDS ? q->entries[seen].type : QT_KINDS;
        sPresTicks[k] += t - prev;
        sPresN[k]++;
        prev = t;
    }
    sPresAll += prev - gPresAt;
    if (prev - gPresAt > sPresWorst)
        sPresWorst = prev - gPresAt;
    sPresFrames++;
    sPresScreens += (unsigned long)screens;
    sPresCmds += (unsigned long)n;
}

void PresentTraceLog(void)
{
    char b[300];
    double f = (double)sPresFrames * CPU_TICKS_PER_MSEC;
    int len = 0, k;

    if (sPresFrames) {
        for (k = 0; k <= QT_KINDS && len < (int)sizeof(b) - 40; k++)
            if (sPresN[k])
                len += snprintf(b + len, sizeof(b) - (size_t)len, "%s%s %.3f (%.1f)", len ? ", " : "", sQtKind[k],
                                sPresTicks[k] / f, (double)sPresN[k] / sPresFrames);
        Platform_Log("gpu: screens' queue (GPU PASS TIMES), per frame: %.2f ms from C3D_FrameEnd until done "
                     "(worst %.2f), %.1f commands, %.2f screens drawn; ms (count) by kind, the time until each "
                     "ended: %s", sPresAll / f, (double)sPresWorst / CPU_TICKS_PER_MSEC,
                     (double)sPresCmds / sPresFrames, (double)sPresScreens / sPresFrames, len ? b : "-");
    }
    memset(sPresTicks, 0, sizeof(sPresTicks));
    memset(sPresN, 0, sizeof(sPresN));
    sPresAll = sPresWorst = 0;
    sPresFrames = sPresScreens = sPresCmds = 0;
}
