@ Scale2x for the ARM11 of the 3DS, one row of source pixels into the 3DS
@ texture layout (filter2x.c, Scale2xBandAs: the rule there is the
@ reference; the output is bit for bit the same).
@
@   void Scale2x3dsRow(const uint32_t *p, uint16_t *out, int groups);
@
@ p: the first pixel of the row in the padded rows of filter2x.c (one pixel
@ per word, zero-extended RGB565, PW words per row; the rows above and
@ below and a pixel either side readable); out: the texel of its block
@ (8-byte aligned); groups: pixels / 4. Four pixels of a row are four 2x2
@ blocks at bytes 0, 8, 32, 40 of 128 (the 8x8 tiles of the texture), the
@ next four 128 bytes on.
@
@ The rule (E the pixel, B above, H below, D left, F right): unless B == H
@ or D == F the corners take D or F where they equal B or H; else the block
@ is E. Pixel art is mostly runs and flat areas, where B == H or D == F
@ (D == E == F along a run, B == E == H down one): that test and the
@ block's two words are the whole usual path - 9 instructions a pixel. The
@ rest of the rule is out of the loop (.subsection 1), as in mmpx_arm.S.
@
@ Registers: r0 p, r1 out, r2 the end of p, vD vE vF (aliases of r4 r6 r7
@ sliding along the group: this pixel's E and F are the next one's D and
@ E), r5 B, r8 H, r10 r11 the block's top and bottom words (one STRD),
@ r3 r12 scratch.

    .set PWB, 984                   @ bytes per padded row (filter2x.c: PW 246 words)

    .arm
    .syntax unified
    .text

    .subsection 1
    .type   Scale2x3dsCold, %function
Scale2x3dsCold:
    .subsection 0

    .macro PIXEL j, o, pD, pE, pF
    vD      .req \pD
    vE      .req \pE
    vF      .req \pF
    ldr     r5, [r0, #\j - PWB]     @ B
    ldr     r8, [r0, #\j + PWB]     @ H
    ldr     vF, [r0, #\j + 4]       @ F
    orr     r10, vE, vE, lsl #16    @ the block all E
    mov     r11, r10
    cmp     r5, r8
    cmpne   vD, vF
    bne     .Lc\@
.Lb\@:
    strd    r10, r11, [r1, #\o]
    .subsection 1
.Lc\@:                              @ B != H, D != F
    mov     r3, vE
    cmp     vD, r5
    moveq   r3, vD                  @ top-left: D where D == B
    mov     r12, vE
    cmp     r5, vF
    moveq   r12, vF                 @ top-right: F where B == F
    pkhbt   r10, r3, r12, lsl #16
    mov     r3, vE
    cmp     vD, r8
    moveq   r3, vD                  @ bottom-left: D where D == H
    mov     r12, vE
    cmp     r8, vF
    moveq   r12, vF                 @ bottom-right: F where H == F
    pkhbt   r11, r3, r12, lsl #16
    b       .Lb\@
    .subsection 0
    .unreq  vD
    .unreq  vE
    .unreq  vF
    .endm

    .global Scale2x3dsRow
    .type   Scale2x3dsRow, %function
    .p2align 5
Scale2x3dsRow:
    push    {r4-r11}
    add     r2, r0, r2, lsl #4      @ the end of p
    cmp     r0, r2
    bhs     2f
1:
    ldr     r6, [r0, #-4]           @ D and E of the group's first pixel
    ldr     r4, [r0]
    PIXEL   0, 0, r6, r4, r7
    PIXEL   4, 8, r4, r7, r6
    PIXEL   8, 32, r7, r6, r4
    PIXEL   12, 40, r6, r4, r7
    add     r0, r0, #16
    add     r1, r1, #128
    cmp     r0, r2
    blo     1b
2:
    pop     {r4-r11}
    bx      lr
    .size   Scale2x3dsRow, . - Scale2x3dsRow

    .subsection 1
    .size   Scale2x3dsCold, . - Scale2x3dsCold
    .subsection 0
