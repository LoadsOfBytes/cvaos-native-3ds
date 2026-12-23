@ MMPX for the ARM11 of the 3DS, one row of source pixels into the 3DS texture
@ layout (filter2x.c, MmpxBandAs: the rules there are the reference; these
@ are the same in the same order, the output bit for bit the same).
@
@   void Mmpx3dsRow(const uint32_t *p, uint16_t *out, int groups);
@
@ p: the first pixel of the row in the padded rows of filter2x.c (one pixel
@ per word, PW words per row, three rows and three pixels around readable);
@ out: the texel of its block (8-byte aligned); groups: pixels / 4. Four
@ pixels of a row are four 2x2 blocks at bytes 0, 8, 32, 40 of 128 (the
@ 8x8 tiles of the texture), the next four 128 bytes on.
@
@ Why by hand (the code GCC made: ~215 instructions per pixel, ~560 stack
@ accesses in the function): the five pixels most tests use and the four
@ output pixels stay in registers, the others are loaded where a test needs
@ them (an immediate offset reaches three rows up and down). Each rule
@ starts with a cheap test that rarely passes; only then a branch to the
@ rest of the rule, kept out of the loop (.subsection 1), so the usual path
@ runs straight through: no taken branches to predict, a short loop in the
@ instruction cache. Brightness only where a rule gets that far.
@
@ Registers: r0 p, r1 out, vE vD vF (the pixel and the two beside it:
@ aliases of r4 r6 r7, sliding along the group - this pixel's E and F are
@ the next one's D and E), r5 B, r8 H, r10 J, r9 K, r11 L, r12 M (the
@ block: top-left, top-right, bottom-left, bottom-right), lr which of B D F
@ H equal E (bits 1 2 4 8) and which pairs of them are equal (bits 16 D-B,
@ 32 B-F, 64 H-D, 128 F-H: each rule's own test of one of those pairs is
@ then a bit test, an intersection's two at once), r2 r3 scratch; the rest
@ of a rule saves lr at [sp, #4] and uses it as scratch too.
@
@ Straight edges at once: every rule needs a pair equal (the 1:1 slopes,
@ intersections and 2:1 slopes name one), except the four intersections
@ of E with a brighter neighbour (RJ), which need exactly one of B D F H
@ equal to E (three others and their brightness differ). With no pair equal
@ and none, two, three or four of them equal to E - a horizontal edge (D F
@ equal E), a vertical one (B H), one pixel standing out - the block is E.

    .set PWB, 984                   @ bytes per padded row (filter2x.c: PW 246 words)
    .set mB, 1
    .set mD, 2
    .set mF, 4
    .set mH, 8
    .set pDB, 16
    .set pBF, 32
    .set pHD, 64
    .set pFH, 128

    .arm
    .syntax unified
    .text

@ the rest of each rule (.subsection 1, after the loop): named for profiles
    .subsection 1
    .type   Mmpx3dsCold, %function
Mmpx3dsCold:
    .subsection 0

@ the brightness MMPX compares: the sum of the 8-bit channels of RGB565 s
    .macro LUMA d, s, t
    mov     \t, \s, lsr #11
    mov     \d, \t, lsl #3
    add     \d, \d, \t, lsr #2
    and     \t, \s, #0x7E0
    add     \d, \d, \t, lsr #3
    add     \d, \d, \t, lsr #9
    and     \t, \s, #0x1F
    add     \d, \d, \t, lsl #3
    add     \d, \d, \t, lsr #2
    .endm

@ 1:1 slope: (X == Y (pair bit pXY) && X != Z1 && X != Z2) && (E == c0 || E
@ == c1 || E == c2) && (E == c0 || L(E) >= L(X)) && (c0 != W || E != P || E
@ != Q || L(E) < L(X)) -> T = X. T still holds E (these rules come first,
@ each sets its own).
    .macro R11 T, X, pXY, Z1, Z2, c0, c1, c2, W, oP, oQ
    tst     lr, #\pXY
    bne     .Lc\@
.Ls\@:
    .subsection 1
.Lc\@:
    cmp     \X, \Z1
    cmpne   \X, \Z2
    beq     .Ls\@
    str     lr, [sp, #4]
    ldr     r3, [r0, #\c0]
    ldr     lr, [r0, #\c1]
    ldr     r2, [r0, #\c2]
    cmp     vE, r3
    beq     .La\@
    cmp     vE, lr
    cmpne   vE, r2
    bne     .Lx\@
    LUMA    lr, vE, r2              @ E != c0: L(E) >= L(X) needed
    LUMA    r2, \X, \T
    mov     \T, vE
    cmp     lr, r2
    blo     .Lx\@
    cmp     r3, \W
    bne     .Lt\@
    ldr     r3, [r0, #\oP]
    ldr     r2, [r0, #\oQ]
    cmp     vE, r3
    cmpeq   vE, r2
    bne     .Lt\@
    b       .Lx\@
.La\@:                              @ E == c0
    cmp     vE, \W
    bne     .Lt\@
    ldr     r3, [r0, #\oP]
    ldr     r2, [r0, #\oQ]
    cmp     vE, r3
    cmpeq   vE, r2
    bne     .Lt\@
    LUMA    lr, vE, r2
    LUMA    r2, \X, \T
    mov     \T, vE
    cmp     lr, r2
    bhs     .Lx\@
.Lt\@:
    mov     \T, \X
.Lx\@:
    ldr     lr, [sp, #4]
    b       .Ls\@
    .subsection 0
    .endm

@ intersection: E == Y1 (mask bit mY) && E != X (bit mX) && X == Z1 && X == Z2
@ (pair bits pZ) && E == c1 && E == c2 && E == cq && X != far -> T1 = T2 = X
    .macro RI T1, T2, X, mX, mY, pZ, c1, c2, cq, far
    and     r3, lr, #(\mY | \mX | \pZ)
    cmp     r3, #(\mY | \pZ)
    beq     .Lc\@
.Ls\@:
    .subsection 1
.Lc\@:
    ldr     r3, [r0, #\c1]
    ldr     r2, [r0, #\c2]
    cmp     vE, r3
    cmpeq   vE, r2
    bne     .Ls\@
    ldr     r3, [r0, #\cq]
    ldr     r2, [r0, #\far]
    cmp     vE, r3
    bne     .Ls\@
    cmp     \X, r2
    movne   \T1, \X
    movne   \T2, \X
    b       .Ls\@
    .subsection 0
    .endm

@ intersection: E == Y (mask bit mY), E != N1, N2 (bits mN), E == e1, e2, e3,
@ E != n1, n2, L(X) < L(E) -> T1 = T2 = X
    .macro RJ T1, T2, X, mY, mN, e1, e2, e3, n1, n2
    and     r3, lr, #(\mY | \mN)
    cmp     r3, #\mY
    beq     .Lc\@
.Ls\@:
    .subsection 1
.Lc\@:
    ldr     r3, [r0, #\e1]
    ldr     r2, [r0, #\e2]
    cmp     vE, r3
    cmpeq   vE, r2
    bne     .Ls\@
    ldr     r3, [r0, #\e3]
    ldr     r2, [r0, #\n1]
    cmp     vE, r3
    bne     .Ls\@
    cmp     vE, r2
    ldrne   r3, [r0, #\n2]
    beq     .Ls\@
    cmp     vE, r3
    beq     .Ls\@
    str     lr, [sp, #4]
    LUMA    lr, \X, r3
    LUMA    r2, vE, r3
    cmp     lr, r2
    movlo   \T1, \X
    movlo   \T2, \X
    ldr     lr, [sp, #4]
    b       .Ls\@
    .subsection 0
    .endm

@ 2:1 slope: X == Req (pair bit pReq), o1, o2; X != Rne, one; and the
@ conditions around it in filter2x.c: X != Ro, E, oa, ob -> T = Src
    .macro R21 T, Src, X, pReq, Rne, o1, o2, one, Ro, oa, ob
    tst     lr, #\pReq
    bne     .Lc\@
.Ls\@:
    .subsection 1
.Lc\@:
    cmp     \X, \Rne
    cmpne   \X, \Ro
    cmpne   \X, vE
    beq     .Ls\@
    ldr     r3, [r0, #\o1]
    ldr     r2, [r0, #\o2]
    cmp     \X, r3
    cmpeq   \X, r2
    bne     .Ls\@
    ldr     r3, [r0, #\one]
    ldr     r2, [r0, #\oa]
    cmp     \X, r3
    ldrne   r3, [r0, #\ob]
    beq     .Ls\@
    cmp     \X, r2
    cmpne   \X, r3
    movne   \T, \Src
    b       .Ls\@
    .subsection 0
    .endm

@ one pixel: j its byte offset from r0, o the offset of its block from r1;
@ pD pE pF the registers of D E F this pixel (vD vE vF while it is done)
    .macro PIXEL j, o, pD, pE, pF
    vD      .req \pD
    vE      .req \pE
    vF      .req \pF
    .set oA, \j - PWB - 4
    .set oB, \j - PWB
    .set oC, \j - PWB + 4
    .set oD, \j - 4
    .set oF, \j + 4
    .set oG, \j + PWB - 4
    .set oH, \j + PWB
    .set oI, \j + PWB + 4
    .set oP, \j - 2 * PWB
    .set oQ, \j - 8
    .set oR, \j + 8
    .set oS, \j + 2 * PWB
    .set o30, \j + 12
    .set om30, \j - 12
    .set o03, \j + 3 * PWB
    .set o0m3, \j - 3 * PWB
    .set o2m1, \j + 8 - PWB
    .set om2m1, \j - 8 - PWB
    .set o21, \j + 8 + PWB
    .set om21, \j - 8 + PWB
    .set o12, \j + 4 + 2 * PWB
    .set o1m2, \j + 4 - 2 * PWB
    .set om12, \j - 4 + 2 * PWB
    .set om1m2, \j - 4 - 2 * PWB
    ldr     vF, [r0, #oF]
    ldr     r5, [r0, #oB]
    ldr     r8, [r0, #oH]
    cmp     vE, vD
    moveq   lr, #mD
    movne   lr, #0
    cmp     vE, vF
    orreq   lr, lr, #mF
    cmp     vE, r5
    orreq   lr, lr, #mB
    cmp     vE, r8
    orreq   lr, lr, #mH
    @ E == B == D == F == H: no rule applies (each needs one of them to
    @ differ from E or from another of them), the block is E
    cmp     lr, #15
    beq     .Lfl\@
    cmp     vD, r5
    orreq   lr, lr, #pDB
    cmp     r5, vF
    orreq   lr, lr, #pBF
    cmp     r8, vD
    orreq   lr, lr, #pHD
    cmp     vF, r8
    orreq   lr, lr, #pFH
    @ no pair equal and not exactly one of B D F H equal to E: the block is
    @ E (bit E&15 of 0x116 - bits 1 2 4 8 - tells exactly one)
    and     r2, lr, #15
    mov     r3, #0x22C              @ (0x116 << 1: bit 1 after the shift)
    mov     r3, r3, lsr r2
    and     r3, r3, #2
    orrs    r3, r3, lr, lsr #4
    beq     .Lfl\@
    mov     r9, vE
    mov     r10, vE
    mov     r11, vE
    mov     r12, vE
    @ 1:1 slopes
    R11     r10, vD, pDB, r8, vF, oA, oC, oG, vD, oP, oQ
    R11     r9, r5, pBF, vD, r8, oC, oA, oI, r5, oP, oR
    R11     r11, r8, pHD, vF, r5, oG, oA, oI, r8, oS, oQ
    R11     r12, vF, pFH, r5, vD, oI, oC, oG, r8, oR, oS
    @ intersections
    RI      r9, r12, vF, mF, mD, pBF|pFH, oC, oI, oQ, o30
    RI      r10, r11, vD, mD, mF, pDB|pHD, oA, oG, oR, om30
    RI      r11, r12, r8, mH, mB, pHD|pFH, oG, oI, oP, o03
    RI      r10, r9, r5, mB, mH, pDB|pBF, oA, oC, oS, o0m3
    RJ      r10, r9, r5, mH, mD|mF, oG, oI, oS, oA, oC
    RJ      r11, r12, r8, mB, mD|mF, oA, oC, oP, oG, oI
    RJ      r9, r12, vF, mD, mB|mH, oA, oG, oQ, oC, oI
    RJ      r10, r11, vD, mF, mB|mH, oC, oI, oR, oA, oG
    @ 2:1 slopes
    R21     r11, r12, r8, pFH, vD, oG, oR, o2m1, r5, oA, oC
    R21     r12, r11, r8, pHD, vF, oI, oQ, om2m1, r5, oA, oC
    R21     r10, r9, r5, pBF, vD, oA, oR, o21, r8, oI, oG
    R21     r9, r10, r5, pDB, vF, oC, oQ, om21, r8, oI, oG
    R21     r10, r11, vD, pHD, r5, oA, oS, o12, vF, oI, oC
    R21     r11, r10, vD, pDB, r8, oG, oP, o1m2, vF, oI, oC
    R21     r9, r12, vF, pFH, r5, oC, oS, om12, vD, oA, oG
    R21     r12, r9, vF, pBF, r8, oI, oP, om1m2, vD, oA, oG
    orr     r10, r10, r9, lsl #16   @ J | K << 16
    orr     r11, r11, r12, lsl #16  @ L | M << 16
.Lst\@:
    strd    r10, r11, [r1, #\o]
    .subsection 1
.Lfl\@:                             @ the block is E
    orr     r10, vE, vE, lsl #16
    mov     r11, r10
    b       .Lst\@
    .subsection 0
    .unreq  vD
    .unreq  vE
    .unreq  vF
    .endm

    .global Mmpx3dsRow
    .type   Mmpx3dsRow, %function
    .p2align 5
Mmpx3dsRow:
    push    {r4-r11, lr}
    sub     sp, sp, #12
    add     r2, r0, r2, lsl #4
    str     r2, [sp]                @ the end of p; [sp, #4]: lr saved by a rule
1:
    ldr     r6, [r0, #-4]           @ D and E of the group's first pixel
    ldr     r4, [r0]
    PIXEL   0, 0, r6, r4, r7
    PIXEL   4, 8, r4, r7, r6
    PIXEL   8, 32, r7, r6, r4
    PIXEL   12, 40, r6, r4, r7
    add     r0, r0, #16
    add     r1, r1, #128
    ldr     r3, [sp]
    cmp     r0, r3
    blo     1b
    add     sp, sp, #12
    pop     {r4-r11, pc}
    .size   Mmpx3dsRow, . - Mmpx3dsRow

    .subsection 1
    .size   Mmpx3dsCold, . - Mmpx3dsCold
    .subsection 0
