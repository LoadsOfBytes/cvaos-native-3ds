/* DMA: the decompiled DMA_SET macro is redirected here
 * (append/include/gba/dma.h). Immediate transfers are performed at once;
 * V-blank / H-blank / sound FIFO transfers are recorded for later use. */
#include <string.h>
#include "platform.h"
#include "types.h"

#define DMA_DEST_MODE(c)  (((c) >> 21) & 3)
#define DMA_SRC_MODE(c)   (((c) >> 23) & 3)
#define DMA_REPEAT_F      (1u << 25)
#define DMA_32BIT_F       (1u << 26)
#define DMA_START(c)      (((c) >> 28) & 3)
#define DMA_ENABLE_F      (1u << 31)

static struct { u32 src, dst, cnt; } sDma[4];

/* The value moved last. The GBA's DMA cannot read the BIOS area: it writes
 * this one again (the ending fades in from white that way: it copies the
 * palette from 0xFFFF right after a fill with 0xFFFF). */
static u32 sLatch;

/* The channels' state, for a copy of the whole game state (development tools). */
void *Platform_DmaState(size_t *size)
{
    *size = sizeof(sDma);
    return sDma;
}

/* The bytes count units from dst in steps of dstep cover. */
static void MarkWrites(u32 dst, int dstep, u32 unit, u32 count)
{
    if (dstep > 0)
        Scene_VramMark(dst, count * unit);
    else if (dstep < 0)
        Scene_VramMark(dst - (count - 1) * unit, count * unit);
    else
        Scene_VramMark(dst, unit);
}

static void Transfer(u32 *src, u32 *dst, u32 cnt, u32 count)
{
    u32 unit = (cnt & (1u << 26)) ? 4 : 2, i;
    int smode = (cnt >> 23) & 3, dmode = (cnt >> 21) & 3;
    int sstep = smode == 0 ? (int)unit : smode == 1 ? -(int)unit : 0;
    int dstep = dmode == 1 ? -(int)unit : dmode == 2 ? 0 : (int)unit;

    *src &= ~(unit - 1);
    *dst &= ~(unit - 1);
    MarkWrites(*dst, dstep, unit, count);
    for (i = 0; i < count; i++) {
        if (unit == 4)
            *(volatile u32 *)*dst = *(volatile u32 *)*src;
        else
            *(volatile u16 *)*dst = *(volatile u16 *)*src;
        *src += sstep;
        *dst += dstep;
    }
}

/* The affine reference point registers the last Platform_HBlankDma wrote:
 * bit 0 BG2X, 1 BG2Y, 2 BG3X, 3 BG3Y. The GBA reloads a layer's internal
 * reference point whenever its BGxX / BGxY register is written, also in an
 * H-blank, and the next line starts from the value written (BG2 perspective
 * effects write them every line). */
static unsigned sRefWrites;

/* Reference point registers among the bytes [lo, hi) of the address space. */
static unsigned RefBits(u32 lo, u32 hi)
{
    static const u16 at[4] = { 0x28, 0x2C, 0x38, 0x3C };
    unsigned m = 0;
    int i;
    for (i = 0; i < 4; i++)
        if (lo < 0x04000000u + at[i] + 4 && hi > 0x04000000u + at[i])
            m |= 1u << i;
    return m;
}

/* Called by the renderer after each visible line: run H-blank DMAs that are
 * still enabled in the I/O registers (DMA_STOP clears the bit there). */
void Platform_HBlankDma(int line)
{
    int ch;
    (void)line;
    sRefWrites = 0;
    for (ch = 0; ch < 4; ch++) {
        u32 cnt = sDma[ch].cnt, dst = sDma[ch].dst;
        u32 unit = (cnt & DMA_32BIT_F) ? 4 : 2, count = (cnt & 0xFFFF) ? (cnt & 0xFFFF) : 0x4000;
        u32 d = dst & ~(unit - 1);
        if (((cnt >> 28) & 3) != 2 || !(IO32(0xB8 + ch * 12) & (1u << 31)))
            continue;
        switch (DMA_DEST_MODE(cnt)) {
        case 1:  sRefWrites |= RefBits(d - (count - 1) * unit, d + unit); break;     /* decrement */
        case 2:  sRefWrites |= RefBits(d, d + unit); break;                          /* fixed */
        default: sRefWrites |= RefBits(d, d + count * unit); break;                  /* increment */
        }
        Transfer(&sDma[ch].src, &dst, cnt, count);
        if (((cnt >> 21) & 3) != 3)            /* not dest-reload: keep advancing */
            sDma[ch].dst = dst;
    }
}

