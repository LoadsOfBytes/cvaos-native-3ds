/* Files on the SD card: the background writer (options, save, spoiler log)
 * and the save, which follows the game's SRAM (0x0E000000). */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "host.h"

#define SRAM 0x0E000000u

const char *Platform_OptionsPath(void)
{
    return SD_DIR "options.txt";
}

/* ---- background file writer (options, save, spoiler log) ----
 * SD writes can stall for hundreds of milliseconds, so writes are queued to a
 * lower-priority thread (keeping only the latest snapshot per file) and
 * drained synchronously at exit. Each write goes to NAME.tmp first before
 * replacing NAME so power loss leaves either the old file or a complete .tmp. */
#define WRITE_SLOTS 3   /* the settings, the save, a spoiler log */
#define WRITE_MAX 0x10000
static struct {
    char path[256];
    char data[WRITE_MAX];
    size_t size;
    int pending;
} sWrites[WRITE_SLOTS];
static int sWriterUp = -1;
static LightLock sWriteLock, sWriteDrainLock;
static LightEvent sWriteEvent;
static volatile int sWriteFailed;   /* a file could not be written */

static void WriteOut(const char *path, const void *data, size_t size)
{
    char tmp[264];
    FILE *f;
    int ok;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    ok = f && fwrite(data, 1, size, f) == size;
    /* a full card may only show when the file is closed */
    if (f && fclose(f))
        ok = 0;
    if (!ok) {
        Platform_Log("cannot write %s", tmp);
        sWriteFailed = 1;
        remove(tmp);
        return;
    }
    remove(path);
    if (rename(tmp, path)) {
        Platform_Log("cannot rename %s", tmp);
        sWriteFailed = 1;
    }
}

static void WritePending(void)
{
    static char path[256], data[WRITE_MAX];
    size_t size;
    int i;

    LightLock_Lock(&sWriteDrainLock);
    for (i = 0; i < WRITE_SLOTS; i++) {
        LightLock_Lock(&sWriteLock);
        size = sWrites[i].pending ? sWrites[i].size : 0;
        if (sWrites[i].pending) {
            memcpy(path, sWrites[i].path, sizeof(path));
            memcpy(data, sWrites[i].data, size);
        }
        sWrites[i].pending = 0;
        LightLock_Unlock(&sWriteLock);
        if (size)
            WriteOut(path, data, size);
    }
    LightLock_Unlock(&sWriteDrainLock);
}

static void WriterThread(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&sWriteEvent);
        WritePending();
    }
}

void Platform_WriteFile(const char *path, const void *data, size_t size)
{
    int i;

    if (sWriterUp < 0) {
        s32 prio = 0x30;
        LightLock_Init(&sWriteLock);
        LightLock_Init(&sWriteDrainLock);
        LightEvent_Init(&sWriteEvent, RESET_ONESHOT);
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        sWriterUp = threadCreate(WriterThread, NULL, 0x4000, prio + 1, -2, true) != NULL;
        atexit(WritePending);
    }
    if (size > WRITE_MAX)
        size = WRITE_MAX;
    LightLock_Lock(&sWriteLock);
    /* the file's slot, or a free one */
    for (i = 0; i < WRITE_SLOTS; i++)
        if (!strcmp(sWrites[i].path, path))
            break;
    if (i == WRITE_SLOTS)
        for (i = 0; i < WRITE_SLOTS; i++)
            if (!sWrites[i].path[0])
                break;
    /* or one already written (each new game's spoiler log has its own name) */
    if (i == WRITE_SLOTS)
        for (i = 0; i < WRITE_SLOTS; i++)
            if (!sWrites[i].pending)
                break;
    if (i < WRITE_SLOTS) {
        snprintf(sWrites[i].path, sizeof(sWrites[i].path), "%s", path);
        memcpy(sWrites[i].data, data, size);
        sWrites[i].size = size;
        sWrites[i].pending = 1;
    }
    LightLock_Unlock(&sWriteLock);
    if (i == WRITE_SLOTS)
        WriteOut(path, data, size);     /* every slot waiting: not expected */
    else if (sWriterUp)
        LightEvent_Signal(&sWriteEvent);
    else
        WritePending();
}

/* ---- the save ----
 * Save_Watch scans the SRAM between frames, so that no write is seen half
 * done, SAVE_CHUNK bytes a frame (all of it in 32 frames). On a change the
 * whole save goes to the writer, at most once in SAVE_CHECK frames; what is
 * left at exit is written then. */
#define SAVE_PATH SD_DIR "cvaos.sav"
#define SAVE_CHECK 30
#define SAVE_CHUNK 0x800
static uint8_t sSramWritten[0x10000];   /* the SRAM as last handed to the writer */
static int sLoaded;                     /* Save_Load has run */

/* At exit: a change not handed to the writer yet, or a write that failed. */
static void WriteSave(void)
{
    if (sWriteFailed || memcmp(sSramWritten, (const void *)SRAM, sizeof(sSramWritten)))
        WriteOut(SAVE_PATH, (const void *)SRAM, 0x10000);
}

/* A save of at least size bytes into the SRAM; the rest stays erased. */
static int ReadSave(const char *path, size_t size)
{
    FILE *f = fopen(path, "rb");
    size_t n;

    memset((void *)SRAM, 0xFF, 0x10000);   /* erased flash/SRAM */
    if (!f)
        return 0;
    n = fread((void *)SRAM, 1, 0x10000, f);
    fclose(f);
    if (n >= size) {
        Platform_Log(n == 0x10000 ? "loaded save" : "loaded save (%u bytes)", (unsigned)n);
        return 1;
    }
    Platform_Log("%s is incomplete (%u bytes)", path, (unsigned)n);
    memset((void *)SRAM, 0xFF, 0x10000);
    return 0;
}

void Save_Load(void)
{
    /* 32 KiB: the cartridge's size, which emulators write. The .tmp:
     * switched off between writing it and its replacing the save; it does
     * so now, before the next write starts with it. */
    if (!ReadSave(SAVE_PATH, 0x8000) && ReadSave(SAVE_PATH ".tmp", 0x10000)) {
        remove(SAVE_PATH);
        rename(SAVE_PATH ".tmp", SAVE_PATH);
    }
    memcpy(sSramWritten, (const void *)SRAM, 0x10000);
    atexit(WriteSave);
    sLoaded = 1;
}

void Save_Watch(void)
{
    static unsigned at, wait;
    static int changed;

    if (!sLoaded)
        return;
    if (wait)
        wait--;
    if (!changed) {
        changed = memcmp(sSramWritten + at, (const uint8_t *)SRAM + at, SAVE_CHUNK) != 0;
        at = (at + SAVE_CHUNK) % 0x10000;
    }
    if (!changed || wait)
        return;
    changed = 0;
    wait = SAVE_CHECK;
    memcpy(sSramWritten, (const void *)SRAM, 0x10000);
    Platform_WriteFile(SAVE_PATH, sSramWritten, 0x10000);
    Platform_Log("save changed: written in the background");
}
