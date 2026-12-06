.text
.p2align 4

.private_extern _memcpy
_memcpy:
    mov x3, x0
    cmp x2, #16
    b.lo L_mc_tail
L_mc_16:
    ldr q0, [x1], #16
    str q0, [x3], #16
    sub x2, x2, #16
    cmp x2, #16
    b.hs L_mc_16
L_mc_tail:
    cbz x2, L_mc_ret
L_mc_1:
    ldrb w4, [x1], #1
    strb w4, [x3], #1
    subs x2, x2, #1
    b.ne L_mc_1
L_mc_ret:
    ret

.p2align 4
.private_extern _bzero
_bzero:
    mov x2, x1
    mov w1, #0
    b _memset

.private_extern ___bzero
___bzero:
    mov x2, x1
    mov w1, #0
    b _memset

.p2align 4
.private_extern _memset
_memset:
    mov x3, x0
    dup v0.16b, w1
    cmp x2, #64
    b.lo L_ms_16
L_ms_64:
    stp q0, q0, [x3]
    stp q0, q0, [x3, #32]
    add x3, x3, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs L_ms_64
L_ms_16:
    cmp x2, #16
    b.lo L_ms_tail
    str q0, [x3], #16
    sub x2, x2, #16
    b L_ms_16
L_ms_tail:
    cbz x2, L_ms_ret
L_ms_1:
    strb w1, [x3], #1
    subs x2, x2, #1
    b.ne L_ms_1
L_ms_ret:
    ret

.p2align 4
.private_extern _memset_pattern16
_memset_pattern16:
    cbz x2, L_mp_ret
    ldr q0, [x1]
    cmp x2, #64
    b.lo L_mp_16
L_mp_64:
    stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    add x0, x0, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs L_mp_64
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
