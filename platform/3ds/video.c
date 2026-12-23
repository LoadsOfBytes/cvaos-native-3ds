/* Nintendo 3DS backend: LCD framebuffers, input, frame pacing, the frame
 * profile for the log, and sleep/HOME handling.
 *
 * Framebuffers are stored column-major (bottom to top) as required by the
 * 3DS LCDs. GPU presentation uses triple-buffered VRAM sets; CPU fallback
 * blits the composed canvas (screens.h) into linear FCRAM sets.
 * Buttons: 3DS A/B/SELECT/START/D-pad/R/L match GBA KEYINPUT bits; Circle
 * Pad maps to D-pad; X, Y, ZL, ZR map to extra key bits (options.h).
 * START+SELECT held for a second quits (with A+B it resets the game). */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include "platform.h"
#include "screens.h"
#include "panel.h"
#include "options.h"
#include "dev.h"
#include "host.h"

#ifdef CVAOS_DEV
#include "dev_3ds.h"
#endif
#define FRAME_TICKS (CPU_TICKS_PER_MSEC * 1000.0 / 59.831)  /* one LCD refresh */

static unsigned sQuitFrames;
static u64 sWorkTicks, sPresentTicks, sLastVblank;
static unsigned sStatFrames;
static u64 sProf[PROF_SLOTS], sFrameProf[PROF_SLOTS], sMark;
static unsigned long sStatFaults, sStatVramFaults, sLongFrames, sMissed, sStatMissed;
static u64 sMaxInterval, sMaxWork;  /* per 600 frames */
static u64 sWorstProf[PROF_SLOTS];  /* where the time of the sMaxWork frame went */
static char sWorstDetail[700];
static unsigned long sWorstFrame;

static const char *const sProfNames[PROF_SLOTS] = {
    "game", "game copies", "capture vram", "capture res", "capture lines", "gpu upload", "gpu sprites", "scene setup",
    "gpu submit", "gpu wait", "gpu convert", "compose", "gpu sync", "present"
};

static u64 sSpanStart, sSpans;     /* spans since the last mark */

void Platform_ProfileMark(int slot)
{
    u64 t = svcGetSystemTick();
    if (sMark)
        sFrameProf[slot] += t - sMark - sSpans;
    sSpans = 0;
    sMark = t;
}

uint64_t Platform_Ticks(void)
{
    return svcGetSystemTick();
}

uint64_t Platform_TicksPerMs(void)
{
    return (uint64_t)CPU_TICKS_PER_MSEC;
}

void Platform_ProfileSpanBegin(void)
{
    sSpanStart = svcGetSystemTick();
}

void Platform_ProfileSpanEnd(int slot)
{
    u64 d = svcGetSystemTick() - sSpanStart;
    sFrameProf[slot] += d;
    sSpans += d;
}

/* ---- LCD framebuffers ----
 * Three sets (top + bottom, RGBA8 in the linear heap), used in turn and
 * shown with gspPresentBuffer, which takes effect at the next V-blank.
 * A GPU frame transfers its screens into a set and shows it only when the
 * next frame begins (gpu_present.c), the CPU path shows its set right
 * away. The set being written is then never the one on the LCD nor the one
 * waiting for the V-blank. gfx (gfxInit) only sets the LCDs up; its own
 * buffers serve the fatal error screen. */
#define FB_SETS 3
#define FB_STRIDE (SCREEN_H * 4)
/* LCD mode word as libctru's gfxPresentFramebuffer builds it: pixel
 * format, bit 6 = top screen in 2D, bit 8 always, bit 9 = framebuffer in
 * VRAM (gfxIsVram) */
#define FB_MODE(screen, vram) (GSP_RGBA8_OES | ((screen) ? 0 : 0x40) | 0x100 | ((vram) ? 0x200 : 0))
/* the top screen in 3D: bit 5 instead of 6, a framebuffer for each eye */
#define FB_MODE_3D(vram) ((FB_MODE(0, vram) & ~0x40) | 0x20)

