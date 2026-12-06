/* Native ARMv8.0 DSC offload splices for libBNNS.dylib MatMul and FullyConnected (24B119). */

.text

.p2align 4
.global _switch_bnns_matmul
_switch_bnns_matmul:
    cbz     x2, L_mm_orig
    cbz     x3, L_mm_orig
    cbz     x4, L_mm_orig
    ldr     w8, [x2, #0x90]
    ldr     w9, [x3, #0x90]
    ldr     w10, [x4, #0x90]
    mov     w11, #0x10
    movk    w11, #0x1, lsl #16 /* BNNSDataTypeFloat16 = 0x10010 */
    mov     w12, #0x20
    movk    w12, #0x1, lsl #16 /* BNNSDataTypeFloat32 = 0x10020 */

    /* Always intercept FP16 matmuls to avoid libBNNS ARMv8.2 FP16 trap storms on Cortex-A57. */
    cmp     w8, w11
    b.ne    L_mm_check_f32
    cmp     w9, w11
    b.ne    L_mm_orig
    cmp     w10, w11
    b.eq    L_mm_offload
    cmp     w10, w12
    b.eq    L_mm_offload
    b       L_mm_orig

L_mm_check_f32:
    cmp     w8, w12
    b.ne    L_mm_orig
    cmp     w9, w12
    b.ne    L_mm_orig
    cmp     w10, w12
    b.ne    L_mm_orig

    ldr     x13, [x2, #0x08]
    ldr     x14, [x2, #0x10]
    cmp     x13, x14
    csel    x13, x13, x14, hi
    cbz     x13, L_mm_orig
    ldr     x14, [x4, #0x08]
    ldr     x15, [x4, #0x10]
    cbz     x14, L_mm_orig
    cbz     x15, L_mm_orig
    umulh   x8, x14, x15
    cbnz    x8, L_mm_offload
    mul     x14, x14, x15
    umulh   x8, x14, x13
    cbnz    x8, L_mm_offload
    mul     x14, x14, x13
    cmp     x14, #0x40, lsl #12
    b.lo    L_mm_orig

L_mm_offload:
    sub     sp, sp, #0x60
    stp     fp, lr, [sp, #0x50]
    add     fp, sp, #0x50
    stp     x0, x1, [sp, #0x40]
    stp     x2, x3, [sp, #0x30]
    stp     x4, x5, [sp, #0x20]
    str     x6, [sp, #0x10]
    str     d0, [sp, #0x18]
    str     wzr, [sp, #0x00]

    adrp    x0, amx_bnns_dylib_path@PAGE
    add     x0, x0, amx_bnns_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_mm_fallback

    adrp    x1, amx_sym_bnns_matmul@PAGE
    add     x1, x1, amx_sym_bnns_matmul@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_mm_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldr     x6, [sp, #0x10]
    ldr     d0, [sp, #0x18]
    add     x7, sp, #0x00
    blr     x16
    cbz     w0, L_mm_fallback

    ldr     w0, [sp, #0x00]
    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
    ret

L_mm_fallback:
    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldr     x6, [sp, #0x10]
    ldr     d0, [sp, #0x18]
    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
L_mm_orig:
    b       _dsc_bnns_matmul_orig

.p2align 4
.global _switch_bnns_fc
_switch_bnns_fc:
    cbz     x0, L_fc_orig
    ldr     x8, [x0, #0x88]
    cbz     x8, L_fc_orig
    ldr     x8, [x0, #0x138]
    cbz     x8, L_fc_orig
    ldr     x8, [x0, #0x1e8]
    cbz     x8, L_fc_orig

    ldr     w8, [x0, #0x90]
    mov     w11, #0x10
    movk    w11, #0x1, lsl #16 /* BNNSDataTypeFloat16 */
    cmp     w8, w11
    b.eq    L_fc_offload

    mov     w12, #0x20
    movk    w12, #0x1, lsl #16 /* BNNSDataTypeFloat32 */
    cmp     w8, w12
    b.ne    L_fc_orig

    ldr     x9, [x0, #0x08]
    cbz     x9, L_fc_orig
    ldr     x10, [x0, #0x10]
    mov     x13, #1
    cmp     x10, #0
    csel    x10, x13, x10, eq
    ldr     x11, [x0, #0xc0]
    cbz     x11, L_fc_orig
    umulh   x12, x9, x10
    cbnz    x12, L_fc_offload
    mul     x9, x9, x10
    umulh   x12, x9, x11
    cbnz    x12, L_fc_offload
    mul     x9, x9, x11
    cmp     x9, #0x40, lsl #12
    b.lo    L_fc_orig

L_fc_offload:
    sub     sp, sp, #0x30
    stp     fp, lr, [sp, #0x20]
    add     fp, sp, #0x20
    stp     x0, x1, [sp, #0x10]
    str     wzr, [sp, #0x00]

    adrp    x0, amx_bnns_dylib_path@PAGE
    add     x0, x0, amx_bnns_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_fc_fallback

    adrp    x1, amx_sym_bnns_fc@PAGE
    add     x1, x1, amx_sym_bnns_fc@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_fc_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x10]
    add     x2, sp, #0x00
    blr     x16
    cbz     w0, L_fc_fallback

    ldr     w0, [sp, #0x00]
    ldp     fp, lr, [sp, #0x20]
    add     sp, sp, #0x30
    ret

L_fc_fallback:
    ldp     x0, x1, [sp, #0x10]
    ldp     fp, lr, [sp, #0x20]
    add     sp, sp, #0x30
L_fc_orig:
    b       _dsc_bnns_fc_orig

.section __TEXT,__const
.p2align 3
amx_bnns_dylib_path:
    .asciz "/usr/lib/Switch/libSwitchAMX.dylib"
.p2align 3
amx_sym_bnns_matmul:
    .asciz "switch_amx_bnns_matmul"
.p2align 3
amx_sym_bnns_fc:
    .asciz "switch_amx_bnns_fc"
