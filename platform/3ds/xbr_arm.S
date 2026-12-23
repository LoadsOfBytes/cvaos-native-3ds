@ xBR (2xBR, level 2) for the ARM11 of the 3DS: row upscaler (Xbr3dsRow) and
@ row-preparation helpers (XbrPad3ds, XbrMap3ds, XbrPlus3ds) writing directly
@ into the 3DS Morton texture layout (bit-exact with filter2x.c reference).
@
@   void Xbr3dsRow(const struct Px *p, const struct Pl *q, uint16_t *out, int groups);
@
@ p: the first pixel of the row in the padded rows of filter2x.c (struct
@ Px: colour, Y Y Y U, Y Y Y V; PW per row of the strip, a row around readable); q: the
@ same place in its plus sums (struct Pl: pb, ps halfwords in a word; the
@ maps, struct Mp: bs, sl, are PLOFF bytes before them); out: the texel of the first block
@ (8-byte aligned); groups: pixels / 4. Four pixels of a row are four 2x2
@ blocks at bytes 0, 8, 32, 40 of 128 (the 8x8 tiles of the texture).
@
@ The loop only finds the corners that pass the first two tests of
@ XbrCorner (E differs from both pixels beside the corner; de <= di, from
@ the plus sums), without branches; a pixel without one (about half of a
@ detailed picture) is a block of E. The others go to XbrBlock (after the
@ loop), which does the rest of the rule for those corners.
@
@ Loop registers: r0 p, r1 q, r2 out, r3 which corners (bits 1 bottom-right,
@ 2 top-right, 4 top-left, 8 bottom-left), r4 r5 r8 D E F (colours, the
@ roles sliding along the group: PIXEL), r6 H, r7 B, r9-r12, lr plus sums.
@
@ A comparison of a high half with a low one needs no unpacking: for words
@ a, b, a >= b << 16 exactly when a_hi >= b_lo (a_lo < 65536).

    .set PXB, 12                    @ sizeof(struct Px)
    .set PXR, 864                   @ bytes per padded row of a strip (filter2x.c: SW 72 x 12)
    .set PLR, 288                   @ bytes per row of the maps and plus sums (72 x 4)
    .set PLOFF, 2016                @ the maps lie this far before the plus sums (MAP_ROWS 7 x PLR)
    .set PW, 72

