// Double comparisons for the DSi's ARM9, in ARM code and placed in ITCM.
//
// The game logic compares doubles thousands of times a frame (depths, positions, the GML
// comparison operators), and each comparison is a library call: the soft-float ABI has no
// compare instruction. libgcc's ARM routines go through two more calls and three stack
// operations for each one. These do the work directly: finite operands compare as sign and
// magnitude integers, and only infinities and NaNs take the longer path. The results are
// libgcc's for every input, NaNs included. Defining every symbol of libgcc's _arm_cmpdf2.o
// keeps that object out of the link (it is no longer copied to ITCM: see Makefile.blocksds).
//
// Flags as __aeabi_cdcmple sets them: Z when equal, C clear when a < b, and C set with Z clear
// when the operands are unordered. Only ip and the flags change.

#if REGML_DSI

#define REGML_DCMP_CORE(name, alo, ahi, blo, bhi)                                                \
    "    .type " #name ", %function\n"                                                          \
    #name ":\n"                                                                                 \
    "    mov     ip, " #ahi ", lsl #1\n"                                                       \
    "    mvns    ip, ip, asr #21\n"                                                             \
    "    movne   ip, " #bhi ", lsl #1\n"                                                       \
    "    mvnsne  ip, ip, asr #21\n"                                                             \
    "    beq     3f\n"                                                                          \
    "1:  orr     ip, " #alo ", " #blo "\n"                                                    \
    "    orr     ip, ip, " #ahi ", lsl #1\n"                                                   \
    "    orrs    ip, ip, " #bhi ", lsl #1\n"                                                   \
    "    beq     2f\n"                                                                          \
    "    teq     " #ahi ", " #bhi "\n"                                                        \
    "    bmi     4f\n"                                                                          \
    "    cmp     " #ahi ", #0\n"                                                               \
    "    blt     5f\n"                                                                          \
    "    cmp     " #ahi ", " #bhi "\n"                                                        \
    "    cmpeq   " #alo ", " #blo "\n"                                                        \
    "    bx      lr\n"                                                                          \
    "5:  cmp     " #bhi ", " #ahi "\n"                                                        \
    "    cmpeq   " #blo ", " #alo "\n"                                                        \
    "    bx      lr\n"                                                                          \
    "4:  cmp     " #bhi ", " #ahi "\n"                                                        \
    "    bx      lr\n"                                                                          \
    "2:  cmp     ip, ip\n"                                                                      \
    "    bx      lr\n"                                                                          \
    "3:  mov     ip, " #ahi ", lsl #1\n"                                                       \
    "    mvns    ip, ip, asr #21\n"                                                             \
    "    bne     6f\n"                                                                          \
    "    orrs    ip, " #alo ", " #ahi ", lsl #12\n"                                           \
    "    bne     7f\n"                                                                          \
    "6:  mov     ip, " #bhi ", lsl #1\n"                                                       \
    "    mvns    ip, ip, asr #21\n"                                                             \
    "    bne     1b\n"                                                                          \
    "    orrs    ip, " #blo ", " #bhi ", lsl #12\n"                                           \
    "    beq     1b\n"                                                                          \
    "7:  cmp     ip, #0\n"                                                                      \
    "    bx      lr\n"                                                                          \
    "    .size " #name ", . - " #name "\n"

#define REGML_DCMP_WRAP(name, core, cond_true, cond_false)                                       \
    "    .global " #name "\n"                                                                   \
    "    .type " #name ", %function\n"                                                          \
    #name ":\n"                                                                                 \
    "    str     lr, [sp, #-8]!\n"                                                              \
    "    bl      " #core "\n"                                                                  \
    "    mov" #cond_true "   r0, #1\n"                                                         \
    "    mov" #cond_false "   r0, #0\n"                                                        \
    "    ldr     lr, [sp], #8\n"                                                                \
    "    bx      lr\n"                                                                          \
    "    .size " #name ", . - " #name "\n"