/* sRefWrites of the last Platform_HBlankDma. */
unsigned Platform_HBlankDmaRefWrites(void)
{
    return sRefWrites;
}

/* Whether Platform_HBlankDma would transfer anything: an H-blank DMA set up
 * and still enabled in the I/O registers (Platform_HBlankDma's own test). */
int Platform_HasHBlankDma(void)
{
    int ch;
    for (ch = 0; ch < 4; ch++)
        if (((sDma[ch].cnt >> 28) & 3) == 2 && (IO32(0xB8 + ch * 12) & (1u << 31)))
            return 1;
    return 0;
}

void Platform_DmaSet(int channel, u32 src, u32 dst, u32 cnt)
{
    u32 count, unit, i, last;
    int sstep, dstep, noSource = 0;

    sDma[channel].src = src;
    sDma[channel].dst = dst;
    sDma[channel].cnt = cnt;
    /* Mirror the registers so code reading them back sees the values. */
    IO32(0xB0 + channel * 12) = src;
    IO32(0xB4 + channel * 12) = dst;
    IO32(0xB8 + channel * 12) = cnt;

    if (!(cnt & DMA_ENABLE_F) || DMA_START(cnt) != 0)
        return;                     /* not an immediate transfer */

    if ((dst < 0x02000000 && !Platform_IsHostMemory(dst)) || (src < 0x02000000 && !Platform_IsHostMemory(src))) {
        /* the GBA ignores writes to the BIOS area and cannot read it (sLatch); report the caller once */
        static void *sSeen[32];
        static unsigned sNum;
        void *caller = __builtin_return_address(0);
        unsigned i;
        for (i = 0; i < sNum && sSeen[i] != caller; i++)
            ;
        if (i == sNum && sNum < 32) {
            sSeen[sNum++] = caller;
            Platform_Log("DMA%d to/from BIOS area: src 0x%08x dst 0x%08x cnt 0x%08x, caller %p",
                         channel, src, dst, cnt, caller);
        }
        if (dst < 0x02000000 && !Platform_IsHostMemory(dst))
            return;
        noSource = 1;
    }

    count = cnt & 0xFFFF;
    if (count == 0)
        count = channel == 3 ? 0x10000 : 0x4000;
    unit = (cnt & DMA_32BIT_F) ? 4 : 2;
    sstep = DMA_SRC_MODE(cnt) == 0 ? (int)unit : DMA_SRC_MODE(cnt) == 1 ? -(int)unit : 0;
    dstep = DMA_DEST_MODE(cnt) == 1 ? -(int)unit : DMA_DEST_MODE(cnt) == 2 ? 0 : (int)unit;

    if (noSource) {
        src = (u32)(uintptr_t)&sLatch;
        sstep = 0;
    }
    src &= ~(unit - 1);
    dst &= ~(unit - 1);
    last = dst + (count - 1) * dstep;
    MarkWrites(dst, dstep, unit, count);
    gFrameStats.copyBytes += count * unit;
    if (count * unit >= 1024)       /* room loads copy tile graphics: profile those */
        Platform_ProfileSpanBegin();
    if (sstep == (int)unit && dstep == (int)unit && (dst + count * unit <= src || src + count * unit <= dst)) {
        /* a plain forward copy without overlap: the same bytes as unit by unit */
        memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, count * unit);
    } else if (sstep == 0 && dstep == (int)unit) {
        /* a fill (clears of buffers and VRAM): the value is read once, as
         * a source inside the destination is rewritten with that value */
        Mem_Fill((void *)(uintptr_t)dst, unit == 4 ? *(volatile u32 *)src : *(volatile u16 *)src,
                 unit, count);
    } else {
        for (i = 0; i < count; i++) {
            if (unit == 4)
                *(volatile u32 *)dst = *(volatile u32 *)src;
            else
                *(volatile u16 *)dst = *(volatile u16 *)src;
            src += sstep;
            dst += dstep;
        }
    }
    sLatch = unit == 4 ? *(volatile u32 *)(uintptr_t)last : *(volatile u16 *)(uintptr_t)last * 0x10001u;
    if (count * unit >= 1024)
        Platform_ProfileSpanEnd(PROF_GAME_COPY);
    IO32(0xB8 + channel * 12) = cnt & ~DMA_ENABLE_F;
}