/* Two kinds of sets: the GPU's transfers write theirs (in VRAM: faster,
 * and the LCDs reading them stay off the FCRAM bus the CPU uses), the CPU
 * writes its own in FCRAM (the CPU cannot write VRAM on the console - a
 * data abort; Azahar allows it). A set number below FB_SETS is a CPU set,
 * from FB_SETS on a GPU set. Allocated on first use. */
enum { FB_CPU, FB_GPU };
static u32 *sFb[2 * FB_SETS][2];
static int sFbVram[2], sFbReady[2];
static unsigned sFbNext[2], sFbRegs[2];
static int sFbQueued = -1, sFbQueuedStereo;
static unsigned long sFbQueuedFrame;
/* 3D (gpu_stereo.c, New 3DS): the top screen's right-eye framebuffer of each
 * GPU set, allocated when the 3D slider first goes up, in the memory of the
 * set's others (one mode word for both eyes) */
static u32 *sFbRight[FB_SETS];
/* presents GSP had not taken yet when the next came (a frame never
 * shown), and the latest present after a V-blank */
static unsigned long sDropped, sStatDropped;
static u64 sPresentDelay;

static void InitFramebuffers(int kind)
{
    /* the screen dump reads them with the CPU */
    int set, screen, vram = kind == FB_GPU && !Dev_Env("CVAOS_SCREENDUMP");

    sFbReady[kind] = 1;
    sFbVram[kind] = vram;
    for (set = kind * FB_SETS; set < (kind + 1) * FB_SETS; set++)
        for (screen = 0; screen < 2; screen++) {
            size_t size = (size_t)FB_STRIDE * (screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W);
            u32 *fb = vram ? vramAlloc(size) : NULL;
            if (!fb) {
                sFbVram[kind] = 0;      /* all or none: one mode word per kind */
                break;
            }
            sFb[set][screen] = fb;
        }
    if (!sFbVram[kind]) {
        for (set = kind * FB_SETS; set < (kind + 1) * FB_SETS; set++)
            for (screen = 0; screen < 2; screen++) {
                size_t size = (size_t)FB_STRIDE * (screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W);
                if (sFb[set][screen])
                    vramFree(sFb[set][screen]);
                if (!(sFb[set][screen] = linearAlloc(size)))
                    Platform_Fatal("no memory for the LCD framebuffers");
                memset(sFb[set][screen], 0, size);
                GSPGPU_FlushDataCache(sFb[set][screen], size);
            }
    }
    Platform_Log("LCD framebuffers for the %s in %s", kind == FB_GPU ? "GPU" : "CPU",
                 sFbVram[kind] ? "VRAM" : "FCRAM");
}

static int ClaimSet(int kind, u32 **top, u32 **bottom)
{
    int set;

    if (!sFbReady[kind])
        InitFramebuffers(kind);
    set = kind * FB_SETS + sFbNext[kind];
    sFbNext[kind] = (sFbNext[kind] + 1) % FB_SETS;
    *top = sFb[set][0];
    *bottom = sFb[set][1];
    return set;
}

u64 Video_FrameStart(void)
{
    return sLastVblank;
}

/* gpu_present.c: the sets presented in turn (a screen that did not change for
 * that many frames is the same in all of them) */
int Video_FramebufferSets(void)
{
    return FB_SETS;
}

/* gpu_present.c: a set for the GPU's transfers */
int Video_ClaimFramebuffers(u32 **top, u32 **bottom)
{
    return ClaimSet(FB_GPU, top, bottom);
}

/* gpu_stereo.c: the right-eye framebuffers (3D) allocated (on: 0 when there
 * is no memory) or freed (on = 0) */
