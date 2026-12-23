/* Native replacements for assembly-only and code-copying functions. */
#include <stdio.h>
#include <string.h>
#include "platform.h"
#include "types.h"

/* crt0: interrupt dispatcher. The game copies it to IWRAM and stores the
 * address in INTR_VECTOR; here interrupts are called directly from
 * Platform_VBlank, so it is never executed. */
void _intr_main(void) { }

/* asm/arm_callbacks.s: Thumb -> ARM veneer for Obj_InstallCallbacks. */
void Obj_InstallCallbacks(void);
void __Obj_InstallCallbacks_from_thumb(void) { Obj_InstallCallbacks(); }

/* src/agb_print.c AGBAssert (removed: ARM breakpoint instruction). */
void AGBAssert(const char *pFile, int nLine, const char *pExpression, int nStopProgram)
{
    Platform_Log("%s %s:%d: %s", nStopProgram ? "ASSERTION FAILED" : "WARNING",
                 pFile, nLine, pExpression);
}

/* src/agb_sram.c SetSramFastFunc (removed: copies Thumb code to IWRAM). */
extern void (*gReadSramFast)(const void *src, void *dst, u32 size);
extern u32 (*gVerifySramFast)(const void *src, void *dst, u32 size);
void ReadSramFast_Core(const u8 *src, u8 *dst, u32 size);
u32 VerifySramFast_Core(const u8 *src, u8 *dst, u32 size);
void SetSramFastFunc(void)
{
    gReadSramFast = (void (*)(const void *, void *, u32))ReadSramFast_Core;
    gVerifySramFast = (u32 (*)(const void *, void *, u32))VerifySramFast_Core;
}

u32 umul3232H32(u32 multiplier, u32 multiplicand)
{
    return (u32)(((unsigned long long)multiplier * multiplicand) >> 32);
}

/* ---- m4a sound engine: small helpers (the rest is in m4a_engine.c) ---- */
void MusicPlayerJumpTableCopy(void) { }

/* asm: copies the 36 entries of gMPlayJumpTableTemplate. */
extern void *const gMPlayJumpTableTemplate[];
void MPlayJumpTableCopy(void **table)
{
    int i;
    for (i = 0; i < 36; i++)
        table[i] = gMPlayJumpTableTemplate[i];
}

