// 64-bit multiplication for the DSi's ARM9, in ARM code and placed in ITCM.
//
// The libgcc and picolibc this build links are the Thumb-1 multilibs, and Thumb-1 has no long
// multiply: libgcc's __aeabi_lmul builds a 64-bit product out of 16-bit pieces, and picolibc's
// __math_u64_mulhi_u64 calls it four times. picolibc's sqrt and atan2 for this target are
// integer implementations made of those products, and the battles ask for a bullet's speed
// (sqrt) and direction (atan2) dozens of times a frame. The ARM9 has UMULL and UMLAL in ARM
// state, so each routine below is a handful of instructions. They compute the same exact
// integer results, so the libm results do not change by a bit. Defining every symbol of
// libgcc's _muldi3.o and picolibc's libm_support_mulhi64.c.o keeps those objects out of the
// link, as src/platform/dsi/udiv_itcm.cpp does for division.

#if REGML_DSI

asm(R"(
    .section .itcm, "ax", %progbits
    .syntax unified
    .arm
    .align 2

    @ Low 64 bits of a 64 x 64 product: r1:r0 * r3:r2.
    .global __aeabi_lmul
    .global __muldi3
    .type __aeabi_lmul, %function
    .type __muldi3, %function
__aeabi_lmul:
__muldi3:
    mul     r3, r0, r3
    mla     r1, r2, r1, r3
    mov     ip, r0
    umull   r0, r3, ip, r2
    add     r1, r1, r3
    bx      lr
    .size __aeabi_lmul, . - __aeabi_lmul
    .size __muldi3, . - __muldi3

    @ High 64 bits of the unsigned 128-bit product r1:r0 * r3:r2.
    .global __math_u64_mulhi_u64
    .type __math_u64_mulhi_u64, %function
__math_u64_mulhi_u64:
    push    {r4, r5, r6, lr}
    umull   r4, r5, r0, r2          @ r5 = high word of alo * blo
    mov     r6, #0
    umlal   r5, r6, r0, r3          @ r6:r5 = that + alo * bhi (fits in 64 bits)
    mov     r4, #0
    umlal   r5, r4, r1, r2          @ r4:r5 = r5 + ahi * blo (fits in 64 bits)
    umull   r0, ip, r1, r3          @ ip:r0 = ahi * bhi
    adds    r0, r0, r6
    adc     ip, ip, #0
    adds    r0, r0, r4
    adc     ip, ip, #0
    pop     {r4, r5, r6, pc}
    .size __math_u64_mulhi_u64, . - __math_u64_mulhi_u64

    @ High 64 bits of the signed 128-bit product: the unsigned one, minus b when a is
    @ negative and minus a when b is negative.
    .global __math_s64_mulhi_s64
    .type __math_s64_mulhi_s64, %function
__math_s64_mulhi_s64:
    push    {r4, r5, r6, r7, r8, lr}
    mov     r4, r0
    mov     r5, r1
    mov     r6, r2
    mov     r7, r3
    bl      __math_u64_mulhi_u64
    cmp     r5, #0
    bge     1f
    subs    r0, r0, r6
    sbc     r1, r1, r7
1:  cmp     r7, #0
    bge     2f
    subs    r0, r0, r4
    sbc     r1, r1, r5
2:  pop     {r4, r5, r6, r7, r8, pc}
    .size __math_s64_mulhi_s64, . - __math_s64_mulhi_s64
    .text
    .thumb
)");

#endif