@ reg = the halfword at byte offset off from base (off - 2 when it is the
@ high half: ldrh reaches only 255 bytes)
    .macro LDHW reg, base, off
    .if (\off) & 2
    ldr     \reg, [\base, #(\off) - 2]
    .else
    ldr     \reg, [\base, #\off]
    .endif
    .endm
    .macro EXTHW reg, off
    .if (\off) & 2
    mov     \reg, \reg, lsr #16
    .else
    uxth    \reg, \reg
    .endif
    .endm

    .arm
    .syntax unified
    .text

@ a with w/32 of px (filter2x.c, Mix): the channels spread out (green in
@ the high half), x * (32 - w) + y * w = 32 x + w (y - x) shifted down
@ early (exact: the sum fits). r2: 0x07E0F81F, r9: px spread out so;
@ r8 r10 scratch.
    .macro MIX d, a, w
    orr     r8, \a, \a, lsl #16
    and     r8, r8, r2
    sub     r10, r9, r8
    .if \w == 16
    add     r8, r10, r8, lsl #1
    and     r8, r2, r8, lsr #1
    .elseif \w == 8
    add     r8, r10, r8, lsl #2
    and     r8, r2, r8, lsr #2
    .elseif \w == 24
    add     r10, r10, r10, lsl #1
    add     r8, r10, r8, lsl #2
    and     r8, r2, r8, lsr #2
    .elseif \w == 28
    rsb     r10, r10, r10, lsl #3
    add     r8, r10, r8, lsl #3
    and     r8, r2, r8, lsr #3
    .else
    .error "MIX weight"
    .endif
    orr     r8, r8, r8, lsr #16
    uxth    \d, r8
    .endm
@ r2 = 0x07E0F81F, r9 = px (r11) spread out, for MIX
    .macro MIXSETUP
    ldr     r2, =0x07E0F81F
    orr     r9, r11, r11, lsl #16
    and     r9, r9, r2
    .endm

@ a halfword loaded by LDHW against 64: the low half alone first
@ (PREP64); a high half compares as the word (its low half below 65536)
    .macro PREP64 reg, off
    .if ((\off) & 2) == 0
    uxth    \reg, \reg
    .endif
    .endm
    .macro CMP64 reg, off, cond
    .ifb \cond
    .if (\off) & 2
    cmp     \reg, #0x400000
    .else
    cmp     \reg, #64
    .endif
    .else
    .if (\off) & 2
    cmp\cond \reg, #0x400000
    .else
    cmp\cond \reg, #64
    .endif
    .endif
    .endm

@ offsets for the corner towards (_sx, _sy): pixel (dx, dy) of the rule
@ (bytes from p), the map entry of the distance between rule pixels a and b
@ (from the maps at E: the map of their diagonal at the upper one, bs at 0,
@ sl at 2), as filter2x.c, XbrCorner, P and D
    .macro POFF name, dx, dy
    .set \name, (_sy * (\dy) * PW + _sx * (\dx)) * PXB
    .endm
    .macro DOFF name, ax, ay, bx, by
    .set _rax, _sx * (\ax)
    .set _ray, _sy * (\ay)
    .set _rbx, _sx * (\bx)
    .set _rby, _sy * (\by)
    .if ((_rbx - _rax) * (_rby - _ray)) > 0
    .set _mx, _rax
    .if _rbx < _rax
    .set _mx, _rbx
    .endif
    .set _my, _ray
    .if _rby < _ray
    .set _my, _rby
    .endif
    .set \name, (_my * PW + _mx) * 4
    .else
    .if _ray < _rby
    .set \name, (_ray * PW + _rax) * 4 + 2
    .else
    .set \name, (_rby * PW + _rbx) * 4 + 2
    .endif
    .endif
    .endm

@ the rest of the corner towards (sx, sy) when its bit is set; n3 n2 n1 the
@ registers of the block pixels: the corner, beside it, above/below it.
@ r0 p, r1 q of the pixel; r2 (the output pointer is on the stack), r8-r12,
@ lr scratch. The tests of the slopes (shallow, steep) without branches,
@ the loads ahead of their use.
    .macro CORNER sx, sy, bit, n3, n2, n1
    .set _sx, \sx
    .set _sy, \sy
    tst     r3, #\bit
    beq     .Lk\@
    POFF    oF, 1, 0
    POFF    oH, 0, 1
    POFF    oG, -1, 1
    POFF    oC, 1, -1
    POFF    oD, -1, 0
    POFF    oB, 0, -1
    DOFF    oec, 0, 0, 1, -1
    DOFF    oeg, 0, 0, -1, 1
    DOFF    ohd, 0, 1, -1, 0
    DOFF    ofb, 1, 0, 0, -1
    DOFF    oei, 0, 0, 1, 1
    DOFF    od1, 1, 0, 2, 1
    DOFF    od2, 0, 1, 1, 2
    @ de, di (see XbrCorner): the plus sums around the middle of E-I
    .set _iy, (_sy - 1) / 2
    .set _ps, (_iy * PW + (_sx + 1) / 2) * 4 + 2
    .set _pb, (_iy * PW + (_sx - 1) / 2) * 4
    .if _sx * _sy > 0
    .set _de, _ps
    .set _di, _pb
    .else
    .set _de, _pb
    .set _di, _ps
    .endif
    LDHW    r8, r1, _de
    LDHW    r9, r1, _di
    ldr     r10, [r0, #4]
    ldr     r11, [r0, #oF + 4]
    ldr     r12, [r0, #oH + 4]
    ldr     lr, [r0, #8]
    EXTHW   r8, _de
    EXTHW   r9, _di
    usad8   r11, r10, r11
    usad8   r10, r10, r12
    ldr     r12, [r0, #oF + 8]
    sub     r9, r9, r8              @ di - de (>= 0)
    ldr     r8, [r0, #oH + 8]
    usada8  r11, lr, r12, r11       @ dist(E, F)
    sub     r12, r1, #(PLOFF & 0xFF00)
    usada8  r10, lr, r8, r10        @ dist(E, H)
    sub     r12, r12, #(PLOFF & 0xFF)   @ the maps at E
    LDHW    r8, r12, oeg
    LDHW    lr, r12, oec
    @ px: F if dist(E, F) <= dist(E, H), else H
    cmp     r11, r10
    ldrls   r11, [r0, #oF]
    ldrhi   r11, [r0, #oH]
    @ de < di and an edge clear enough, else the corner half way: eg or
    @ ec < 64, fb and hd >= 64, or ei < 64 and the two next to it >= 64
    cmp     r9, #0
    beq     .Lm16\@
    PREP64  r8, oeg
    PREP64  lr, oec
    CMP64   r8, oeg
    CMP64   lr, oec, hs
    blo     .Lc\@
    LDHW    r8, r12, ofb
    LDHW    lr, r12, ohd
    LDHW    r10, r12, oei
    PREP64  r8, ofb
    PREP64  lr, ohd
    CMP64   r8, ofb
    CMP64   lr, ohd, hs
    bhs     .Lc\@
    PREP64  r10, oei
    CMP64   r10, oei
    bhs     .Lm16\@
    LDHW    r8, r12, od1
    LDHW    lr, r12, od2
    PREP64  r8, od1
    PREP64  lr, od2
    CMP64   r8, od1
    CMP64   lr, od2, hs
    blo     .Lm16\@
.Lc\@:
    @ ke = dist(F, G), ki = dist(H, C)
    ldr     r8, [r0, #oF + 4]
    ldr     r10, [r0, #oG + 4]
    ldr     r9, [r0, #oH + 4]
    ldr     lr, [r0, #oC + 4]
    ldr     r12, [r0, #oF + 8]
    usad8   r8, r8, r10
    ldr     r10, [r0, #oG + 8]
    usad8   r9, r9, lr
    ldr     lr, [r0, #oH + 8]
    ldr     r2, [r0, #oC + 8]
    usada8  r8, r12, r10, r8        @ ke
    ldr     r12, [r0, #oG]
    usada8  r10, lr, r2, r9         @ ki
    ldr     r9, [r0]                @ E
    ldr     lr, [r0, #oD]
    @ the slopes: r2 >= 0 shallow (2 ke <= ki), r8 >= 0 steep (ke >= 2 ki)
    sub     r2, r10, r8, lsl #1
    sub     r8, r8, r10, lsl #1
    @ shallow also needs E != G and D != G, steep E != C and B != C
    cmp     r9, r12
    cmpne   lr, r12
    ldr     lr, [r0, #oC]
    ldr     r10, [r0, #oB]
    orreq   r2, r2, #0x80000000
    cmp     r9, lr
    cmpne   r10, lr
    orreq   r8, r8, #0x80000000
    cmp     r2, #0
    blt     .Lns\@
    MIXSETUP
    cmp     r8, #0
    blt     .Lsh\@
    MIX     \n3, \n3, 28            @ both
    MIX     \n2, \n2, 8
    mov     \n1, \n2
    b       .Lk\@
.Lsh\@:
    MIX     \n3, \n3, 24            @ shallow: into the pixel beside
    MIX     \n2, \n2, 8
    b       .Lk\@
.Lns\@:
    cmp     r8, #0
    blt     .Lm16\@
    MIXSETUP
    MIX     \n3, \n3, 24            @ steep: into the one above/below
    MIX     \n1, \n1, 8
    b       .Lk\@
.Lm16\@:
    MIXSETUP
    MIX     \n3, \n3, 16
.Lk\@:
    .endm

@ one pixel of the loop: j its number in the group (p + 12 j, q + 4 j), o
@ the offset of its block from out; pD pE pF the registers of D E F (they
@ slide along the group: this pixel's E and F are the next one's D and E,
@ so a pixel loads only F of the three).
@
@ Every corner test of XbrCorner starts with E != both pixels beside the
@ corner, and each corner has D or F beside it, and B or H: with D == E ==
@ F (a horizontal run), or B == E == H (a vertical one), no corner passes
@ and the block is E - without the other loads and tests. (The two plus
@ sums loaded before the second test fill the loads' latency.)
    .macro PIXEL j, o, pD, pE, pF
    .set pj, \j * PXB
    .set qj, \j * 4
    ldr     \pF, [r0, #pj + PXB]
    ldr     r6, [r0, #pj + PXR]     @ H (needed unless the run below)
    cmp     \pD, \pE
    cmpeq   \pE, \pF
    beq     .Lf\@                   @ D == E == F
    ldr     r7, [r0, #pj - PXR]     @ B
    ldr     r10, [r1, #qj]          @ pb | ps << 16 at E
    ldr     r12, [r1, #qj - 4]      @ left
    cmp     r6, \pE
    cmpeq   r7, \pE
    beq     .Lf\@                   @ B == E == H
    ldr     r9, [r1, #qj + 4]       @ right
    ldr     r11, [r1, #qj - PLR]    @ above
    ldr     lr, [r1, #qj - PLR - 4] @ above left
    @ a corner passes: di >= de (C set), then E != the two beside it (teq
    @ keeps C): hi
    cmp     r10, r12, lsl #16       @ bottom-left: di ps at E, de pb left; H, D
    teqcs   \pE, r6
    teqne   \pE, \pD
    movhi   r3, #8
    movls   r3, #0
    uxth    r10, r10
    cmp     r10, r9, lsr #16        @ bottom-right: di pb at E, de ps right; H, F
    teqcs   \pE, r6
    teqne   \pE, \pF
    orrhi   r3, r3, #1
    ldr     r9, [r1, #qj - PLR + 4] @ above right
    uxth    lr, lr
    cmp     lr, r11, lsr #16        @ top-left: di pb above left, de ps above; B, D
    teqcs   \pE, r7
    teqne   \pE, \pD
    orrhi   r3, r3, #4
    cmp     r9, r11, lsl #16        @ top-right: di ps above right, de pb above; B, F
    teqcs   \pE, r7
    teqne   \pE, \pF
    orrhi   r3, r3, #2
    cmp     r3, #0
    bne     .Lb\@
.Lf\@:
    orr     r10, \pE, \pE, lsl #16
    mov     r11, r10
    strd    r10, r11, [r2, #\o]
.Ln\@:
    .subsection 1
.Lb\@:
    .if pj
    add     r0, r0, #pj
    add     r1, r1, #qj
    .endif
    .if \o
    add     r2, r2, #\o
    .endif
    bl      XbrBlock                @ (r4-r12, lr lost; r0-r3 kept)
    .if pj
    sub     r0, r0, #pj
    sub     r1, r1, #qj
    .endif
    .if \o
    sub     r2, r2, #\o
    .endif
    .if \j < 3
    ldr     \pE, [r0, #pj]          @ the next pixel's D and E again
    ldr     \pF, [r0, #pj + PXB]
    .endif
    b       .Ln\@
    .subsection 0
    .endm

    .global Xbr3dsRow
    .type   Xbr3dsRow, %function
    .p2align 5
Xbr3dsRow:
    push    {r4-r11, lr}
    sub     sp, sp, #12
    add     r3, r3, r3, lsl #1
    add     r3, r0, r3, lsl #4
    str     r3, [sp]                @ the end of p (48 bytes a group); [sp, #4]: lr of XbrBlock
1:
    ldr     r8, [r0, #-PXB]         @ D and E of the group's first pixel
    ldr     r4, [r0]
    PIXEL   0, 0, r8, r4, r5
    PIXEL   1, 8, r4, r5, r8
    PIXEL   2, 32, r5, r8, r4
    PIXEL   3, 40, r8, r4, r5
    add     r0, r0, #(4 * PXB)
    add     r1, r1, #16
    add     r2, r2, #128
    ldr     r3, [sp]
    cmp     r0, r3
    blo     1b
    add     sp, sp, #12
    pop     {r4-r11, pc}
    .size   Xbr3dsRow, . - Xbr3dsRow

@ the block of the pixel at r0 (p) / r1 (q) with corners r3 into r2 (out),
@ the corners in the order of filter2x.c; keeps r0-r3; of its caller,
@ [sp, #4] and [sp, #8] are free (lr, out)
    .type   XbrBlock, %function
XbrBlock:
    str     lr, [sp, #4]
    str     r2, [sp, #8]
    ldr     r4, [r0]
    mov     r5, r4
    mov     r6, r4
    mov     r7, r4
    @ block: r4 top-left, r5 top-right, r6 bottom-left, r7 bottom-right
    CORNER  1, 1, 1, r7, r6, r5
    CORNER  1, -1, 2, r5, r4, r7
    CORNER  -1, -1, 4, r4, r5, r6
    CORNER  -1, 1, 8, r6, r7, r4
    ldr     r2, [sp, #8]
    orr     r8, r4, r5, lsl #16
    orr     r9, r6, r7, lsl #16
    strd    r8, r9, [r2]
    ldr     lr, [sp, #4]
    bx      lr
    .ltorg
    .size   XbrBlock, . - XbrBlock

@ ---- xBR row-preparation helpers (filter2x.c: PadRow, MapRow, PlusRow) ----

@ void XbrPad3ds(struct Px *d, const uint16_t *s, int n, const uint32_t *yuv):
@ n pixels of s with their Y Y Y U, Y Y Y V (yuv: Y << 16 | U << 8 | V).
@ The last colour's two words stay in r9, r10 (r11 the colour; -1 at the
@ start, no colour): a pixel of the same colour as the one before - most of
@ them in a picture of flat areas - is only stored, without the table load
@ (the table is 256 KiB, a load from it mostly a cache miss) and the work.
@ Two pixels a word load where s is word aligned (one alone first if not).
    .macro PADPX c, t
    mov     r11, \c
    mov     r8, \t, lsr #16
    orr     r8, r8, r8, lsl #8
    orr     r8, r8, r8, lsl #8      @ Y Y Y
    and     r9, \t, #0xFF00
    orr     r9, r8, r9, lsl #16     @ U on top
    orr     r10, r8, \t, lsl #24    @ V on top
    .endm
@ pixel c (r4 or r5) out, t scratch
    .macro PADONE c, t
    cmp     \c, r11
    beq     .Ls\@
    ldr     \t, [r3, \c, lsl #2]
    PADPX   \c, \t
.Ls\@:
    stmia   r0!, {\c, r9, r10}
    .endm
    .global XbrPad3ds
    .type   XbrPad3ds, %function
    .p2align 5
XbrPad3ds:
    push    {r4-r11}
    mvn     r11, #0
    cmp     r2, #0
    ble     3f
    tst     r1, #2
    beq     1f
    ldrh    r4, [r1], #2            @ s not word aligned: one pixel first
    PADONE  r4, r6
    subs    r2, r2, #1
    beq     3f
1:
    subs    r2, r2, #2
    blt     2f
4:
    ldr     r7, [r1], #4
    uxth    r4, r7
    mov     r5, r7, lsr #16
    PADONE  r4, r6
    PADONE  r5, r7
    subs    r2, r2, #2              @ (after PADONE: it sets the flags)
    bge     4b
2:
    tst     r2, #1                  @ one left (r2 = -1)
    beq     3f
    ldrh    r4, [r1]
    PADONE  r4, r6
3:
    pop     {r4-r11}
    bx      lr
    .size   XbrPad3ds, . - XbrPad3ds

@ void XbrMap3ds(struct Mp *o, const struct Px *a, int n3): 3 n3 places from
@ a on (b: the row below): bs = dist(a[x], b[x + 1]), sl = dist(a[x], b[x - 1]),
@ one word bs | sl << 16; b[x - 1], b[x], b[x + 1] (Y Y Y U, Y Y Y V) rotate
@ through r4-r9
    .macro MAPX bmA, bmB, bpA, bpB
    ldr     \bpA, [r1, #PXR + PXB + 4]
    ldr     \bpB, [r1, #PXR + PXB + 8]
    ldr     r10, [r1, #4]
    ldr     r11, [r1, #8]
    add     r1, r1, #PXB
    usad8   lr, r10, \bmA
    usad8   r12, r10, \bpA
    usada8  lr, r11, \bmB, lr       @ sl
    usada8  r12, r11, \bpB, r12     @ bs
    orr     r12, r12, lr, lsl #16
    str     r12, [r0], #4
    .endm
    .global XbrMap3ds
    .type   XbrMap3ds, %function
    .p2align 5
XbrMap3ds:
    push    {r4-r11, lr}
    ldr     r4, [r1, #PXR - PXB + 4]
    ldr     r5, [r1, #PXR - PXB + 8]
    ldr     r6, [r1, #PXR + 4]
    ldr     r7, [r1, #PXR + 8]
1:
    MAPX    r4, r5, r8, r9
    MAPX    r6, r7, r4, r5
    MAPX    r8, r9, r6, r7
    subs    r2, r2, #1
    bne     1b
    pop     {r4-r11, pc}
    .size   XbrMap3ds, . - XbrMap3ds

@ void XbrPlus3ds(struct Pl *o, const struct Mp *c, int n3): 3 n3 places from
@ c on: pb, ps = the entries above and below + left + right + 4 x the one
@ there - both halves in one word addition (each sum < 65536); c[x - 1],
@ c[x], c[x + 1] rotate through r4-r6
    .macro PLUSX p, c, n
    ldr     r10, [r1, #-PLR]
    ldr     r11, [r1, #PLR]
    ldr     \n, [r1, #4]!
    add     r12, \p, \c, lsl #2
    add     r12, r12, r10
    add     r12, r12, r11
    add     r12, r12, \n
    str     r12, [r0], #4
    .endm
    .global XbrPlus3ds
    .type   XbrPlus3ds, %function
    .p2align 5
XbrPlus3ds:
    push    {r4-r6, r10, r11, lr}
    ldr     r4, [r1, #-4]
    ldr     r5, [r1]
1:
    PLUSX   r4, r5, r6
    PLUSX   r5, r6, r4
    PLUSX   r6, r4, r5
    subs    r2, r2, #1
    bne     1b
    pop     {r4-r6, r10, r11, pc}
    .size   XbrPlus3ds, . - XbrPlus3ds
