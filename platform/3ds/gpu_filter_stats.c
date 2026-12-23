/* 3DS GPU renderer (gpu.c): the enlargers' statistics in the log. */
#include "gpu_filter.h"

struct FiltStats gFiltStats;

/* a number of all parts together */
#define SUM(field) (p[0].field + p[1].field + p[2].field)

/* What the change map from the GPU saved, and the checks of it. */
static void LogReuse(const struct FiltStats *s, const char *name)
{
    const struct FiltPartStats *p = s->part;
    double percent[FILT_PARTS];
    int i;

    for (i = 0; i < FILT_PARTS; i++)
        percent[i] = p[i].blocksOf ? 100.0 * p[i].blocks / p[i].blocksOf : 0;
    Platform_Log("gpu: filter %s only what changed: %lu of %lu frames; blocks enlarged in them %.1f%% "
                 "(this core %.1f%%, core 2 %.1f%%, core 3 %.1f%%)", name, s->reused, s->frames,
                 100.0 * SUM(blocks) / (double)(SUM(blocksOf) + 1), percent[0], percent[1], percent[2]);
    Platform_Log("gpu: filter %s screens drawn while the cores enlarge (%s): the game picture's top in %lu "
                 "frames, the panel's screen in %lu", name, gEarlyOn > 0 ? "on" : "off", s->earlyTops,
                 s->earlyPanels);
    if (s->fullChecks)
        Platform_Log("gpu: filter %s whole picture checked (CVAOS_FULL_CHECK) in %lu frames: blocks that "
                     "differ %lu", name, s->fullChecks, s->fullWrong);
    Platform_Log("gpu: filter %s changed blocks: by the GPU's change map in %lu frames, compared by the "
                 "cores in %lu (change map %s); %lu frames checked: blocks changed but not in the map "
                 "%lu, in the map only %lu", name, s->diffUsed, s->diffCpu, gDiffReady > 0 ? "on" : "off",
                 s->diffChecks, SUM(diffMissed), SUM(diffExtra));
}

/* What copying shifted by the camera's step saved. */
static void LogShift(const struct FiltStats *s, const char *name)
{
    const struct FiltPartStats *p = s->part;
    double ms = (double)s->frames * CPU_TICKS_PER_MSEC;
    double frames = s->shiftFrames ? (double)s->shiftFrames : 1;

    Platform_Log("gpu: filter %s camera step: %lu frames moved, %lu reused (shifted map %s); per reused "
                 "frame blocks kept %.0f, shifted %.0f, enlarged %.0f; copying ms per frame: this core "
                 "%.3f, core 2 %.3f; checked: blocks whose input differs %lu, whose output differs %lu",
                 name, s->shiftSeen, s->shiftFrames, gShiftReady > 0 ? "on" : "off", SUM(kept) / frames,
                 SUM(shifted) / frames, SUM(shiftRest) / frames, p[0].shiftCopy / ms, p[1].shiftCopy / ms,
                 SUM(shiftBadIn), SUM(shiftBadOut));
    Platform_Log("gpu: filter %s camera step copied ahead (%s): %lu plans; block rows per reused frame "
                 "copied ahead by this core %.1f, core 2 %.1f, found copied %.1f", name,
                 gPreOn > 0 ? "on" : "off", s->prePlans, p[0].preRows / frames, p[1].preRows / frames,
                 SUM(preHit) / frames);
}

/* The enlargers' numbers since the last time into the log (every 600
 * frames, and when the filter or the way of sharing changes). */
void FiltStatsLog(const char *why)
{
    const struct FiltStats *s = &gFiltStats;
    const struct FiltPartStats *p = s->part;
    const char *name = gFiltNames[gFiltLast];
    double frames = (double)s->frames, ms = frames * CPU_TICKS_PER_MSEC;     /* ticks / ms: ms per frame */

    if (s->frames) {
        Platform_Log("gpu: filter %s (%s; %s): %lu frames; ms per frame: wait for the scene %.2f, read back "
                     "%.2f, enlarge %.2f (most %.2f) on %d core(s)", name, gFiltModeNames[gFiltMode], why,
                     s->frames, s->wait / ms, s->readBack / ms, s->enlarge / ms,
                     (double)s->enlargeMax / CPU_TICKS_PER_MSEC, gFiltParts);
        Platform_Log("gpu: filter %s scene: handed to the GPU, then %.2f ms until the filter waits for it, drawn "
                     "%.2f ms after it was handed over", name, s->beforeWait / ms, s->sceneGpu / ms);
        Platform_Log("gpu: filter %s parts, ms per frame: this core %.2f, core 2 %.2f, core 3 %.2f; starting "
                     "core 2 %.3f, core 3 %.3f; waiting for them %.2f; %lu frames over %.0f ms", name,
                     s->mine / ms, p[1].work / ms, p[2].work / ms, p[1].start / ms, p[2].start / ms,
                     s->waitThreads / ms, s->slow, FILT_SLOW_MS);
        Platform_Log("gpu: filter %s rows taken as they go, per frame - rows, pieces, new fronts, ms idle at the "
                     "end, times the last: this core %.1f %.1f %.2f %.2f %lu; core 2 %.1f %.1f %.2f %.2f %lu; "
                     "core 3 %.1f %.1f %.2f %.2f %lu", name,
                     p[0].rows / frames, p[0].pieces / frames, p[0].fronts / frames, p[0].idle / ms, p[0].last,
                     p[1].rows / frames, p[1].pieces / frames, p[1].fronts / frames, p[1].idle / ms, p[1].last,
                     p[2].rows / frames, p[2].pieces / frames, p[2].fronts / frames, p[2].idle / ms, p[2].last);
        if (s->reused)
            LogReuse(s, name);
        if (s->shiftSeen || s->shiftFrames)
            LogShift(s, name);
        Platform_Log("gpu: filter %s split, ms per frame (invalidate, compare, enlarge, clean; cache by %s): this "
                     "core %.3f %.3f %.2f %.3f; core 2 %.3f %.3f %.2f %.3f; core 3 %.3f %.3f %.2f %.3f",
                     name, gCacheSvc ? "svc" : "GSP (IPC)",
                     p[0].invalidate / ms, p[0].compare / ms, p[0].enlarge / ms, p[0].clean / ms,
                     p[1].invalidate / ms, p[1].compare / ms, p[1].enlarge / ms, p[1].clean / ms,
                     p[2].invalidate / ms, p[2].compare / ms, p[2].enlarge / ms, p[2].clean / ms);
        if (s->bandTicks[0] || s->bandTicks[1])
            Platform_Log("gpu: filter %s bands, ms per frame: data cache flush %.2f, band 0 read back %.2f after "
                         "it, band 1 %.2f after band 0; waiting for band 1: this core %.2f, core 2 %.2f, core 3 "
                         "%.2f; %lu waits given up", name, s->bandTicks[0] / ms, s->bandTicks[1] / ms,
                         s->bandTicks[2] / ms, p[0].bandWaited / ms, p[1].bandWaited / ms, p[2].bandWaited / ms,
                         s->bandTimeouts);
    }
    QueueTraceLog(name);
    PresentTraceLog();
    memset(&gFiltStats, 0, sizeof(gFiltStats));
}
