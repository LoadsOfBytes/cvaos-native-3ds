/* 3DS GPU renderer (gpu.c): the CPU cache upkeep for what the GPU reads,
 * and the helper threads on the New 3DS's cores 2 and 3. */
#include "gpu_internal.h"

/* ---- CPU cache ----
 * Textures and vertices live in cached linear memory that the GPU reads
 * from FCRAM, so the CPU's writes are cleaned out of the cache before the
 * GPU uses them; the read-back buffer is invalidated before the CPU reads
 * what the transfer engine wrote. The kernel calls are tried first (no
 * round trip through the GSP service); GSPGPU is the fallback. */
int gCacheSvc = 1;

/* Dirty linear-memory ranges (textures, vertices, indices) are batched,
 * coalesced across small gaps, and cleaned by exact address before GPU
 * submission. A dummy 256 KiB window only cleans all of L1 (16 KiB on Old
 * 3DS); on New 3DS svcStoreProcessDataCache only cleans the requested range
 * in the 2 MiB L2C-310 cache, leaving modified textures, vertices, and
 * command lists dirty in L2. If a frame overflows DIRTY_MAX disjoint ranges
 * or DIRTY_ALL_BYTES, CleanAll flushes the linear heap through GSP so both
 * L1 and L2 are coherent on Old and New 3DS alike. */
#define DIRTY_MAX 128
#define DIRTY_MERGE_GAP 128u
#define DIRTY_ALL_BYTES (1024u * 1024)

static struct { uintptr_t start, end; } sDirty[DIRTY_MAX];
static int sNumDirty, sDirtyAll, sFrameCleanAll;
static size_t sDirtyBytes;
unsigned gFrameCleans;       /* calls of the last frame, 0 = whole heap */

void DirtyBeginFrame(void)
{
    gFrameCleans = 0;
    sFrameCleanAll = 0;
}

void MarkDirty(const void *p, size_t size)
{
    uintptr_t a, b;
    int i;

    if (!size || sDirtyAll)
        return;
    a = (uintptr_t)p & ~(uintptr_t)31;
    b = ((uintptr_t)p + size + 31) & ~(uintptr_t)31;
    for (i = 0; i < sNumDirty && sDirty[i].end + DIRTY_MERGE_GAP < a; i++)
        ;
    if (i < sNumDirty && b + DIRTY_MERGE_GAP >= sDirty[i].start) {
        size_t oldSpan = (size_t)(sDirty[i].end - sDirty[i].start);
        if (a < sDirty[i].start)
            sDirty[i].start = a;
        if (b > sDirty[i].end)
            sDirty[i].end = b;
        while (i + 1 < sNumDirty && sDirty[i].end + DIRTY_MERGE_GAP >= sDirty[i + 1].start) {
            oldSpan += (size_t)(sDirty[i + 1].end - sDirty[i + 1].start);
            if (sDirty[i + 1].end > sDirty[i].end)
                sDirty[i].end = sDirty[i + 1].end;
            memmove(&sDirty[i + 1], &sDirty[i + 2], (size_t)(sNumDirty - i - 2) * sizeof(sDirty[0]));
            sNumDirty--;
        }
        sDirtyBytes += (size_t)(sDirty[i].end - sDirty[i].start) - oldSpan;
    } else {
        if (sNumDirty == DIRTY_MAX) {
            sDirtyAll = 1;
            return;
        }
        memmove(&sDirty[i + 1], &sDirty[i], (size_t)(sNumDirty - i) * sizeof(sDirty[0]));
        sDirty[i].start = a;
        sDirty[i].end = b;
        sNumDirty++;
        sDirtyBytes += (size_t)(b - a);
    }
    if (sDirtyBytes > DIRTY_ALL_BYTES)
        sDirtyAll = 1;
}

/* Flush the whole linear heap through GSP (L1 + New 3DS L2 coherent). */
void CleanAll(void)
{
    extern u32 __ctru_linear_heap, __ctru_linear_heap_size;

    GSPGPU_FlushDataCache((void *)__ctru_linear_heap, __ctru_linear_heap_size);
}

void CleanDirty(void)
{
    int i;
    if (sDirtyAll) {
        CleanAll();
        sFrameCleanAll = 1;
        gFrameCleans = 0;
    } else {
        for (i = 0; i < sNumDirty; i++)
            CacheStore((const void *)sDirty[i].start, (size_t)(sDirty[i].end - sDirty[i].start));
        if (!sFrameCleanAll)
            gFrameCleans += (unsigned)sNumDirty;
    }
    sNumDirty = 0;
    sDirtyAll = 0;
    sDirtyBytes = 0;
}

/* ---- helper threads on the New 3DS's cores 2 and 3 ----
 * The game runs on core 0; core 1 is left to system services (taking CPU time
 * there starves GSP). Cores 2 and 3 run persistent worker threads for parts 1
 * and 2 while the caller runs part 0. Each core cleans its own L1 cache
 * writes for the GPU. Disabled on Old 3DS (no extra cores). */
static Thread sWorkerThread[WORKER_PARTS];
static LightEvent sWorkerGo[WORKER_PARTS], sWorkerDone[WORKER_PARTS];
/* per thread: its job (GPU PASS TIMES: core 2 watches the queue while
 * this core enlarges alone - a job given to no thread changes nothing) */
static void (*volatile sWorkerJob[WORKER_PARTS])(int part);
int gWorkers;                /* threads in use: parts 1 .. gWorkers */

