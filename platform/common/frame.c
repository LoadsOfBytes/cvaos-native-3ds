/* The frame loop shared by all backends.
 *
 * The game's own main loop (AgbMain) builds a frame, waits for V-blank
 * through the BIOS call VBlankIntrWait, copies the frame into VRAM, OAM,
 * the palettes and the registers, and reads the keys for the next one. The
 * GBA shows the copied frame during the next refresh, so a key press is on
 * the screen one frame later.
 *
 * VBlankIntrWait lands in Platform_VBlank, which only runs the V-blank
 * interrupt handler, as the interrupt would before the wait returns. The
 * frame boundary is Platform_FrameEnd, called right after the copies (a
 * replacement in replacements.txt): it renders and presents the frame,
 * waits for the V-blank and reads the input, so the frame is on the screen
 * at the next V-blank, as on the GBA. (Inside VBlankIntrWait it would be
 * the previous frame: the copies come after it.) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "platform.h"
#include "dev.h"
#include "screens.h"
#include "panel.h"
#include "options.h"

void VblankInterrupt(void);

unsigned long gPlatformFrame;
const char *volatile gPlatformStage = "start";
static unsigned long sMaxFrames;
static int sWindowed;
static unsigned sLiveKeys;

void Platform_Log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%6lu] ", gPlatformFrame);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void *Platform_VcountTick(void)
{
    IO16(0x006) = (IO16(0x006) + 1) % 228;
    return (void *)0x04000006;
}

void Platform_FrameSetup(unsigned long maxFrames, int windowed)
{
    sMaxFrames = maxFrames;
    sWindowed = windowed;
}

/* VBlankIntrWait: the V-blank interrupt handler. */
void Platform_VBlank(void)
{
    IO16(0x006) = 160;              /* VCOUNT: in V-blank */
    if (Dev_SkipVBlank())
        return;
    gPlatformStage = "game: V-blank handler";
    VblankInterrupt();
    gPlatformStage = "game";
}

/* After the game's V-blank copies: show the frame, wait, read the input. */
void Platform_FrameEnd(void)
{
    {   /* the randomizer's title entry: its sprite after the game's OAM copy */
        extern void Rando_FrameOverlay(void);
        Rando_FrameOverlay();
    }
    gPlatformStage = "frame end: render";
    Platform_RenderFrame();
    gPlatformStage = "frame end: compose";
    Screens_Compose();
    Platform_ProfileMark(PROF_COMPOSE);
    Dev_FrameComposed();
    if (sWindowed) {
        int keys = Platform_VideoPresent();
        if (keys < 0) {
            Platform_Log("window closed");
            exit(0);
        }
        sLiveKeys = (unsigned)keys;
    }
    gPlatformFrame++;
    if (sMaxFrames && gPlatformFrame >= sMaxFrames) {
        Platform_Log("frame limit reached, exiting");
        exit(0);
    }
    if (gPlatformFrame % 600 == 0)
        Platform_Log("frame");
    Debug_WatchState(gPlatformFrame);
    Dev_FrameStart(gPlatformFrame);

    /* KEYINPUT, active low; SELECT may belong to the panel (panel.c). The
     * buttons the GBA does not have go to bits 10-13 active high, which the
     * game's KEYINPUT ^ 0x3FF passes through as pressed (options.h). */
    {
        unsigned k = Options_GameKeys(Panel_FilterKeys(Dev_Keys(gPlatformFrame) | sLiveKeys));
        IO16(0x130) = (uint16_t)((0x03FF & ~k) | (k & EXTRA_KEYS));
    }
    gPlatformStage = "game";
}