int Video_StereoInit(int on)
{
    size_t size = (size_t)FB_STRIDE * SCREEN_TOP_W;
    int i = 0, vram;

    if (!sFbReady[FB_GPU])
        InitFramebuffers(FB_GPU);
    vram = sFbVram[FB_GPU];
    for (; on && i < FB_SETS; i++) {
        sFbRight[i] = vram ? vramAlloc(size) : linearAlloc(size);
        if (!sFbRight[i])
            break;
        if (!vram) {
            memset(sFbRight[i], 0, size);
            GSPGPU_FlushDataCache(sFbRight[i], size);
        }
    }
    if (on && i == FB_SETS)
        return 1;
    if (!on)
        i = FB_SETS;
    while (i-- > 0) {
        if (!sFbRight[i])
            continue;
        if (vram)
            vramFree(sFbRight[i]);
        else
            linearFree(sFbRight[i]);
        sFbRight[i] = NULL;
    }
    return 0;
}

/* gpu_present.c: the right-eye framebuffer of a GPU set */
u32 *Video_RightFramebuffer(int set)
{
    return sFbRight[set - FB_SETS];
}

#ifdef CVAOS_DEV
/* CVAOS_SCREENDUMP=frame,frame,...: the framebuffers shown for those
 * frames (stored column by column, each column from the bottom up), as one
 * PNG of both screens (layout of gScreens) in CVAOS_DUMPDIR; in 3D also
 * r<frame>.png with the right eye's picture on top. */
static void MaybeDumpScreens(int set, unsigned long frame, int stereo)
{
    const char *list = Dev_Env("CVAOS_SCREENDUMP");
    char path[256];
    int eye, screen, x, y, hit = 0;

    while (list && *list) {
        char *end;
        unsigned long f = strtoul(list, &end, 10);
        if (end == list)
            break;
        hit |= f == frame;
        list = *end == ',' ? end + 1 : end;
    }
    if (!hit || sFbVram[set / FB_SETS])
        return;
    for (eye = 0; eye <= stereo; eye++) {
        for (screen = 0; screen < 2; screen++) {
            int w = screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W, x0 = screen ? SCREEN_BOTTOM_X : 0;
            const u32 *fb = eye && !screen ? sFbRight[set - FB_SETS] : sFb[set][screen];
            GSPGPU_InvalidateDataCache(fb, (u32)FB_STRIDE * w);
            for (y = 0; y < SCREEN_H; y++)
                for (x = 0; x < w; x++)
                    gScreens[(screen * SCREEN_H + y) * SCREENS_W + x0 + x] =
                        0xFF000000u | fb[x * SCREEN_H + SCREEN_H - 1 - y] >> 8;
        }
        snprintf(path, sizeof(path), "%s/%c%06lu.png", Dev_Env("CVAOS_DUMPDIR") ? Dev_Env("CVAOS_DUMPDIR") : ".",
                 eye ? 'r' : 's', frame);
        Png_Write(path, gScreens, SCREENS_W, SCREENS_H);
    }
}
#endif

/* stereo: the top screen in 3D (a GPU set with its right-eye framebuffer) */
static void ShowFramebuffers(int set, unsigned long frame, int stereo)
{
    u64 delay = svcGetSystemTick() - sLastVblank;
    int screen, vram = sFbVram[set / FB_SETS];

#ifdef CVAOS_DEV
    MaybeDumpScreens(set, frame, stereo != 0);
#else
    (void)frame;
#endif
    if (sLastVblank && delay > sPresentDelay)
        sPresentDelay = delay;
    for (screen = 0; screen < 2; screen++) {
        int is3D = stereo && !screen;
        sFbRegs[screen] ^= 1;   /* GSP's two register sets, in turn */
        if (gspPresentBuffer(screen, sFbRegs[screen], sFb[set][screen],
                             is3D ? sFbRight[set - FB_SETS] : sFb[set][screen], FB_STRIDE,
                             is3D ? FB_MODE_3D(vram) : FB_MODE(screen, vram)) && !screen) {
            sDropped++;
        }
    }
}

/* gpu_present.c: the GPU writes this set (stereo: with the top screen's right
 * eye); shown by Video_ShowQueued when it is done */
void Video_QueueFramebuffers(int set, int stereo)
{
    sFbQueued = set;
    sFbQueuedStereo = stereo && set >= FB_SETS && sFbRight[set - FB_SETS];
    sFbQueuedFrame = gPlatformFrame;
}

