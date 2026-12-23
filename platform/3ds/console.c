/* What the console can do. One program runs on every model; what depends on
 * the model is decided here at run time and asked for by the rest:
 *
 *                          Old 3DS / 2DS    New 3DS / New 2DS XL
 *   helper threads         none             cores 2 and 3 (gpu_cores.c)
 *   SCALE2X, XBR, MMPX     no               yes
 *   stereoscopic 3D        no               yes, with a 3D screen
 *   ZL and ZR              no               yes
 *   CPU                    268 MHz, no L2   804 MHz, L2 cache */
#include <3ds.h>
#include <stdlib.h>
#include "platform.h"
#include "options.h"
#include "dev.h"
#include "host.h"

/* A development build can make a New 3DS act as an Old one in all of this. */
#ifdef CVAOS_DEV
int gActAsOld3DS;
#else
#define gActAsOld3DS 0
#endif

static int HardwareIsNew(void)
{
    static int isNew = -1;

    if (isNew < 0) {
        bool n = false;
        APT_CheckNew3DS(&n);
        isNew = n;
    }
    return isNew;
}

int Console_IsNew3DS(void)
{
    return HardwareIsNew() && !gActAsOld3DS;
}

/* At the start, and again after sleep and the HOME menu. */
void Console_SetCpuSpeed(void)
{
    if (HardwareIsNew())
        osSetSpeedupEnable(Console_IsNew3DS());
}

int Platform_HasZButtons(void)
{
    return Console_IsNew3DS();
}

/* The pixel-art enlargers run on the CPU every frame. */
int Platform_FilterAvailable(int filter)
{
    return !FILTER_ENLARGER(filter) || Console_IsNew3DS();
}

/* CVAOS_STEREO=0, 1: off, also on an Old 3DS. */
int Platform_Has3D(void)
{
    static int screen3D = -1, forced = -1;

    if (screen3D < 0) {
        const char *env = Dev_Env("CVAOS_STEREO");
        u8 notTwoDs = 1;
        if (env)
            forced = atoi(env) != 0;
        if (R_SUCCEEDED(cfguInit())) {
            CFGU_GetModelNintendo2DS(&notTwoDs);
            cfguExit();
        }
        screen3D = notTwoDs != 0;
    }
    return screen3D && (forced >= 0 ? forced : Console_IsNew3DS());
}