asm("    .section .itcm, \"ax\", %progbits\n"
    "    .syntax unified\n"
    "    .arm\n"
    "    .align 2\n"
    // a against b, and b against a.
    REGML_DCMP_CORE(regml_dcmp_ab, r0, r1, r2, r3)
    REGML_DCMP_CORE(regml_dcmp_ba, r2, r3, r0, r1)

    "    .global __aeabi_cdcmple\n"
    "    .global __aeabi_cdcmpeq\n"
    "    .type __aeabi_cdcmple, %function\n"
    "    .type __aeabi_cdcmpeq, %function\n"
    "__aeabi_cdcmple:\n"
    "__aeabi_cdcmpeq:\n"
    "    b       regml_dcmp_ab\n"
    "    .global __aeabi_cdrcmple\n"
    "    .type __aeabi_cdrcmple, %function\n"
    "__aeabi_cdrcmple:\n"
    "    b       regml_dcmp_ba\n"

    // a == b: bitwise equal and not a NaN, or both zeros.
    "    .global __aeabi_dcmpeq\n"
    "    .type __aeabi_dcmpeq, %function\n"
    "__aeabi_dcmpeq:\n"
    "    teq     r0, r2\n"
    "    teqeq   r1, r3\n"
    "    bne     1f\n"
    "    mov     ip, r1, lsl #1\n"
    "    mvns    ip, ip, asr #21\n"
    "    movne   r0, #1\n"
    "    bxne    lr\n"
    "    orrs    ip, r0, r1, lsl #12\n"
    "    moveq   r0, #1\n"
    "    movne   r0, #0\n"
    "    bx      lr\n"
    "1:  orr     ip, r0, r2\n"
    "    orr     ip, ip, r1, lsl #1\n"
    "    orrs    ip, ip, r3, lsl #1\n"
    "    moveq   r0, #1\n"
    "    movne   r0, #0\n"
    "    bx      lr\n"
    "    .size __aeabi_dcmpeq, . - __aeabi_dcmpeq\n"

    REGML_DCMP_WRAP(__aeabi_dcmplt, regml_dcmp_ab, cc, cs)
    REGML_DCMP_WRAP(__aeabi_dcmple, regml_dcmp_ab, ls, hi)
    REGML_DCMP_WRAP(__aeabi_dcmpge, regml_dcmp_ba, ls, hi)
    REGML_DCMP_WRAP(__aeabi_dcmpgt, regml_dcmp_ba, cc, cs)

    // __eqdf2 and __nedf2: 0 when equal, 1 otherwise (unordered included).
    "    .global __eqdf2\n"
    "    .global __nedf2\n"
    "    .type __eqdf2, %function\n"
    "    .type __nedf2, %function\n"
    "__eqdf2:\n"
    "__nedf2:\n"
    "    str     lr, [sp, #-8]!\n"
    "    bl      regml_dcmp_ab\n"
    "    moveq   r0, #0\n"
    "    movne   r0, #1\n"
    "    ldr     lr, [sp], #8\n"
    "    bx      lr\n"
    // __cmpdf2, __ltdf2 and __ledf2: -1, 0 or 1, and 1 when unordered.
    "    .global __cmpdf2\n"
    "    .global __ltdf2\n"
    "    .global __ledf2\n"
    "    .type __cmpdf2, %function\n"
    "    .type __ltdf2, %function\n"
    "    .type __ledf2, %function\n"
    "__cmpdf2:\n"
    "__ltdf2:\n"
    "__ledf2:\n"
    "    str     lr, [sp, #-8]!\n"
    "    bl      regml_dcmp_ab\n"
    "    moveq   r0, #0\n"
    "    mvncc   r0, #0\n"
    "    movhi   r0, #1\n"
    "    ldr     lr, [sp], #8\n"
    "    bx      lr\n"
    // __gedf2 and __gtdf2: -1, 0 or 1, and -1 when unordered (b against a: unordered reads
    // as b > a).
    "    .global __gedf2\n"
    "    .global __gtdf2\n"
    "    .type __gedf2, %function\n"
    "    .type __gtdf2, %function\n"
    "__gedf2:\n"
    "__gtdf2:\n"
    "    str     lr, [sp, #-8]!\n"
    "    bl      regml_dcmp_ba\n"
    "    moveq   r0, #0\n"
    "    movcc   r0, #1\n"
    "    mvnhi   r0, #0\n"
    "    ldr     lr, [sp], #8\n"
    "    bx      lr\n"
    "    .text\n"
    "    .thumb\n");

#endif