void Video_ShowQueued(void)
{
    if (sFbQueued >= 0)
        ShowFramebuffers(sFbQueued, sFbQueuedFrame, sFbQueuedStereo);
    sFbQueued = -1;
}

/* A frame that missed a V-blank: log where its time went. */
static void LogLongFrame(u64 interval, u64 work, u64 present)
{
    char buf[1100];
    double ms = CPU_TICKS_PER_MSEC;
    int i, n;

    n = snprintf(buf, sizeof(buf), "long frame: %.1f ms (%lu V-blank(s) missed), work %.1f, present %.1f:",
                 interval / ms, (unsigned long)(interval / FRAME_TICKS + 0.5) - 1, work / ms, present / ms);
    for (i = 0; i < PROF_SLOTS; i++)
        if (sFrameProf[i] >= ms)
            n += snprintf(buf + n, sizeof(buf) - n, " %s %.1f", sProfNames[i], sFrameProf[i] / ms);
    if (n < (int)sizeof(buf) - 2) {
        n += snprintf(buf + n, sizeof(buf) - n, "; ");
        Gpu_FrameDetail(buf + n, sizeof(buf) - n);
    }
    Platform_Log("%s", buf);
}

/* New 3DS: ZL/ZR (and the C-stick) come from ir:rst, which hid merges into
 * its keys; its shared memory starts with the tick of the newest sample.
 * Samples are counted for the log, and ir:rst is restarted when they stop
 * for a second (ZL/ZR went dead in a console test with the CPU speed
 * switched). */
static unsigned long sIrrstSamples, sIrrstRestarts;

static void WatchIrrst(void)
{
    static u32 last;
    static unsigned still;
    Result r;

    if (!irrstSharedMem)
        return;
    if (irrstSharedMem[0] != last) {
        last = irrstSharedMem[0];
        sIrrstSamples++;
        still = 0;
        return;
    }
    if (++still < 60)
        return;
    still = 0;
    irrstExit();
    r = irrstInit();
    if (++sIrrstRestarts <= 10)
        Platform_Log("ir:rst (ZL/ZR) sent nothing for a second, restarted (%08lx)", (unsigned long)r);
}

static void LogStats(void)
{
    char buf[400];
    double ms = 600.0 * CPU_TICKS_PER_MSEC, rest = sWorkTicks;
    const char *const *names = sProfNames;
    int i, n;

    Platform_Log("last 600 frames: game+render %.2f ms (most %.2f), present %.2f ms per frame; %lu V-blanks "
                 "missed, longest frame %.1f ms", sWorkTicks / ms, sMaxWork / (double)CPU_TICKS_PER_MSEC,
                 sPresentTicks / ms, sMissed - sStatMissed, sMaxInterval / (double)CPU_TICKS_PER_MSEC);
    sStatMissed = sMissed;
    if (sMaxWork) {
        n = snprintf(buf, sizeof(buf), "worst frame %lu: %.2f ms:", sWorstFrame,
                     sMaxWork / (double)CPU_TICKS_PER_MSEC);
        for (i = 0; i < PROF_SLOTS && n < (int)sizeof(buf); i++)
            if (sWorstProf[i] >= CPU_TICKS_PER_MSEC / 10)
                n += snprintf(buf + n, sizeof(buf) - n, " %s %.1f", names[i],
                              sWorstProf[i] / (double)CPU_TICKS_PER_MSEC);
        Platform_Log("%s; %s", buf, sWorstDetail);
    }
    sMaxInterval = sMaxWork = 0;
    /* the frame reaches the LCD at the next V-blank only when it is handed
     * over within FRAME_TICKS of the last one */
    Platform_Log("frames replaced before the LCD showed them: %lu, latest present %.1f ms after a V-blank "
                 "(in time below %.1f)", sDropped - sStatDropped, sPresentDelay / (double)CPU_TICKS_PER_MSEC,
                 FRAME_TICKS / CPU_TICKS_PER_MSEC);
    sStatDropped = sDropped;
    sPresentDelay = 0;
    if (irrstSharedMem || sIrrstRestarts)
        Platform_Log("ir:rst (ZL/ZR): %lu new samples seen, %lu restarts", sIrrstSamples, sIrrstRestarts);
    sIrrstSamples = 0;
    n = snprintf(buf, sizeof(buf), "profile ms/frame:");
    for (i = 0; i < PROF_SLOTS; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, " %s %.2f,", names[i], sProf[i] / ms);
        rest -= sProf[i];
        sProf[i] = 0;
    }
    snprintf(buf + n, sizeof(buf) - n, " other %.2f; faults %.1f, VRAM write faults %.1f per frame", rest / ms,
             (gFaultCount - sStatFaults) / 600.0, (gVramFaults - sStatVramFaults) / 600.0);
    sStatFaults = gFaultCount;
    sStatVramFaults = gVramFaults;
    Platform_Log("%s", buf);
    Platform_Log("memory: malloc %u KiB in use, linear heap %lu KiB free", (unsigned)mallinfo().uordblks >> 10,
                 (unsigned long)linearSpaceFree() >> 10);
}

