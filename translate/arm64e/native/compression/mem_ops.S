.text
.p2align 4

.private_extern _memcpy
_memcpy:
    b ___memcpy_aarch64_simd

.private_extern _memmove
_memmove:
    b ___memcpy_aarch64_simd

.private_extern _memset
_memset:
    b ___memset_aarch64

.private_extern _memcmp
_memcmp:
    b ___memcmp_aarch64

.private_extern _strlen
_strlen:
    b ___strlen_aarch64

.private_extern _bzero
_bzero:
    mov x2, x1
    mov w1, #0
    b ___memset_aarch64

.private_extern ___bzero
___bzero:
    mov x2, x1
    mov w1, #0
    b ___memset_aarch64

.p2align 4
.private_extern _memset_pattern4
_memset_pattern4:
    cbz x2, L_mp_ret
    ldr w3, [x1]
    dup v0.4s, w3
    b L_mp_common

.p2align 4
.private_extern _memset_pattern8
_memset_pattern8:
    cbz x2, L_mp_ret
    ldr x3, [x1]
    dup v0.2d, x3
    b L_mp_common

.p2align 4
.private_extern _memset_pattern16
_memset_pattern16:
    cbz x2, L_mp_ret
    ldr q0, [x1]
L_mp_common:
    cmp x2, #16
    b.lo L_mp_tail
    cmp x2, #64
    b.lo L_mp_16
L_mp_loop64:
    stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    add x0, x0, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs L_mp_loop64
    cbz x2, L_mp_ret
L_mp_16:
    cmp x2, #16
    b.lo L_mp_tail
    str q0, [x0], #16
    sub x2, x2, #16
    b L_mp_16
L_mp_tail:
    cbz x2, L_mp_ret
    fmov x3, d0
    tbz x2, #3, L_mp_t4
    str x3, [x0], #8
    umov x3, v0.d[1]
L_mp_t4:
    tbz x2, #2, L_mp_t2
    str w3, [x0], #4
    lsr x3, x3, #32
L_mp_t2:
    tbz x2, #1, L_mp_t1
    strh w3, [x0], #2
    lsr x3, x3, #16
L_mp_t1:
    tbz x2, #0, L_mp_ret
    strb w3, [x0]
L_mp_ret:
    ret
