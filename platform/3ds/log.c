/* The log (stderr, log.txt) and the hang watchdog (hang.txt), both in
 * sdmc:/3ds/cvaos/. */
#define _GNU_SOURCE     /* fopencookie */
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "platform.h"
#include "host.h"

/* ---- log (stderr): to the PC when started by 3dslink, else to a file ----
 * stderr goes into a ring buffer in memory, the file gets only
 * - the start (LOG_START_FRAMES), the settings and the hardware found;
 * - the ring, the last minutes, once at the end: at exit and before the
 *   message of a fatal error (hang.txt has it after a freeze);
 * - everything as it comes while the overlay stats are on (Log_Follow), what
 *   the ring holds first: for reports of slow or wrong moments.
 * So an ordinary session writes the SD card twice, not every few seconds.
 *
 * A write to the SD card blocks for tens of milliseconds now and then, so a
 * thread of lower priority does it, while the main thread waits (V-blank,
 * GPU). Log_Flush writes in the caller's thread. */
#define LOG_RING 0x10000
#define LOG_START_FRAMES 300

static char sLogRing[LOG_RING], sLogOut[LOG_RING];
static size_t sLogHead, sLogTail;   /* written / taken; free-running */
static unsigned long sLogLost;      /* bytes overwritten before they were taken */
static volatile int sLogFollow = 1;
static LightLock sLogLock, sLogDrainLock;
static LightEvent sLogEvent;
static FILE *sLogFile;

static ssize_t LogCookieWrite(void *cookie, const char *buf, size_t n)
{
    size_t i;
    (void)cookie;
    LightLock_Lock(&sLogLock);
    for (i = 0; i < n; i++)
        sLogRing[sLogHead++ % LOG_RING] = buf[i];
    if (sLogHead - sLogTail > LOG_RING) {
        sLogLost += sLogHead - sLogTail - LOG_RING;
        sLogTail = sLogHead - LOG_RING;
    }
    LightLock_Unlock(&sLogLock);
    if (sLogFollow)
        LightEvent_Signal(&sLogEvent);
    return n;
}

void Log_Flush(void)
{
    size_t n = 0;
    unsigned long lost;

    if (!sLogFile)
        return;
    LightLock_Lock(&sLogDrainLock);
    LightLock_Lock(&sLogLock);
    while (sLogTail != sLogHead)
        sLogOut[n++] = sLogRing[sLogTail++ % LOG_RING];
    lost = sLogLost;
    sLogLost = 0;
    LightLock_Unlock(&sLogLock);
    if (lost)
        fprintf(sLogFile, "(%lu KiB of the log before this left out)\n", (lost + 1023) >> 10);
    if (n)
        fwrite(sLogOut, 1, n, sLogFile);
    fflush(sLogFile);
    LightLock_Unlock(&sLogDrainLock);
}

void Log_Follow(int on)
{
#ifdef CVAOS_DEV
    on = 1;     /* a development build writes everything */
#endif
    if (gPlatformFrame < LOG_START_FRAMES || !sLogFile)
        on = 1;
    if (on == sLogFollow)
        return;
    if (!on) {
        Platform_Log("log: from here in memory, written at the end (OVERLAY STATS on: written at once)");
        sLogFollow = 0;
    } else {
        sLogFollow = 1;
        LightEvent_Signal(&sLogEvent);
    }
}

static void LogThread(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&sLogEvent);
        Log_Flush();
    }
}

void Log_Open(void)
{
    static const cookie_io_functions_t io = { NULL, LogCookieWrite, NULL, NULL };
    FILE *f;
    s32 prio = 0x30;

    mkdir("sdmc:/3ds", 0777);
    mkdir(SD_DIR, 0777);
#ifdef CVAOS_DEV
    mkdir(SD_DIR "frames", 0777);
#endif
    if (__3dslink_host.s_addr) {
        u32 *buf = memalign(0x1000, 0x100000);
        if (buf && R_SUCCEEDED(socInit(buf, 0x100000)) && link3dsStdioForDebug() >= 0)
            return;
    }
    /* the run before stays as log-prev.txt: after a crash it is the one
     * that matters */
    remove(SD_DIR "log-prev.txt");
    rename(SD_DIR "log.txt", SD_DIR "log-prev.txt");
    sLogFile = fopen(SD_DIR "log.txt", "w");
    if (!sLogFile)
        return;
    LightLock_Init(&sLogLock);
    LightLock_Init(&sLogDrainLock);
    LightEvent_Init(&sLogEvent, RESET_ONESHOT);
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!(f = fopencookie(NULL, "w", io)) || !threadCreate(LogThread, NULL, 0x4000, prio + 1, -2, true)) {
        freopen(SD_DIR "log.txt", "a", stderr);    /* fall back to synchronous writes */
        setvbuf(stderr, NULL, _IOLBF, 0);
        return;
    }
    setvbuf(f, NULL, _IOLBF, 0);
    stderr = f;
    atexit(Log_Flush);
}

