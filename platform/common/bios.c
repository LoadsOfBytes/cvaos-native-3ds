/* GBA BIOS calls (libagbsyscall) implemented natively. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "platform.h"
#include "panel.h"
#include "types.h"

void InitializeGame(void);      /* the game's, main.c */
void Rando_MenuReset(void);     /* rando_menu.c */

s32 Div(s32 num, s32 denom) { return denom ? num / denom : 0; }
s32 Mod(s32 num, s32 denom) { return denom ? num % denom : 0; }
#ifndef __arm__ /* on ARM, libgcc provides it (division by zero: __aeabi_idiv0) */
s32 __divsi3(s32 num, s32 denom) { return denom ? num / denom : 0; }
#endif

u16 Sqrt(u32 num)
{
    u32 res = 0, bit = 1u << 30;
    while (bit > num)
        bit >>= 2;
    while (bit) {
        if (num >= res + bit) {
            num -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return (u16)res;
}

/* BIOS ArcTan: polynomial approximation of atan(i / 0x4000), result in
 * 1/0x10000 turns; same integer steps as the GBA BIOS. */
static s32 BiosArcTan(s32 i)
{
    s32 a = -((i * i) >> 14);
    s32 b = ((0xA9 * a) >> 14) + 0x390;
    b = ((b * a) >> 14) + 0x91C;
    b = ((b * a) >> 14) + 0xFB6;
    b = ((b * a) >> 14) + 0x16AA;
    b = ((b * a) >> 14) + 0x2081;
    b = ((b * a) >> 14) + 0x3651;
    b = ((b * a) >> 14) + 0xA2F9;
    return (i * b) >> 16;
}

/* BIOS ArcTan2: angle of (x, y), 0..0xFFFF for a full turn, bit-exact
 * octant handling of the BIOS. */
u16 ArcTan2(s16 sx, s16 sy)
{
    s32 x = sx, y = sy;

    if (y == 0)
        return x >= 0 ? 0 : 0x8000;
    if (x == 0)
        return y >= 0 ? 0x4000 : 0xC000;
    if (y >= 0) {
        if (x >= 0) {
            if (x >= y)
                return (u16)BiosArcTan((y << 14) / x);
        } else if (-x >= y) {
            return (u16)(BiosArcTan((y << 14) / x) + 0x8000);
        }
        return (u16)(0x4000 - BiosArcTan((x << 14) / y));
    } else {
        if (x <= 0) {
            if (-x > -y)
                return (u16)(BiosArcTan((y << 14) / x) + 0x8000);
        } else if (x >= -y) {
            return (u16)(BiosArcTan((y << 14) / x) + 0x10000);
        }
        return (u16)(0xC000 - BiosArcTan((x << 14) / y));
    }
}

/* count units (2 or 4 bytes) of value at dst (aligned to the unit): what
 * a fill (fixed source) of the DMA or CpuSet writes. The value is read
 * once: a source inside the destination is overwritten with that same
 * value, so reading it again each unit gives the same. Byte-uniform
 * values (zero above all) go through memset, the rest a word at a time
 * (the game's fills clear buffers and VRAM in room loads). */
void Mem_Fill(void *dst, uint32_t value, uint32_t unit, uint32_t count)
{
    u8 *d = dst;
    size_t n = (size_t)count * unit;
    u32 v = unit == 2 ? (value & 0xFFFF) * 0x10001u : value;

    if (v == (v & 0xFF) * 0x01010101u) {
        memset(d, (int)(v & 0xFF), n);
        return;
    }
    if (n >= 2 && ((uintptr_t)d & 2)) {
        *(u16 *)d = (u16)v;
        d += 2;
        n -= 2;
    }
    for (; n >= 16; n -= 16, d += 16) {
        ((u32 *)d)[0] = v;
        ((u32 *)d)[1] = v;
        ((u32 *)d)[2] = v;
        ((u32 *)d)[3] = v;
    }
    for (; n >= 4; n -= 4, d += 4)
        *(u32 *)d = v;
    if (n >= 2)
        *(u16 *)d = (u16)v;
}

/* BIOS CpuSet: bits 0-20 count, bit 24 fixed source (fill), bit 26 32-bit units. */
void CpuSet(const void *src, void *dest, u32 control)
{
    u32 count = control & 0x1FFFFF;
    int fill = (control >> 24) & 1;
    u32 unit = (control & (1 << 26)) ? 4 : 2, i;
    uintptr_t s0 = (uintptr_t)src & ~(uintptr_t)(unit - 1), d0 = (uintptr_t)dest & ~(uintptr_t)(unit - 1);

    gFrameStats.copyBytes += count * unit;
    Scene_VramMark(d0, count * unit);
    if (count * unit >= 1024)
        Platform_ProfileSpanBegin();
    if (fill) {
        Mem_Fill((void *)d0, unit == 4 ? *(const u32 *)s0 : *(const u16 *)s0, unit, count);
    } else if (d0 + count * unit <= s0 || s0 + count * unit <= d0) {
        /* a plain forward copy without overlap: the same bytes as unit by unit */
        memcpy((void *)d0, (const void *)s0, count * unit);
    } else if (control & (1 << 26)) {
        const u32 *s = (const u32 *)((uintptr_t)src & ~3);
        u32 *d = (u32 *)((uintptr_t)dest & ~3);
        for (i = 0; i < count; i++)
            d[i] = s[i];
    } else {
        const u16 *s = (const u16 *)((uintptr_t)src & ~1);
        u16 *d = (u16 *)((uintptr_t)dest & ~1);
        for (i = 0; i < count; i++)
            d[i] = s[i];
    }
    if (count * unit >= 1024)
        Platform_ProfileSpanEnd(PROF_GAME_COPY);
}

void LZ77UnCompWram(const u32 *src, void *dest)
{
    const u8 *s = (const u8 *)src;
    u8 *d = (u8 *)dest;
    u32 size = s[1] | (s[2] << 8) | (s[3] << 16);
    u32 out = 0;
    u8 *o, *safe;

    /* A room change decompresses tens of KB (2-4 ms at Old 3DS speed).
     * While a whole block (8 items of at most 18 bytes) fits before the
     * end, it is decoded without any end checks: literals byte by byte
     * or eight at once, a reference by an inline forward byte copy
     * (correct for a run that overlaps its own output, too; references
     * are 3-18 bytes, too short for a memcpy call to pay off) or, for a
     * long one far enough back, memcpy. The tail goes the checked way. */
    Platform_ProfileSpanBegin();
    gFrameStats.lzBytes += size;
    Scene_VramMark((uintptr_t)d, size);
    s += 4;
    o = d;
    safe = size > 8 * 18 ? d + size - 8 * 18 : d;
    while (o < safe) {
        u8 flags = *s++;
        int i;
        if (!flags) {
            memcpy(o, s, 8);
            s += 8;
            o += 8;
            continue;
        }
        for (i = 0; i < 8; i++, flags <<= 1) {
            if (flags & 0x80) {
                u32 len = (s[0] >> 4) + 3;
                const u8 *from = o - ((((s[0] & 0xF) << 8) | s[1]) + 1);
                s += 2;
                if (len >= 12 && o - from >= (ptrdiff_t)len) {
                    memcpy(o, from, len);
                    o += len;
                } else {
                    o[0] = from[0];
                    o[1] = from[1];
                    o[2] = from[2];
                    o += 3;
                    from += 3;
                    for (len -= 3; len; len--)
                        *o++ = *from++;
                }
            } else {
                *o++ = *s++;
            }
        }
    }
    out = (u32)(o - d);
    while (out < size) {
        u8 flags = *s++;
        int i;
        if (!flags && size - out >= 8) {
            memcpy(d + out, s, 8);
            s += 8;
            out += 8;
            continue;
        }
        for (i = 0; i < 8 && out < size; i++, flags <<= 1) {
            if (flags & 0x80) {
                u32 len = (s[0] >> 4) + 3;
                u32 disp = (((s[0] & 0xF) << 8) | s[1]) + 1;
                const u8 *from;
                u8 *to;
                s += 2;
                if (len > size - out)
                    len = size - out;
                from = d + out - disp;
                to = d + out;
                out += len;
                do              /* forward byte copy: right for a run, too */
                    *to++ = *from++;
                while (--len);
            } else {
                d[out++] = *s++;
            }
        }
    }
    Platform_ProfileSpanEnd(PROF_GAME_COPY);
}

/* BIOS BgAffineSet: rotation/scaling parameters for affine backgrounds.
 * The BIOS takes the angle from the high byte of alpha. */
void BgAffineSet(struct BgAffineSrcData *src, struct BgAffineDstData *dest, s32 count)
{
    for (; count > 0; count--, src++, dest++) {
        /* the BIOS uses a 256-entry sine table in 1.14 fixed point */
        double ang = (src->alpha >> 8) * (2 * M_PI / 256.0);
        s32 sn = (s32)lround(sin(ang) * 0x4000);
        s32 cs = (s32)lround(cos(ang) * 0x4000);
        s16 pa = (s16)((src->sx * cs) >> 14);
        s16 pb = (s16)(-((src->sx * sn) >> 14));
        s16 pc = (s16)((src->sy * sn) >> 14);
        s16 pd = (s16)((src->sy * cs) >> 14);

        dest->pa = pa;
        dest->pb = pb;
        dest->pc = pc;
        dest->pd = pd;
        dest->dx = src->texX - (pa * src->scrX + pb * src->scrY);
        dest->dy = src->texY - (pc * src->scrX + pd * src->scrY);
    }
}

/* The wait itself is Platform_FrameEnd, after the game's V-blank copies. */

void VBlankIntrWait(void)
{
    Platform_VBlank();
}

void IntrWait(s32 flagClear, s32 interruptFlags)
{
    (void)flagClear;
    (void)interruptFlags;
    Platform_VBlank();
}

/* A + B + START + SELECT (SoftResetCheck). The GBA clears its memory and
 * starts the program again. Here the start of AgbMain runs again:
 * InitializeGame clears the work RAM and VRAM and sets the sound up, and the
 * loop this returns to goes on with Game_ResetAll. The save is not touched. */
void SoftReset(u32 resetFlags)
{
    u32 off;

    (void)resetFlags;
    Platform_Log("reset with A + B + START + SELECT");
    memset((void *)0x05000000, 0, 0x400);
    memset((void *)0x07000000, 0, 0x400);
    for (off = 0; off < 0x20C; off += 2)
        if (off != 0x130)       /* KEYINPUT: the buttons are still held */
            IO16(off) = 0;
    Panel_Reset();
    Rando_MenuReset();
    InitializeGame();
}
