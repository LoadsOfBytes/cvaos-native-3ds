/* The text over the panel screen: OPTIONS' OVERLAY STATS, refreshed
 * every second, and short notes.
 *
 * The stats are of the last second, times in ms as average / longest:
 *   FPS, V-blanks missed (and in all since the start)
 *   CPU    the frame's work without the waiting for the GPU
 *   GPU    its drawing
 *   FILTER the filter shown; the CPU's time for it (the enlargers) */
#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "platform.h"
#include "options.h"
#include "dev.h"
#include "host.h"
#ifdef CVAOS_DEV
#include "dev_3ds.h"
#endif

/* average and longest of a time (ms) over the second */
struct Time {
    double sum, max;
};

static int sForced = -1;        /* the stats shown whatever OPTIONS says (CVAOS_STATS=1, the lab) */
static u64 sStart;              /* the second's; 0: none counted */
static unsigned sFrames;
static unsigned long sMissed;   /* the total when the second began */
static struct Time sCpu, sGpu, sFilter;
static char sStats[128];        /* the lines of the last whole second */
static char sNote[48];
static u64 sNoteUntil;

static void Time_Add(struct Time *t, double ms)
{
    t->sum += ms;
    if (ms > t->max)
        t->max = ms;
}

void Status_Show(void)
{
    sForced = 1;
}

void Status_Note(const char *text)
{
    snprintf(sNote, sizeof(sNote), "%s", text);
    sNoteUntil = svcGetSystemTick() + 2000 * (u64)CPU_TICKS_PER_MSEC;
}

void Platform_Note(const char *text)
{
    Status_Note(text);
}

/* Counts the frame; every second the lines are made and the next begins. */
static void Count(u64 now, double cpu, unsigned long missed)
{
    double ms = CPU_TICKS_PER_MSEC;
    float filterMs;
    const char *filter = Gpu_FilterShown(&filterMs);

    if (sStart) {
        sFrames++;
        Time_Add(&sCpu, cpu);
        Time_Add(&sGpu, Gpu_DrawingMs());
        Time_Add(&sFilter, filterMs);
        if (now - sStart < 1000 * ms)
            return;
        int n = snprintf(sStats, sizeof(sStats),
                         "FPS %.1f  MISSED %lu (%lu)  MS AVG/MAX\nCPU %.1f/%.1f  GPU %.1f/%.1f\nFILTER %s",
                         sFrames * 1000.0 * ms / (now - sStart), missed - sMissed, missed, sCpu.sum / sFrames, sCpu.max,
                         sGpu.sum / sFrames, sGpu.max, filter);
        if (sFilter.max > 0)
            snprintf(sStats + n, sizeof(sStats) - (size_t)n, " %.1f/%.1f", sFilter.sum / sFrames, sFilter.max);
    }
    sStart = now;
    sFrames = 0;
    sMissed = missed;
    memset(&sCpu, 0, sizeof(sCpu));
    memset(&sGpu, 0, sizeof(sGpu));
    memset(&sFilter, 0, sizeof(sFilter));
}

/* Once a frame, at the V-blank (tick now): work is the frame's CPU time, prof
 * its profile, missed the total of missed V-blanks. */
void Status_Update(u64 now, u64 work, const u64 *prof, unsigned long missed)
{
    static char shown[192];
    char text[192];
    int overlay;

    if (sForced < 0) {
        const char *e = Dev_Env("CVAOS_STATS");
        sForced = e && *e == '1';
    }
    overlay = gOptions.overlay || sForced;
    Log_Follow(overlay);
    if (overlay) {
        u64 waiting = prof[PROF_GPU_SYNC] + prof[PROF_GPU_WAIT];
        Count(now, (double)(work > waiting ? work - waiting : 0) / CPU_TICKS_PER_MSEC, missed);
    } else {
        sStart = 0;
        sStats[0] = 0;
    }

    /* a note goes below the stats, alone above the panel's picture */
    snprintf(text, sizeof(text), "%s%s%s", sStats, sStats[0] && now < sNoteUntil ? "\n" : "",
             now < sNoteUntil ? sNote : "");
#ifdef CVAOS_DEV
    if (Lab_Note()[0])
        snprintf(text, sizeof(text), "%s\n%s", sStats, Lab_Note());
#endif
    if (strcmp(text, shown)) {
        memcpy(shown, text, sizeof(shown));
        Gpu_SetOsd(text[0] ? text : NULL);
    }
}
