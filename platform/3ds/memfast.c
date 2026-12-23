/* ARMv6K memcpy, memmove and memset replacing devkitARM newlib's generic C
 * implementations.
 *
 * Newlib copies/fills one word at a time without prefetching and falls back
 * to byte loops for upward-overlapping memmove. Without an L2 cache on the
 * Old 3DS, unprefetched transfers larger than the 16 KiB L1 data cache stall
 * on every cache line. Here:
 * - memcpy / downward memmove: align destination to 32-byte cache lines and
 *   burst 32 bytes per iteration via 8-register LDMIA/STMIA with PLD
 *   prefetches on both source and destination.
 * - upward-overlapping memmove: mirrored LDMDB/STMDB backward burst.
 * - memset: broadcast fill word into r3-r10 and burst 32 bytes/iter with PLD.
 *
 * Mem_SelfTest (development builds, CVAOS_MEMTEST=1) verifies all three
 * against byte loops: lengths up to 300 and a few large ones, alignment
 * pairs and overlaps. It takes over a second on the console.
 * Loop-pattern distribution is disabled so GCC does not turn the fallback
 * loops into self-recursive calls. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define NO_LOOP_CALLS __attribute__((optimize("no-tree-loop-distribute-patterns")))

#include "platform.h"
#include "host.h"

/* The forward copy of memcpy, also memmove's when the destination lies
 * below the source (no restrict: the C loops must keep their order then). */
static inline __attribute__((always_inline)) void CopyForward(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n >= 64 && !(((uintptr_t)d ^ (uintptr_t)s) & 3)) {
        while ((uintptr_t)d & 3) {
            *d++ = *s++;
            n--;
        }
        /* destination on a cache line boundary: each block of 32 is one
         * line to store */
        while (((uintptr_t)d & 31) && n >= 4) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
        while (n >= 32) {
            __asm__ volatile(
                "pld [%0, #96]\n\t"
                "pld [%1, #64]\n\t"
                "ldmia %0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
                "stmia %1!, {r3, r4, r5, r6, r7, r8, r9, r10}"
                : "+r"(s), "+r"(d)
                :
                : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "memory");
            n -= 32;
        }
        while (n >= 4) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
    } else if (n >= 16 && !(((uintptr_t)d ^ (uintptr_t)s) & 3)) {
        while ((uintptr_t)d & 3) {
            *d++ = *s++;
            n--;
        }
        while (n >= 4) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
    }
    while (n) {
        *d++ = *s++;
        n--;
    }
}

NO_LOOP_CALLS void *memcpy(void *restrict dst, const void *restrict src, size_t n)
{
    CopyForward(dst, src, n);
    return dst;
}

NO_LOOP_CALLS void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;

    if (d == s || !n)
        return dst;
    /* the destination below the source (the difference wraps) or apart
     * from it: forward */
    if ((uintptr_t)d - (uintptr_t)s >= n) {
        CopyForward(d, s, n);
        return dst;
    }
    /* above it, overlapping: from the end down */
    d += n;
    s += n;
    if (n >= 64 && !(((uintptr_t)d ^ (uintptr_t)s) & 3)) {
        while ((uintptr_t)d & 3) {
            *--d = *--s;
            n--;
        }
        /* the destination's end on a cache line boundary */
        while (((uintptr_t)d & 31) && n >= 4) {
            d -= 4;
            s -= 4;
            *(uint32_t *)d = *(const uint32_t *)s;
            n -= 4;
        }
        while (n >= 32) {
            __asm__ volatile(
                "pld [%0, #-128]\n\t"
                "pld [%1, #-96]\n\t"
                "ldmdb %0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
                "stmdb %1!, {r3, r4, r5, r6, r7, r8, r9, r10}"
                : "+r"(s), "+r"(d)
                :
                : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "memory");
            n -= 32;
        }
        while (n >= 4) {
            d -= 4;
            s -= 4;
            *(uint32_t *)d = *(const uint32_t *)s;
            n -= 4;
        }
    } else if (n >= 16 && !(((uintptr_t)d ^ (uintptr_t)s) & 3)) {
        while ((uintptr_t)d & 3) {
            *--d = *--s;
            n--;
        }
        while (n >= 4) {
            d -= 4;
            s -= 4;
            *(uint32_t *)d = *(const uint32_t *)s;
            n -= 4;
        }
    }
    while (n) {
        *--d = *--s;
        n--;
    }
    return dst;
}

NO_LOOP_CALLS void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    uint32_t v = (uint8_t)c;

    v |= v << 8;
    v |= v << 16;
    if (n >= 16) {
        while ((uintptr_t)d & 3) {
            *d++ = (uint8_t)c;
            n--;
        }
        while (((uintptr_t)d & 31) && n >= 4) {
            *(uint32_t *)d = v;
            d += 4;
            n -= 4;
        }
        if (n >= 32) {
            /* the eight registers set once, then a line per store */
            __asm__ volatile(
                "mov r3, %2\n\t"
                "mov r4, %2\n\t"
                "mov r5, %2\n\t"
                "mov r6, %2\n\t"
                "mov r7, %2\n\t"
                "mov r8, %2\n\t"
                "mov r9, %2\n\t"
                "mov r10, %2\n"
                "1:\n\t"
                "pld [%0, #64]\n\t"
                "sub %1, %1, #32\n\t"
                "stmia %0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
                "cmp %1, #32\n\t"
                "bhs 1b"
                : "+r"(d), "+r"(n)
                : "r"(v)
                : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "cc", "memory");
        }
        while (n >= 4) {
            *(uint32_t *)d = v;
            d += 4;
            n -= 4;
        }
    }
    while (n) {
        *d++ = (uint8_t)c;
        n--;
    }
    return dst;
}

