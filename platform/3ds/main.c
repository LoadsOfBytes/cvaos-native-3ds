/* Nintendo 3DS host: entry point and memory layout.
 *
 * The GBA memory regions are placed at their GBA addresses:
 * ROM (0x08000000) and SRAM (0x0E000000) are ordinary heap allocations at
 * those addresses; EWRAM, IWRAM, I/O, palette, VRAM and OAM come from one
 * heap block mirrored to their addresses with svcControlMemory(MEMOP_MAP).
 * The libctru heap is moved to 0x09000000 to keep 0x08000000 free.
 * The RAM mirrors and accesses through NULL are handled by fault.c.
 *
 * Files: sdmc:/3ds/cvaos/rom.gba (your ROM: rom.c), romfs:/funcmap.txt (built with
 * the program); the save: storage.c. */
#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "screens.h"
#include "options.h"
#include "dev.h"
#include "host.h"
#include "version.h"
#include "build_id.h"     /* CVAOS_BUILD: the commit (Makefile) */
#ifdef CVAOS_DEV
#include "dev_3ds.h"
#endif

#define RW (MEMPERM_READ | MEMPERM_WRITE)
#define HEAP_BASE 0x09000000u
#define BACK_BASE 0x0D800000u   /* backing block of the mirrored regions */

void AgbMain(void);

const char gBuildInfo[] = "cvaos-native-3ds " CVAOS_VERSION_SHOWN " (" CVAOS_BUILD "), built " __DATE__ " " __TIME__;

u32 __stacksize__ = 0x100000;

/* ---- heaps ---- */

extern char *fake_heap_start, *fake_heap_end;
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

void __system_allocateHeaps(void)
{
    Handle rl = 0;
    s64 maxCommit = 0, curCommit = 0;
    ResourceLimitType t = RESLIMIT_COMMIT;
    u32 tmp, remaining;

    svcGetResourceLimit(&rl, CUR_PROCESS_HANDLE);
    svcGetResourceLimitLimitValues(&maxCommit, rl, &t, 1);
    svcGetResourceLimitCurrentValues(&curCommit, rl, &t, 1);
    svcCloseHandle(rl);
    remaining = (u32)(maxCommit - curCommit) & ~0xFFFu;

    /* keep 10 MiB for the GBA regions (ROM 8 MiB, RAM/VRAM block, SRAM) */
    /* GPU textures, vertices: an enlarger with 3D on needs over 16 MiB. An
     * Old 3DS has about 22 MiB left for the heap then; the game takes 3. */
    __ctru_linear_heap_size = 0x01800000;
    __ctru_heap_size = remaining - 0x00A00000 - __ctru_linear_heap_size;
    if (__ctru_heap_size > 0x04000000)
        __ctru_heap_size = 0x04000000;     /* 0x09000000-0x0D000000 */
    __ctru_heap = HEAP_BASE;
    if (R_FAILED(svcControlMemory(&tmp, __ctru_heap, 0, __ctru_heap_size, MEMOP_ALLOC, RW)))
        svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size,
                                  MEMOP_ALLOC_LINEAR, RW)))
        svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}

/* ---- fatal errors: message on the top screen, START returns ---- */