/* ---- hang watchdog ----
 * Higher-priority thread on the main core that checks gPlatformFrame every
 * 250 ms (paused during sleep since it counts thread-sleep ticks). If frames
 * stop for 3, 6, 12, 24, or 48 s, dumps main-thread stage, game state,
 * emulated fault counters, worker states, and unflushed log ring text
 * to hang.txt (avoiding floats so snprintf does not allocate). */
#define WATCH_TICK_NS 250000000LL
#define WATCH_FIRST 12              /* ticks: 3 s */

static char sWatchText[0x3000];

static void WatchWrite(const char *mode, const char *text, size_t n)
{
    FILE *f = fopen(SD_DIR "hang.txt", mode);

    if (f) {
        fwrite(text, 1, n, f);
        fclose(f);
    }
}

static void WatchReport(int ticks, unsigned long frame, unsigned long faults0)
{
    char game[192], workers[128];
    const char *stage = gPlatformStage;
    unsigned long faults = gFaultCount;
    int n;

    Debug_HangState(game, sizeof(game));
    Gpu_DescribeWorkers(workers, sizeof(workers));
    n = snprintf(sWatchText, sizeof(sWatchText),
                 "%s%s%s no frame for %d s (frame %lu)\n"
                 "  main thread: %s\n"
                 "  game: %s\n"
                 "  emulated accesses: %lu in all, %lu since the last frame; the last at pc 0x%08lx address 0x%08lx\n"
                 "  gpu: %s\n",
                 ticks == WATCH_FIRST ? "hang watchdog (" : "still",
                 ticks == WATCH_FIRST ? gBuildInfo : "", ticks == WATCH_FIRST ? "):" : "",
                 ticks / 4, frame, stage ? stage : "?", game, faults, faults - faults0,
                 (unsigned long)gFaultLastPc, (unsigned long)gFaultLastAddr, workers);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(sWatchText))
        n = sizeof(sWatchText) - 1;
    if (ticks == WATCH_FIRST) {
        /* the log lines the log thread has not written (taken without the
         * lock: the main thread is stuck, the thread below it too) */
        size_t head = sLogHead, tail = sLogTail, len = head - tail, i;
        if (len > LOG_RING)
            len = LOG_RING;
        if (len > sizeof(sWatchText) - (size_t)n - 64)
            len = sizeof(sWatchText) - (size_t)n - 64, tail = head - len;
        n += snprintf(sWatchText + n, sizeof(sWatchText) - (size_t)n, "  log not yet written (%lu bytes):\n",
                      (unsigned long)(head - sLogTail));
        for (i = 0; i < len; i++)
            sWatchText[n++] = sLogRing[(tail + i) % LOG_RING];
        sWatchText[n++] = '\n';
    }
    WatchWrite(ticks == WATCH_FIRST ? "w" : "a", sWatchText, (size_t)n);
}

static void WatchThread(void *arg)
{
    unsigned long last = gPlatformFrame, faults0 = gFaultCount;
    int ticks = 0, next = WATCH_FIRST;

    (void)arg;
    for (;;) {
        unsigned long frame;
        const char *stage;

        svcSleepThread(WATCH_TICK_NS);
        frame = gPlatformFrame;
        stage = gPlatformStage;
        if (frame != last) {
            if (ticks >= WATCH_FIRST) {
                int n = snprintf(sWatchText, sizeof(sWatchText), "frames again after %d s (frame %lu)\n", ticks / 4,
                                 frame);
                if (n > 0 && (size_t)n < sizeof(sWatchText))
                    WatchWrite("a", sWatchText, (size_t)n);
                Platform_Log("hang watchdog: frames again after %d s, see hang.txt", ticks / 4);
            }
            last = frame;
            faults0 = gFaultCount;
            ticks = 0;
            next = WATCH_FIRST;
            continue;
        }
        /* not before the game runs; not in the HOME menu */
        if (frame < 60 || (stage && !strncmp(stage, "present: aptMainLoop", 20))) {
            ticks = 0;
            next = WATCH_FIRST;
            continue;
        }
        if (++ticks == next && next <= 16 * WATCH_FIRST) {
            WatchReport(ticks, frame, faults0);
            next *= 2;
        }
    }
}

void Watch_Start(void)
{
    s32 prio = 0x30;

    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!threadCreate(WatchThread, NULL, 0x4000, prio > 0x18 ? prio - 1 : 0x18, -2, true))
        Platform_Log("hang watchdog: no thread");
}