/* ---- start-up check ----
 * It runs at every start, so it is kept short: only the bytes around the
 * blocks are filled and compared, and of the lengths over 128 (whole cache
 * lines more, the same loops) every 13th is tried. */
#define NEXT_LENGTH(n) ((n) < 128 ? 1 : 13)

static uint8_t sA[4096 + 64], sB[4096 + 64], sC[4096 + 64];

static void Fill(uint8_t *p, size_t n, uint32_t seed)
{
    size_t i;
    for (i = 0; i < n; i++) {
        seed = seed * 1103515245u + 12345u;
        p[i] = (uint8_t)(seed >> 16);
    }
}

static int Same(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

/* One memmove within sB of n bytes from offset so to offset dof against
 * the same through a separate buffer (sA) into a copy (sC) */
NO_LOOP_CALLS static void MoveCase(size_t n, size_t so, size_t dof, uint32_t seed)
{
    size_t lo = (so < dof ? so : dof) - 16, hi = (so > dof ? so : dof) + n + 16, i;

    Fill(sB + lo, hi - lo, seed);
    for (i = lo; i < hi; i++)
        sC[i] = sB[i];
    for (i = 0; i < n; i++)
        sA[i] = sB[so + i];
    for (i = 0; i < n; i++)
        sC[dof + i] = sA[i];
    if (memmove(sB + dof, sB + so, n) != sB + dof || !Same(sB + lo, sC + lo, hi - lo))
        Platform_Fatal("memmove self-test failed: length %u, from %u to %u", (unsigned)n, (unsigned)so,
                       (unsigned)dof);
}

/* memmove: lengths 0-300 at every source alignment, the destination
 * 1-12 bytes either way, and n - 1, n, n + 1 (just overlapping, touching,
 * apart), n / 2, n - 32, n + 32, 31 and 33 bytes either way; a few large
 * blocks with fewer near steps. */
NO_LOOP_CALLS static void MoveSelfTest(void)
{
    static const size_t big[] = { 512, 1000, 2048, 2600 };
    size_t n, k;
    int sa, i, ns;

    for (k = 0; k < 4 + 301; k += k < 4 ? 1 : NEXT_LENGTH(k - 4)) {
        int steps[24 + 16], dd;
        n = k < 4 ? big[k] : k - 4;
        ns = 0;
        if (k < 4) {    /* large blocks: fewer near steps */
            static const int near[6] = { 1, -1, 3, -3, 4, -4 };
            for (i = 0; i < 6; i++)
                steps[ns++] = near[i];
        } else {
            for (dd = -12; dd <= 12; dd++)
                if (dd)
                    steps[ns++] = dd;
        }
        {
            const int far[8] = { (int)n - 1, (int)n, (int)n + 1, (int)n / 2, (int)n - 32, (int)n + 32, 31, 33 };
            for (i = 0; i < 8; i++) {
                steps[ns++] = far[i];
                steps[ns++] = -far[i];
            }
        }
        for (sa = 0; sa < 4; sa++)
            for (i = 0; i < ns; i++) {
                size_t so;
                dd = steps[i];
                if (!dd)
                    continue;
                so = 32 + (size_t)sa + (size_t)(dd < 0 ? -dd : 0);
                if (so + (size_t)(dd > 0 ? dd : 0) + n + 16 > sizeof(sB))
                    continue;
                MoveCase(n, so, (size_t)((int)so + dd), (uint32_t)(n * 977 + (size_t)sa * 131 + (size_t)i));
            }
    }
}

/* memcpy and memset against byte loops; the bytes around the target must
 * stay untouched. Platform_Fatal on a difference. */
NO_LOOP_CALLS void Mem_SelfTest(void)
{
    static const size_t big[] = { 512, 1000, 2048, 4095, 4096 };
    size_t n, i, k;
    int sa, da;

    for (k = 0; k < 5 + 301; k += k < 5 ? 1 : NEXT_LENGTH(k - 5)) {
        size_t size;    /* the bytes looked at: 16 or more past the block */
        n = k < 5 ? big[k] : k - 5;
        size = n + 48;
        for (sa = 0; sa < 8; sa++)
            for (da = 0; da < 8; da++) {
                if (k < 5 && (sa & 3) != (da & 3) && !(sa == 1 && da == 0))
                    continue;   /* large blocks: matching alignments and one other */
                Fill(sA, size, (uint32_t)(n * 64 + sa * 8 + da));
                Fill(sB, size, (uint32_t)(n * 64 + sa * 8 + da) ^ 0x5A5A5A5Au);
                for (i = 0; i < size; i++)
                    sC[i] = sB[i];
                for (i = 0; i < n; i++)
                    sC[16 + da + i] = sA[16 + sa + i];
                if (memcpy(sB + 16 + da, sA + 16 + sa, n) != sB + 16 + da || !Same(sB, sC, size))
                    Platform_Fatal("memcpy self-test failed: length %u, alignments %d/%d", (unsigned)n, sa, da);
                if (sa)
                    continue;
                for (i = 0; i < n; i++)
                    sC[16 + da + i] = (uint8_t)(0xA5 + n);
                if (memset(sB + 16 + da, (int)(0x3A5 + n), n) != sB + 16 + da || !Same(sB, sC, size))
                    Platform_Fatal("memset self-test failed: length %u, alignment %d", (unsigned)n, da);
            }
    }
    MoveSelfTest();
    Platform_Log("memcpy/memmove/memset: ARMv6 block versions, self-test passed");
}
