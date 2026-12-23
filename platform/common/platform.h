/* Interface between the shared platform code (platform/common) and the
 * backend (platform/3ds: memory mapping, fault handling, video, input, sound). */
#ifndef CVAOS_PLATFORM_H
#define CVAOS_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#define IO16(off) (*(volatile uint16_t *)(0x04000000 + (off)))
#define IO32(off) (*(volatile uint32_t *)(0x04000000 + (off)))

/* common */
extern unsigned long gPlatformFrame;
void Platform_FrameSetup(unsigned long maxFrames, int windowed);
void Platform_VBlank(void);
void Platform_FrameEnd(void);
void Platform_RenderFrame(void);
void Platform_Log(const char *fmt, ...);
void Platform_LoadFuncMap(const char *path);
unsigned Platform_PatchRomFuncPointers(void);
uint32_t Platform_LookupGbaFunc(uint32_t gba);
void Platform_AudioPush(const int8_t *samples, int count, int rate);
void Debug_WatchState(unsigned long frame);
void Platform_PrivatizeMemory(void);
void Debug_Where(char *buf, size_t size);
/* What the main thread is doing: set at the steps of a frame, read by the
 * 3DS hang watchdog (platform/3ds/log.c) when the frames stop. */
extern const char *volatile gPlatformStage;
void Debug_HangState(char *buf, size_t size);

/* host */
void Platform_MapMemory(const char *romPath);
int Platform_EmulateLowAccess(void *ucontext, uint32_t faultAddr, unsigned long frame);
int Platform_EmulateDivide(void *ucontext, unsigned long frame);
/* Port memory below EWRAM (the 3DS loads the program at 0x00100000): such
 * addresses are not the GBA BIOS area / a NULL pointer. */
int Platform_IsHostMemory(uint32_t addr);

/* Draw a scene on the GPU into fb (240x160 XRGB8888); returns 0 when the
 * backend has no GPU renderer (gfx.c then uses the software one). */
struct Scene;
int Platform_GpuRender(const struct Scene *s, uint32_t *fb);
/* The backend presents GPU frames itself: Platform_GpuRender then gets no
 * fb (the frame stays on the GPU, gFramebuffer is not written) and
 * Platform_GpuPresent draws the screens (returns 0 when it does not, and
 * screens.c composes gScreens). */
struct ScreenPlan;
int Platform_GpuPresents(void);
int Platform_GpuPresent(const struct ScreenPlan *p);

/* Frame time profile: Platform_ProfileMark(slot) books the time since the
 * previous mark to slot; the backend logs the totals (3DS only). */
enum {
    PROF_GAME,          /* game logic up to the frame's rendering */
    PROF_GAME_COPY,     /* large DMA / CpuSet copies and LZ77 decompression (spans) */
    PROF_CAPTURE_VRAM,  /* scene resources: comparing VRAM with the copy */
    PROF_CAPTURE_RES,   /* scene resources: tiles, maps, palettes, sprites */
    PROF_CAPTURE_LINES, /* line loop incl. the game's line interrupts */
    PROF_GPU_UPLOAD,    /* texture conversion: palettes, layers */
    PROF_GPU_SPRITES,   /* texture conversion: sprites */
    PROF_GPU_REGIONS,   /* scene setup: items, line regions */
    PROF_GPU_SUBMIT,    /* geometry and draw commands */
    PROF_GPU_WAIT,      /* drawing and transfer of the frame */
    PROF_GPU_CONVERT,   /* read-back conversion */
    PROF_COMPOSE,       /* screen composition (CPU part) */
    PROF_GPU_SYNC,      /* waiting for the GPU before a new frame */
    PROF_PRESENT,       /* screen composition commands (GPU present) */
    PROF_SLOTS
};
void Platform_ProfileMark(int slot);
/* A span inside whatever slot is running (not nested): its time is booked
 * to slot and left out of the enclosing slot. */
void Platform_ProfileSpanBegin(void);
void Platform_ProfileSpanEnd(int slot);

/* Finer parts of a frame's work and what it moved, for the 3DS log of
 * long and worst frames (reset there every frame): ticks of
 * Platform_Ticks, which is 0 where nothing is measured. */
enum {
    FS_RES_MAPS,        /* capture: layer maps decoded again */
    FS_RES_TILES,       /* capture: BG and sprite tiles captured again */
    FS_UP_PALETTES,     /* GPU: on-screen text, palettes */
    FS_UP_PREPARE,      /* GPU: layer setup, cells dropped */
    FS_UP_CONVERT,      /* GPU: cells the frame shows */
    FS_UP_AHEAD,        /* GPU: dark frames, cells ahead */
    FS_SLOTS
};
struct FrameStats {
    uint64_t ticks[FS_SLOTS];
    uint32_t copyBytes;     /* DMA and CpuSet */
    uint32_t lzBytes;       /* LZ77 output */
    uint32_t bgTiles;       /* BG tiles captured again (16-colour numbering) */
};
extern struct FrameStats gFrameStats;
uint64_t Platform_Ticks(void);
/* Ticks of Platform_Ticks in a millisecond (0 where nothing is measured). */
uint64_t Platform_TicksPerMs(void);

/* The file of the port's own settings (options.c; NULL: none). */
const char *Platform_OptionsPath(void);
/* Whether the platform has the ZL and ZR buttons (the extra buttons of the
 * CONFIG page). */
int Platform_HasZButtons(void);
/* Writes a file (the settings, the save, a spoiler log; size up to 64 KiB) -
 * in the background where writing can hold the frame up (3DS: the SD card). */
void Platform_WriteFile(const char *path, const void *data, size_t size);
/* Whether OPTIONS offers FILTER filter here (options.h). */
int Platform_FilterAvailable(int filter);
/* Whether the screen can show 3D (OPTIONS then has 3D FILTER). */
int Platform_Has3D(void);
/* Whether the last frame was shown in 3D. */
int Platform_Shows3D(void);
/* A short message to the player over the panel, for two seconds. */
void Platform_Note(const char *text);

/* The 4 KiB pages of VRAM written since the previous call (bit p = page p
 * from 0x06000000, 24 pages); returns 0 if the platform does not track
 * writes (then all of VRAM is compared). */
int Platform_VramWrites(uint32_t *pages);

/* Bytes [addr, addr + len) of GBA memory written by a platform copy (DMA,
 * CpuSet, LZ77): the VRAM blocks among them are compared by the next
 * scene capture (scene_capture.c, CVAOS_VRAMMARK). */
void Scene_VramMark(uintptr_t addr, uint32_t len);

/* count units (2 or 4 bytes) of value written at dst, aligned to the unit:
 * a DMA or CpuSet fill (bios.c). */
void Mem_Fill(void *dst, uint32_t value, uint32_t unit, uint32_t count);

/* The game wrote the 4 KiB pages of VRAM in mask pages itself (bit p =
 * page p from 0x06000000); called by its text drawing (replacements.txt).
 * Returns 0. */
int Scene_VramDirect(unsigned pages);

/* backend */
int Platform_VideoInit(void);
/* Present the frame (gFramebuffer or gScreens, see screens.h), pace to the
 * GBA frame rate, poll events. Returns the pressed GBA keys (active high),
 * or -1 to quit. */
int Platform_VideoPresent(void);
int Platform_AudioOut(const int8_t *samples, int count, int rate);

#endif
