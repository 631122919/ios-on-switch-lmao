/* Native ARMv8.0 leaf LL/SC fast paths for libsystem_pthread.dylib mutexes (24B119). */

.text

.p2align 4
.global _switch_pthread_mutex_lock
_switch_pthread_mutex_lock:
    ldr     x8, [x0]
    mov     w9, #0x545a
    movk    w9, #0x4d55, lsl #16
    cmp     x8, x9
    b.ne    L_pml_slow
    ldr     w8, [x0, #0xc]
    and     w9, w8, #0x1c0
    cmp     w9, #0x40
    b.eq    L_pml_slow
    tbnz    w8, #14, L_pml_unfair
    mrs     x11, TPIDRRO_EL0
    add     x8, x0, #0x27
    and     x8, x8, #0xfffffffffffffff8
    add     x10, x0, #0x1f
    and     x10, x10, #0xfffffffffffffff8
    ldur    x11, [x11, #-8]
1:
    ldaxr   x9, [x8]
    tbnz    w9, #1, L_pml_contended
    orr     x12, x9, #2
    stxr    w13, x12, [x8]
    cbnz    w13, 1b
    str     x11, [x10]
    mov     w0, #0
    ret
L_pml_unfair:
    mrs     x9, TPIDRRO_EL0
    ldr     w9, [x9, #0x18]
    and     w9, w9, #0xfffffffc
    add     x8, x0, #0x18
2:
    ldaxr   w10, [x8]
    cbnz    w10, L_pml_contended
    stxr    w11, w9, [x8]
    cbnz    w11, 2b
    mov     w0, #0
    ret
L_pml_contended:
    clrex
L_pml_slow:
    b       _dsc_pthread_mutex_lock_slow

.p2align 4
.global _switch_pthread_mutex_unlock
_switch_pthread_mutex_unlock:
    ldr     x8, [x0]
    mov     w9, #0x545a
    movk    w9, #0x4d55, lsl #16
    cmp     x8, x9
    b.ne    L_pmu_prologue
    ldr     w8, [x0, #0xc]
    and     w9, w8, #0x1c0
    cmp     w9, #0x40
    b.eq    L_pmu_prologue
    tbnz    w8, #14, L_pmu_prologue
    add     x10, x0, #0x1f
    and     x10, x10, #0xfffffffffffffff8
    add     x8, x0, #0x27
    and     x8, x8, #0xfffffffffffffff8
    str     xzr, [x10]
1:
    ldxr    x9, [x8]
    lsr     x10, x9, #32
    eor     w10, w10, w9
    tst     x10, #0xffffff00
    b.ne    L_pmu_waiters
    and     x10, x9, #0xfffffffffffffffd
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    mov     w0, #0
    ret
L_pmu_waiters:
    clrex
    b       _dsc_pthread_mutex_unlock_slow
L_pmu_prologue:
    b       _dsc_pthread_mutex_unlock_prologue

.p2align 4
.global _switch_pthread_mutex_trylock
_switch_pthread_mutex_trylock:
    ldr     x8, [x0]
    mov     w9, #0x545a
    movk    w9, #0x4d55, lsl #16
    cmp     x8, x9
    b.ne    L_pmt_badsig
    ldr     w8, [x0, #0xc]
    and     w9, w8, #0x1c0
    cmp     w9, #0x40
    b.eq    L_pmt_rec
    tbnz    w8, #14, L_pmt_unfair
    add     x8, x0, #0x1f
    and     x8, x8, #0xfffffffffffffff8
    mrs     x9, TPIDRRO_EL0
    ldur    x9, [x9, #-8]
    add     x10, x0, #0x27
    and     x10, x10, #0xfffffffffffffff8
1:
    ldaxr   x11, [x10]
    tbnz    w11, #1, L_pmt_busy
    orr     x12, x11, #2
    stxr    w13, x12, [x10]
    cbnz    w13, 1b
    mov     w0, #0
    str     x9, [x8]
    ret
L_pmt_busy:
    clrex
    dmb     ishld
    mov     w0, #16
    ret
L_pmt_badsig:
    mov     w1, #1
    b       _dsc_pthread_mutex_trylock_badsig
L_pmt_rec:
    mov     w1, #1
    b       _dsc_pthread_mutex_trylock_rec
L_pmt_unfair:
    mrs     x9, TPIDRRO_EL0
    ldr     w9, [x9, #0x18]
    and     w9, w9, #0xfffffffc
    add     x10, x0, #0x18
2:
    ldaxr   w8, [x10]
    cbnz    w8, L_pmt_unfair_busy
    stxr    w11, w9, [x10]
    cbnz    w11, 2b
    mov     w0, #0
    ret
L_pmt_unfair_busy:
    clrex
    mov     w0, #16
    ret