void Platform_Fatal(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    fprintf(stderr, "fatal: %s\n", msg);
    fflush(stderr);
    Log_Flush();
    gfxExit();
    gfxInitDefault();
    consoleInit(GFX_TOP, NULL);
    printf("cvaos: fatal error\n\n%s", msg);
    printf("\n\nSTART = exit\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    exit(1);
}

/* ---- GBA memory ---- */

static const struct {
    u32 addr, size, off;
} sMirrored[] = {
    { 0x02000000, 0x40000, 0x00000 },   /* EWRAM */
    { 0x03000000, 0x08000, 0x40000 },   /* IWRAM */
    { 0x04000000, 0x01000, 0x48000 },   /* I/O */
    { 0x05000000, 0x01000, 0x49000 },   /* palette */
    { 0x06000000, 0x18000, 0x4A000 },   /* VRAM */
    { 0x07000000, 0x01000, 0x62000 },   /* OAM */
};
#define NUM_MIRRORED (sizeof(sMirrored) / sizeof(sMirrored[0]))
#define BACK_SIZE 0x63000

/* sMapped: 0 = not mapped, 1 = svcControlMemory, 2 = svcControlProcessMemory.
 * The real kernel refuses MEMOP_MAP outside the heap region in
 * svcControlMemory (0xE0E01BF5) but allows it through
 * svcControlProcessMemory on our own process; the emulator allows both. */
static int sMapped[NUM_MIRRORED], sRomUp, sSramUp, sBackUp;
static Handle sSelf;

static void UnmapMemory(void)
{
    u32 out;
    unsigned i;

    for (i = 0; i < NUM_MIRRORED; i++) {
        if (sMapped[i] == 1)
            svcControlMemory(&out, sMirrored[i].addr, BACK_BASE + sMirrored[i].off,
                             sMirrored[i].size, MEMOP_UNMAP, 0);
        else if (sMapped[i] == 2)
            svcControlProcessMemory(sSelf, sMirrored[i].addr, BACK_BASE + sMirrored[i].off,
                                    sMirrored[i].size, MEMOP_UNMAP, 0);
    }
    if (sBackUp)
        svcControlMemory(&out, BACK_BASE, 0, BACK_SIZE, MEMOP_FREE, 0);
    if (sSramUp)
        svcControlMemory(&out, 0x0E000000, 0, 0x10000, MEMOP_FREE, 0);
    if (sRomUp)
        svcControlMemory(&out, 0x08000000, 0, 0x800000, MEMOP_FREE, 0);
}

void Platform_MapMemory(const char *romPath)
{
    u32 out;
    unsigned i;
    Result r;

    atexit(UnmapMemory);    /* registered first: runs after the save is written (Save_Load) */
    if (R_FAILED(r = svcControlMemory(&out, 0x08000000, 0, 0x800000, MEMOP_ALLOC, RW)))
        Platform_Fatal("cannot allocate ROM at 0x08000000 (%08lx)", (u32)r);
    sRomUp = 1;
    if (R_FAILED(r = svcControlMemory(&out, 0x0E000000, 0, 0x10000, MEMOP_ALLOC, RW)))
        Platform_Fatal("cannot allocate SRAM at 0x0E000000 (%08lx)", (u32)r);
    sSramUp = 1;
    if (R_FAILED(r = svcControlMemory(&out, BACK_BASE, 0, BACK_SIZE, MEMOP_ALLOC, RW)))
        Platform_Fatal("cannot allocate GBA RAM (%08lx)", (u32)r);
    sBackUp = 1;
    memset((void *)BACK_BASE, 0, BACK_SIZE);
    for (i = 0; i < NUM_MIRRORED; i++) {
        r = svcControlMemory(&out, sMirrored[i].addr, BACK_BASE + sMirrored[i].off,
                             sMirrored[i].size, MEMOP_MAP, RW);
        if (R_SUCCEEDED(r)) {
            sMapped[i] = 1;
            continue;
        }
        if (!sSelf && R_FAILED(svcDuplicateHandle(&sSelf, CUR_PROCESS_HANDLE)))
            sSelf = 0;
        if (sSelf)
            r = svcControlProcessMemory(sSelf, sMirrored[i].addr, BACK_BASE + sMirrored[i].off,
                                        sMirrored[i].size, MEMOP_MAP, RW);
        if (R_FAILED(r))
            Platform_Fatal("cannot map GBA memory at %08lx (%08lx)", sMirrored[i].addr, (u32)r);
        sMapped[i] = 2;
    }
    Save_Load();
    Rom_Load(romPath);
    Platform_Log("patched %u GBA function pointers in ROM", Platform_PatchRomFuncPointers());
}

#ifdef CVAOS_DEV
/* sdmc:/3ds/cvaos/env.txt: optional NAME=VALUE lines, set as environment
 * variables (the CVAOS_* development options: CVAOS_INPUT,
 * CVAOS_DUMP, CVAOS_DUMPDIR, CVAOS_FRAMES, ...). */
static void LoadEnv(void)
{
    static char line[8192];     /* CVAOS_INPUT of a fuzz scenario is ~4 KB */
    FILE *f = fopen(SD_DIR "env.txt", "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '='), *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r'))
            *--end = 0;
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
    }
    fclose(f);
}
#endif

int main(void)
{
    const char *frames;
    u64 t[4];

    t[0] = svcGetSystemTick();
    Loading_Start();
    Log_Open();
#ifdef CVAOS_DEV
    LoadEnv();
    Model_Start();
#endif
    Console_SetCpuSpeed();
    Platform_Log("%s", gBuildInfo);
    Platform_Log("console: %s", Console_IsNew3DS() ? "New 3DS" : "Old 3DS");
    Platform_Log("cpu: %s; heap %lu KiB, linear heap %lu KiB", Console_IsNew3DS()
                 ? "804 MHz, L2 cache" : "268 MHz, no L2 cache",
                 (unsigned long)__ctru_heap_size >> 10, (unsigned long)__ctru_linear_heap_size >> 10);
    t[1] = svcGetSystemTick();
    if (Dev_Env("CVAOS_MEMTEST"))
        Mem_SelfTest();     /* memfast.c: the memcpy/memset everything uses */
    frames = Dev_Env("CVAOS_FRAMES");
    romfsInit();
    Fault_Install();
    Platform_LoadFuncMap("romfs:/funcmap.txt");
    t[2] = svcGetSystemTick();
    Platform_MapMemory(SD_DIR "rom.gba");
    t[3] = svcGetSystemTick();
    Platform_Log("start: %.0f ms, tables %.0f ms, save and ROM %.0f ms", (double)(t[1] - t[0]) / CPU_TICKS_PER_MSEC,
                 (double)(t[2] - t[1]) / CPU_TICKS_PER_MSEC, (double)(t[3] - t[2]) / CPU_TICKS_PER_MSEC);
    /* what the player should know before the game (not in scripted runs) */
    if (!Dev_Env("CVAOS_INPUT") && !Dev_Env("CVAOS_FRAMES")) {
        Rom_Warn();
        Sound_Warn();
    }
    /* the defaults here, which options.txt goes over: the game on the top
     * screen, as large as fits on both, with SCALE2X on a New 3DS */
    gScreenLayout.dual = 1;
    gScreenLayout.gameOnTop = 1;
    gOptions.scale[0] = Options_ScaleCount(0) - 1;
    gOptions.scale[1] = Options_ScaleCount(1) - 1;
    if (Platform_FilterAvailable(FILTER_SCALE2X))
        gOptions.filter = FILTER_SCALE2X;
    Screens_Init();
    Platform_FrameSetup(frames ? strtoul(frames, NULL, 0) : 0, Platform_VideoInit());
    Watch_Start();
    Platform_Log("starting AgbMain");
    AgbMain();
    return 2;
}

/* The program image (and its .bss) starts at 0x00100000, below EWRAM. */
int Platform_IsHostMemory(uint32_t addr)
{
    return addr >= 0x00100000 && addr < 0x02000000;
}