/* Pre-woken workers (WorkersWake): waking via LightEvent when band 0 finishes
 * incurs OS wakeup latency, so workers are woken at scene start and spin in
 * WORKER_SPIN while performing idle work (ShiftPreRow) until dispatched. */
enum { WORKER_ASLEEP, WORKER_SPIN, WORKER_JOB };
static volatile int sWorkerState[WORKER_PARTS];
#define WORKER_SPIN_MS 30           /* back to sleep if no job came by then */

static void WorkerMain(void *arg)
{
    int part = (int)(intptr_t)arg;

    for (;;) {
        LightEvent_Wait(&sWorkerGo[part]);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&sWorkerState[part], __ATOMIC_ACQUIRE) == WORKER_SPIN) {
            u64 t0 = svcGetSystemTick();
            unsigned spins = 0;
            int st;
            while ((st = __atomic_load_n(&sWorkerState[part], __ATOMIC_ACQUIRE)) == WORKER_SPIN) {
                if (WorkerIdle(part))
                    continue;
                SpinPause();
                /* (the clock - a system call - every 256 rounds only) */
                if (!(++spins & 255) && svcGetSystemTick() - t0 > (u64)WORKER_SPIN_MS * CPU_TICKS_PER_MSEC) {
                    int exp = WORKER_SPIN;
                    if (__atomic_compare_exchange_n(&sWorkerState[part], &exp, WORKER_ASLEEP, 0, __ATOMIC_SEQ_CST,
                                                    __ATOMIC_SEQ_CST))
                        break;
                }
            }
            if (__atomic_load_n(&sWorkerState[part], __ATOMIC_ACQUIRE) != WORKER_JOB)
                continue;   /* asleep again (a job later comes with the event) */
        }
        sWorkerJob[part](part);
        __atomic_store_n(&sWorkerState[part], WORKER_ASLEEP, __ATOMIC_SEQ_CST);
        LightEvent_Signal(&sWorkerDone[part]);
    }
}

/* (Again when a development build switches the model: between frames.) */
void WorkersInit(void)
{
    static const int core[WORKER_PARTS] = { 0, 2, 3 };
    static int made;
    int p;

    WorkersCalm();
    /* an Old 3DS has no cores 2 and 3: none is even tried there */
    for (p = made + 1; p < WORKER_PARTS && Console_IsNew3DS() && !Dev_Env("CVAOS_ONE_CORE"); p++) {
        LightEvent_Init(&sWorkerGo[p], RESET_ONESHOT);
        LightEvent_Init(&sWorkerDone[p], RESET_ONESHOT);
        if (!(sWorkerThread[p] = threadCreate(WorkerMain, (void *)(intptr_t)p, 0x4000, 0x18, core[p], true)))
            break;
        made = p;
    }
    gWorkers = Console_IsNew3DS() ? made : 0;
    Platform_Log("gpu: helper threads: %s", gWorkers == 2 ? "cores 2 and 3" : gWorkers ? "core 2 only" : "none");
}

void WorkersGo(void (*job)(int part), int n)
{
    int p;

    for (p = 1; p < n; p++)
        sWorkerJob[p] = job;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (p = 1; p < n; p++) {
        int exp = WORKER_SPIN;
        /* spinning: it takes the job at once; else woken for it */
        if (__atomic_compare_exchange_n(&sWorkerState[p], &exp, WORKER_JOB, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        __atomic_store_n(&sWorkerState[p], WORKER_JOB, __ATOMIC_SEQ_CST);
        LightEvent_Signal(&sWorkerGo[p]);
    }
}

/* Parts 1 .. n - 1 woken ahead of a job (spinning until it comes). */
void WorkersWake(int n)
{
    int p;

    for (p = 1; p < n && p <= gWorkers; p++) {
        int exp = WORKER_ASLEEP;
        if (__atomic_compare_exchange_n(&sWorkerState[p], &exp, WORKER_SPIN, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            LightEvent_Signal(&sWorkerGo[p]);
    }
}

static void NoJob(int part)
{
    (void)part;
}

/* Threads still spinning (a frame without the job they were woken for)
 * given an empty one, so that none goes on. */
void WorkersCalm(void)
{
    int p, n = 1;

    for (p = 1; p <= gWorkers; p++)
        if (__atomic_load_n(&sWorkerState[p], __ATOMIC_ACQUIRE) == WORKER_SPIN)
            n = p + 1;
    if (n > 1) {
        WorkersGo(NoJob, n);
        WorkersWait(n);
    }
}

void WorkersWait(int n)
{
    int p;

    for (p = 1; p < n; p++)
        STAGE_WAIT("gpu: waiting for a helper core", LightEvent_Wait(&sWorkerDone[p]));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* The helper threads' states, for the hang watchdog (log.c; read from
 * another thread). */
void Gpu_DescribeWorkers(char *buf, size_t size)
{
    static const char *const names[] = { "asleep", "spinning", "on a job" };
    int p, n = snprintf(buf, size, "%d helper thread(s)", gWorkers);

    for (p = 1; p <= gWorkers && n >= 0 && (size_t)n < size; p++) {
        int st = __atomic_load_n(&sWorkerState[p], __ATOMIC_ACQUIRE);
        n += snprintf(buf + n, size - (size_t)n, ", part %d %s", p, st >= 0 && st <= 2 ? names[st] : "?");
    }
}
