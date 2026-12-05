/* Cortex-A57 wrappers and pattern-fill routines for libsystem_platform.dylib. */

.text
.p2align 4
.global _switch_platform_bzero
_switch_platform_bzero:
    mov     x2, x1
    mov     w1, #0
    b       ___memset_aarch64

/* void memset_pattern4(void *b, const void *pattern4, size_t len) */
.p2align 4
.global _switch_memset_pattern4
_switch_memset_pattern4:
    cbz     x2, L_mp4_ret
    ldr     w3, [x1]
    dup     v0.4s, w3
    b       L_mp_common
L_mp4_ret:
    ret

/* void memset_pattern8(void *b, const void *pattern8, size_t len) */
.p2align 4
.global _switch_memset_pattern8
_switch_memset_pattern8:
    cbz     x2, L_mp8_ret
    ldr     x3, [x1]
    dup     v0.2d, x3
    b       L_mp_common
L_mp8_ret:
    ret

/* void memset_pattern16(void *b, const void *pattern16, size_t len) */
.p2align 4
.global _switch_memset_pattern16
_switch_memset_pattern16:
    cbz     x2, L_mp16_ret
    ldr     q0, [x1]
L_mp_common:
    cmp     x2, #16
    b.lo    L_mp_tail
    cmp     x2, #64
    b.lo    L_mp_16
L_mp_loop64:
    stp     q0, q0, [x0]
    stp     q0, q0, [x0, #32]
    add     x0, x0, #64
    sub     x2, x2, #64
    cmp     x2, #64
    b.hs    L_mp_loop64
    cbz     x2, L_mp16_ret
L_mp_16:
    cmp     x2, #16
    b.lo    L_mp_tail
    str     q0, [x0], #16
    sub     x2, x2, #16
    b       L_mp_16
L_mp_tail:
    cbz     x2, L_mp16_ret
    /* Partial trailing bytes copy from the start of the 16-byte pattern in v0. */
    fmov    x3, d0
    tbz     x2, #3, L_mp_t4
    str     x3, [x0], #8
    umov    x3, v0.d[1]
L_mp_t4:
    tbz     x2, #2, L_mp_t2
    str     w3, [x0], #4
    lsr     x3, x3, #32
L_mp_t2:
    tbz     x2, #1, L_mp_t1
    strh    w3, [x0], #2
    lsr     x3, x3, #16
L_mp_t1:
    tbz     x2, #0, L_mp16_ret
    strb    w3, [x0]
L_mp16_ret:
    ret