/* ---- sleep mode ----
 * Closing the lid puts the console to sleep: aptMainLoop (each frame)
 * blocks in the sleep until the lid opens; ndsp and gfx look after the DSP
 * and the LCDs themselves. The game does not notice (it counts frames, not
 * time). After the sleep, or a return from the HOME menu, the frame timing
 * starts afresh (no missed V-blanks counted for the time away) and the New
 * 3DS CPU speed is set again. */
static aptHookCookie sAptCookie;
static volatile int sAway;      /* 1: asleep or in the HOME menu; 2: back */

static void AptHook(APT_HookType hook, void *param)
{
    (void)param;
    switch (hook) {
    case APTHOOK_ONSLEEP:
    case APTHOOK_ONSUSPEND:
        sAway = 1;
        break;
    case APTHOOK_ONWAKEUP:
    case APTHOOK_ONRESTORE:
        sAway = 2;
        break;
    default:
        break;
    }
}

static void BackFromAway(void)
{
    sAway = 0;
    sLastVblank = 0;            /* the next frame is not measured from before */
    Console_SetCpuSpeed();
    Gpu_Restore();
    Platform_Log("back from sleep or the HOME menu");
}

/* ---- video init and per-frame presentation/input loop ---- */

int Platform_VideoInit(void)
{
    atexit(gfxExit);    /* (gfxInit: loading.c) */
    aptHook(&sAptCookie, AptHook, NULL);
    aptSetSleepAllowed(true);
    return 1;
}

/* Canvas rectangle (x0, y0, w x 240) -> rotated RGBA8 framebuffer. */
static void Blit(u32 *fb, int x0, int y0, int w)
{
    int x, y;

    for (x = 0; x < w; x++) {
        const uint32_t *src = gScreens + (y0 + SCREEN_H - 1) * SCREENS_W + x0 + x;
        u32 *dst = fb + x * SCREEN_H;
        for (y = 0; y < SCREEN_H; y++) {
            dst[y] = (*src << 8) | 0xFF;      /* XRGB8888 -> RGBA8 */
            src -= SCREENS_W;
        }
    }
}

int Platform_VideoPresent(void)
{
    u32 held, keys;
    u64 t0 = svcGetSystemTick(), t1, now, interval = 0, work;
    u64 frameProf[PROF_SLOTS];
    int i;

    if (sLastVblank)
        sWorkTicks += t0 - sLastVblank;   /* game logic + rendering */

    gPlatformStage = "present: aptMainLoop (HOME menu, sleep)";
    if (!aptMainLoop())
        return -1;
    gPlatformStage = "present";
    if (sAway == 2)
        BackFromAway();
    if (!Gpu_TakePresented()) {
        /* GPU-presented frames are shown when the GPU is done
         * (gpu_present.c) */
        u32 *top, *bottom;
        int set = ClaimSet(FB_CPU, &top, &bottom);
        Blit(top, 0, 0, SCREEN_TOP_W);
        Blit(bottom, SCREEN_BOTTOM_X, SCREEN_H, SCREEN_BOTTOM_W);
        GSPGPU_FlushDataCache(top, FB_STRIDE * SCREEN_TOP_W);
        GSPGPU_FlushDataCache(bottom, FB_STRIDE * SCREEN_BOTTOM_W);
        sFbQueued = -1;
        ShowFramebuffers(set, gPlatformFrame, 0);
    }
    Save_Watch();
    t1 = svcGetSystemTick();
    sPresentTicks += t1 - t0;
    /* the CPU's idle time until the V-blank (1.5 ms kept free) */
    if (sLastVblank) {
        gPlatformStage = "present: panel idle work";
        Panel_Idle(1, sLastVblank + (u64)(FRAME_TICKS - 1.5 * CPU_TICKS_PER_MSEC));
    }
    gPlatformStage = "present: waiting for the V-blank";
    gspWaitForVBlank();
    gPlatformStage = "present: after the V-blank";
    now = svcGetSystemTick();
    if (sLastVblank) {
        interval = now - sLastVblank;
        if (interval > sMaxInterval)
            sMaxInterval = interval;
        if (interval > 1.5 * FRAME_TICKS) {
            unsigned long missed = (unsigned long)(interval / FRAME_TICKS + 0.5) - 1;
            sMissed += missed;
            if (++sLongFrames <= 30 || !(sLongFrames % 100))
                LogLongFrame(interval, t0 - sLastVblank, t1 - t0);
        }
    }
    work = sLastVblank ? t0 - sLastVblank : 0;
    if (work > sMaxWork) {
        sMaxWork = work;
        memcpy(sWorstProf, sFrameProf, sizeof(sWorstProf));
        Gpu_FrameDetail(sWorstDetail, sizeof(sWorstDetail));
        sWorstFrame = gPlatformFrame;
    }
#ifdef CVAOS_DEV
    Lab_Measure(work, sFrameProf[PROF_GPU_SYNC], sMissed);
#endif
    for (i = 0; i < PROF_SLOTS; i++) {
        sProf[i] += sFrameProf[i];
        frameProf[i] = sFrameProf[i];
        sFrameProf[i] = 0;
    }
    memset(&gFrameStats, 0, sizeof(gFrameStats));
    sLastVblank = sMark = now;

    hidScanInput();
    WatchIrrst();
    held = hidKeysHeld();
#ifdef CVAOS_DEV
    held = Dev_Shortcuts(held, hidKeysDown());
    if (Lab_Start(sMissed)) {
        Status_Show();  /* the lab's progress */
    }
#endif
    Status_Update(now, work, frameProf, sMissed);
    /* with A and B it is the game's reset */
    if ((held & (KEY_START | KEY_SELECT | KEY_A | KEY_B)) == (KEY_START | KEY_SELECT)) {
        if (++sQuitFrames >= 60)
            return -1;
    } else {
        sQuitFrames = 0;
    }
    /* the GBA's ten keys; X, Y, ZL, ZR as key bits 10-13 (options.h) */
    keys = held & 0x3FF;
    if (held & KEY_X) keys |= EXTRA_KEY(EXTRA_X);
    if (held & KEY_Y) keys |= EXTRA_KEY(EXTRA_Y);
    if (held & KEY_ZL) keys |= EXTRA_KEY(EXTRA_ZL);
    if (held & KEY_ZR) keys |= EXTRA_KEY(EXTRA_ZR);
    if (held & KEY_CPAD_RIGHT) keys |= KEY_DRIGHT;
    if (held & KEY_CPAD_LEFT) keys |= KEY_DLEFT;
    if (held & KEY_CPAD_UP) keys |= KEY_DUP;
    if (held & KEY_CPAD_DOWN) keys |= KEY_DDOWN;

    if (++sStatFrames == 600) {
        LogStats();
        sStatFrames = 0;
        sWorkTicks = sPresentTicks = 0;
    }
    return (int)keys;
}
