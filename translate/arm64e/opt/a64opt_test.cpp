// SPDX-License-Identifier: GPL-2.0-only
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
}
#include "translate/arm64e/opt/a64opt.h"

namespace {

// Small RAII MAP_JIT buffer for live Apple Silicon differential execution.
struct JitCode {
    uint8_t *base = nullptr;
    size_t size = 0;

    explicit JitCode(size_t sz) : size(sz)
    {
        void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            base = static_cast<uint8_t *>(p);
        }
    }

    ~JitCode()
    {
        if (base) {
            munmap(base, size);
        }
    }

    void Write(size_t off, const uint32_t *words, size_t nwords)
    {
        pthread_jit_write_protect_np(0);
        memcpy(base + off, words, nwords * sizeof(uint32_t));
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(base + off, nwords * sizeof(uint32_t));
    }

    template <typename Fn> Fn As(size_t off = 0) const
    {
        return reinterpret_cast<Fn>(base + off);
    }
};

uint32_t EncB(int32_t word_off)
{
    return 0x14000000u | (static_cast<uint32_t>(word_off) & 0x03FFFFFFu);
}

uint32_t EncBCond(uint32_t cond, int32_t word_off)
{
    return 0x54000000u | ((static_cast<uint32_t>(word_off) & 0x7FFFFu) << 5) | (cond & 0xFu);
}

uint32_t EncCbz64(uint32_t rt, int32_t word_off)
{
    return 0xB4000000u | ((static_cast<uint32_t>(word_off) & 0x7FFFFu) << 5) | (rt & 31u);
}

uint32_t EncAdrp(uint32_t rd, uint64_t pc, uint64_t target)
{
    int64_t pages = (static_cast<int64_t>(target & ~0xFFFull) - static_cast<int64_t>(pc & ~0xFFFull)) >> 12;
    uint32_t imm = static_cast<uint32_t>(pages) & 0x1FFFFFu;
    return 0x90000000u | ((imm & 3u) << 29) | ((imm >> 2) << 5) | (rd & 31u);
}

uint32_t EncAddImm64(uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

void AssertStrictlyArmv80(const struct a64opt_fn_out &out)
{
    ASSERT_GT(out.nwords, 0u);
    for (uint32_t i = 0; i < out.nwords; i++) {
        enum a64x_class c = a64x_classify(out.words[i]);
        EXPECT_FALSE(a64x_class_is_baseline(c))
            << "word[" << i << "] = 0x" << std::hex << out.words[i] << " (" << a64x_class_name(c) << ")";
    }
}

TEST(A64Opt, DeletesPacNopsDeadChecksAndUnusedDiscriminatorSetup)
{
    // Function:
    //   pacibsp
    //   movz x17, #0x1234              ; dead PAC discriminator -> MUST BE DELETED
    //   movk x17, #0x5678, lsl #16     ; dead PAC discriminator -> MUST BE DELETED
    //   pacia x0, x17                  ; PAC NOP -> DELETED
    //   movz x16, #0x99                ; LIVE value used by add x0, x0, x16 -> MUST SURVIVE!
    //   pacia x0, x16                  ; PAC NOP -> DELETED
    //   add x0, x0, x16
    //   autibsp                        ; 4-word dead PAC check head
    //   mov x16, x30
    //   xpaclri
    //   cmp x16, x30
    //   ; wait: standard 4-word dead check: autibsp; eor x16, x30, x30, lsl #1; tbz x16, #62, +8; brk #0xc471
    //   ret
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xD2824691u,  // movz x17, #0x1234
        0xF2AACF11u,  // movk x17, #0x5678, lsl #16
        0xDAC10220u,  // pacia x0, x17
        0xD2801330u,  // movz x16, #0x99
        0xDAC10200u,  // pacia x0, x16
        0x8B100000u,  // add x0, x0, x16
        0xD50323FFu,  // autibsp (dead check word 0)
        0xCA1E07D0u,  // eor x16, x30, x30, lsl #1 (dead check word 1)
        0xB6F00050u,  // tbz x16, #62, +8 (dead check word 2)
        0xD4388E20u,  // brk #0xc471 (dead check word 3)
        0xD65F03C0u,  // ret
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x100000000ull;
    in.clone_va = 0x100100000ull;
    in.allow_calls = false;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);

    EXPECT_EQ(out.stats.pac_nops_deleted, 3u);
    EXPECT_EQ(out.stats.dead_checks_deleted, 1u);
    EXPECT_EQ(out.stats.pac_disc_deleted, 2u);
    // Only: movz x16, #0x99; add x0, x0, x16; ret -> 3 instructions (down from 12)!
    EXPECT_EQ(out.nwords, 3u);

#if defined(__aarch64__)
    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    using Fn = uint64_t (*)(uint64_t);
    EXPECT_EQ(jit.As<Fn>()(100), 100u + 0x99u);
#endif
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, ZeroBranchInlineLseAndJscvtDifferential)
{
    // uint64_t fn(uint64_t *ptr, uint64_t delta, double d)
    //   pacibsp
    //   ldaddal x1, x9, [x0]     ; LSE atomic add, old value in x9
    //   fjcvtzs w10, d0          ; JSCVT double -> int32 in w10
    //   add x0, x9, x10
    //   retab
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xF8E10009u,  // ldaddal x1, x9, [x0]
        0x1E7E000Au,  // fjcvtzs w10, d0
        0x8B0A0120u,  // add x0, x9, x10
        0xD65F0FFFu,  // retab
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x100000000ull;
    in.clone_va = 0x100080000ull;
    in.allow_calls = false;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.inlined_sites, 2u);
    EXPECT_EQ(out.stats.pac_nops_deleted, 1u);
    EXPECT_EQ(out.stats.rewrite1_count, 1u);  // retab -> ret

#if defined(__aarch64__)
    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    using Fn = uint64_t (*)(uint64_t *, uint64_t, double);
    uint64_t val = 1000;
    uint64_t r = jit.As<Fn>()(&val, 77, 42.75);
    EXPECT_EQ(val, 1077u);
    EXPECT_EQ(r, 1000u + 42u);
#endif
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, RelocatesAdrpAndSinksColdBrkBlock)
{
#if defined(__aarch64__)
    // Allocate a single 128 KiB MAP_JIT arena:
    //   offset 0x00000: data page holding uint64_t kMagic = 0x1122334455667788
    //   offset 0x04000: original function (orig_va)
    //   offset 0x14000: cloned function (clone_va, +64 KiB away!)
    JitCode arena(128 * 1024);
    ASSERT_NE(arena.base, nullptr);

    const uint64_t data_va = reinterpret_cast<uint64_t>(arena.base) + 0x0000u;
    const uint64_t orig_va = reinterpret_cast<uint64_t>(arena.base) + 0x4000u;
    const uint64_t clone_va = reinterpret_cast<uint64_t>(arena.base) + 0x14000u;

    const uint64_t kMagic = 0x1122334455667788ull;
    uint32_t magic_words[2];
    memcpy(magic_words, &kMagic, sizeof(kMagic));
    arena.Write(0x0000u, magic_words, 2);

    // Function:
    //   0: pacibsp
    //   1: cbz x0, +2           ; if (x0 == 0) jump to cold brk (index 3)
    //   2: b +2                 ; jump to hot return (index 4)
    //   3: brk #1               ; COLD block in the middle of the function!
    //   4: adrp x8, data_va
    //   5: add x8, x8, #(data_va & 0xfff)
    //   6: ldr x0, [x8]
    //   7: retab
    const uint32_t fn[] = {
        0xD503237Fu,                          // 0: pacibsp
        EncCbz64(0, 2),                       // 1: cbz x0, #3 (cold)
        EncB(2),                              // 2: b #4 (hot)
        0xD4200020u,                          // 3: brk #1 (cold!)
        EncAdrp(8, orig_va + 16, data_va),    // 4: adrp x8, data_va
        EncAddImm64(8, 8, data_va & 0xFFFu),  // 5: add x8, x8, pageoff
        0xF9400100u,                          // 6: ldr x0, [x8]
        0xD65F0FFFu,                          // 7: retab
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = false;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.cold_blocks_sunk, 1u);
    // Cold BRK must be the very last word, and redundant `b #4` dropped!
    EXPECT_EQ(out.words[out.nwords - 1], 0xD4200020u);

    arena.Write(0x14000u, out.words, out.nwords);
    using Fn = uint64_t (*)(uint64_t);
    EXPECT_EQ(arena.As<Fn>(0x14000u)(1), kMagic);
    a64opt_fn_out_free(&out);
#endif
}

TEST(A64Opt, RejectsUnsafeCallsAndIndirectBr)
{
    const uint32_t with_bl[] = {
        0xD503237Fu,  // pacibsp
        0x94000100u,  // bl +0x400
        0xD65F0FFFu,  // retab
    };
    struct a64opt_fn_in in = {};
    in.words = with_bl;
    in.nwords = 3;
    in.orig_va = 0x100000000ull;
    in.clone_va = 0x100010000ull;
    in.allow_calls = false;

    struct a64opt_fn_out out = {};
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_UNSAFE);

    // Same function allowed when allow_calls == true.
    in.allow_calls = true;
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    a64opt_fn_out_free(&out);

    // Indirect BR always rejected.
    const uint32_t with_br[] = {
        0xD503237Fu,  // pacibsp
        0xD61F0200u,  // br x16
    };
    in.words = with_br;
    in.nwords = 2;
    in.allow_calls = true;
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_UNSAFE);
}

#if defined(__aarch64__)
TEST(A64OptFp16Loop, Lifts8hFmlaDotProductLoopLiveDifferential)
{
    // void dot8h(const _Float16 *a, const _Float16 *b, uint64_t count_vecs, _Float16 *out8)
    //   0: movi v0.16b, #0              (0x4F000400) ; v0 = 0
    //   1: ldr q1, [x0], #16            (0x3CC10401) ; loop header (block 1): load a[i]
    //   2: ldr q2, [x1], #16            (0x3CC10422) ; load b[i]
    //   3: fmla v0.8h, v1.8h, v2.8h     (0x4E420C20) ; ARMv8.2 FP16 FMLA!
    //   4: subs x2, x2, #1              (0xF1000442)
    //   5: b.ne -4                      (EncBCond(1, -4)) -> back to 1
    //   6: str q0, [x3]                 (0x3D800060) ; store accumulated .8h result
    //   7: ret                          (0xD65F03C0)
    const uint32_t fn[] = {
        0x4F000400u,      // 0: movi v0.4s, #0
        0x3CC10401u,      // 1: ldr q1, [x0], #16
        0x3CC10422u,      // 2: ldr q2, [x1], #16
        0x4E420C20u,      // 3: fmla v0.8h, v1.8h, v2.8h
        0xF1000442u,      // 4: subs x2, x2, #1
        EncBCond(1, -4),  // 5: b.ne #1
        0x3D800060u,      // 6: str q0, [x3]
        0xD65F03C0u,      // 7: ret
    };

    JitCode jit(32768);
    ASSERT_NE(jit.base, nullptr);
    const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t clone_va = orig_va + 4096;

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = false;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 1u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);  // Zero per-op FP16 fallback stubs!

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    constexpr size_t kVecs = 32;
    alignas(16) _Float16 a[kVecs * 8];
    alignas(16) _Float16 b[kVecs * 8];
    for (size_t i = 0; i < kVecs * 8; i++) {
        a[i] = static_cast<_Float16>((static_cast<int>(i % 13) - 6) * 0.25f);
        b[i] = static_cast<_Float16>((static_cast<int>((i * 5) % 11) - 5) * 0.125f);
    }

    alignas(16) _Float16 ref_out[8] = {};
    alignas(16) _Float16 opt_out[8] = {};
    using DotFn = void (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    jit.As<DotFn>(0)(a, b, kVecs, ref_out);
    jit.As<DotFn>(4096)(a, b, kVecs, opt_out);

    for (int lane = 0; lane < 8; lane++) {
        float rf = static_cast<float>(ref_out[lane]);
        float of = static_cast<float>(opt_out[lane]);
        EXPECT_NEAR(of, rf, std::fabs(rf) * 0.005f + 0.002f) << "lane " << lane;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64OptFp16Loop, Lifts4hStreamingFilterLoopWithByElementFmla)
{
    // void filter4h(const _Float16 *src, _Float16 *dst, const _Float16 *coeffs4, uint64_t nvecs)
    //   0: ldr d3, [x2]                 (0xFD400043) ; loop-invariant coeffs4 (.4h)
    //   1: ldr d0, [x0], #8             (0xFC408400) ; loop header: load 4 half-floats
    //   2: fmul v0.4h, v0.4h, v3.h[0]   (0x0F039000) ; scale by coeffs[0]
    //   3: fadd v0.4h, v0.4h, v3.4h     (0x0E431400) ; add coeffs[0..3]
    //   4: fneg v0.4h, v0.4h            (0x2EF8F800) ; negate
    //   5: str d0, [x1], #8             (0xFC008420) ; store 4 half-floats
    //   6: subs x3, x3, #1              (0xF1000463)
    //   7: b.ne -6                      (EncBCond(1, -6)) -> back to 1
    //   8: ret                          (0xD65F03C0)
    const uint32_t fn[] = {
        0xFD400043u,      // 0: ldr d3, [x2]
        0xFC408400u,      // 1: ldr d0, [x0], #8
        0x0F039000u,      // 2: fmul v0.4h, v0.4h, v3.h[0]
        0x0E431400u,      // 3: fadd v0.4h, v0.4h, v3.4h
        0x2EF8F800u,      // 4: fneg v0.4h, v0.4h
        0xFC008420u,      // 5: str d0, [x1], #8
        0xF1000463u,      // 6: subs x3, x3, #1
        EncBCond(1, -6),  // 7: b.ne #1
        0xD65F03C0u,      // 8: ret
    };

    JitCode jit(32768);
    ASSERT_NE(jit.base, nullptr);
    const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t clone_va = orig_va + 4096;

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = false;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 3u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    constexpr size_t kVecs = 16;
    alignas(16) _Float16 src[kVecs * 4];
    alignas(16) _Float16 ref_dst[kVecs * 4] = {};
    alignas(16) _Float16 opt_dst[kVecs * 4] = {};
    alignas(16) _Float16 coeffs[4] = {1.5f16, -0.5f16, 2.0f16, 0.25f16};
    for (size_t i = 0; i < kVecs * 4; i++) {
        src[i] = static_cast<_Float16>((static_cast<int>(i % 17) - 8) * 0.5f);
    }

    using FilterFn = void (*)(const _Float16 *, _Float16 *, const _Float16 *, uint64_t);
    jit.As<FilterFn>(0)(src, ref_dst, coeffs, kVecs);
    jit.As<FilterFn>(4096)(src, opt_dst, coeffs, kVecs);

    for (size_t i = 0; i < kVecs * 4; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.005f) << "idx " << i;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64OptFp16Loop, MixedIntegerOpFallsBackSoundlyToInlineFp16)
{
    // Loop mixes FP16 FADD with integer ADD on v0 -> must NOT lift loop, must still inline soundly!
    const uint32_t fn[] = {
        0xFD400041u,      // 0: ldr d1, [x2]
        0xFC408400u,      // 1: ldr d0, [x0], #8
        0x0E411400u,      // 2: fadd v0.4h, v0.4h, v1.4h
        0x0E618400u,      // 3: add v0.4h, v0.4h, v1.4h (integer op on v0!)
        0xFC008420u,      // 4: str d0, [x1], #8
        0xF1000463u,      // 5: subs x3, x3, #1
        EncBCond(1, -5),  // 6: b.ne #1
        0xD65F03C0u,      // 7: ret
    };

    JitCode jit(32768);
    ASSERT_NE(jit.base, nullptr);
    const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t clone_va = orig_va + 4096;

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 0u);
    EXPECT_EQ(out.stats.inlined_sites, 1u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    alignas(16) uint16_t src[8] = {0x3C00, 0x4000, 0x4200, 0x4400, 0x3800, 0xBC00, 0x4500, 0x0000};
    alignas(16) uint16_t c4[4] = {0x3800, 0x3C00, 0x0001, 0x4000};
    alignas(16) uint16_t ref_dst[8] = {};
    alignas(16) uint16_t opt_dst[8] = {};
    using MixFn = void (*)(const uint16_t *, uint16_t *, const uint16_t *, uint64_t);
    jit.As<MixFn>(0)(src, ref_dst, c4, 2);
    jit.As<MixFn>(4096)(src, opt_dst, c4, 2);
    for (int i = 0; i < 8; i++) {
        EXPECT_EQ(opt_dst[i], ref_dst[i]) << "lane " << i;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, ZeroBranchInlineCasalAndSwpalLiveDifferential)
{
    // uint64_t cas_and_swp(uint64_t *p, uint64_t expected, uint64_t desired, uint64_t *q, uint64_t swp_val)
    //   pacibsp
    //   casal x1, x2, [x0]      ; 0xC8E1FC02 -> x1 gets old value
    //   swpal x4, x9, [x3]      ; 0xF8E48069 -> x9 gets old *q
    //   add x0, x1, x9
    //   retab
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xC8E1FC02u,  // casal x1, x2, [x0]
        0xF8E48069u,  // swpal x4, x9, [x3]
        0x8B090020u,  // add x0, x1, x9
        0xD65F0FFFu,  // retab
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x100000000ull;
    in.clone_va = 0x100040000ull;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.inlined_sites, 2u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    using Fn = uint64_t (*)(uint64_t *, uint64_t, uint64_t, uint64_t *, uint64_t);

    // CAS succeeds
    uint64_t a = 10, b = 200;
    EXPECT_EQ(jit.As<Fn>()(&a, 10, 55, &b, 999), 210u);
    EXPECT_EQ(a, 55u);
    EXPECT_EQ(b, 999u);

    // CAS fails (must leave *p untouched and return actual *p)
    EXPECT_EQ(jit.As<Fn>()(&a, 10, 77, &b, 333), 55u + 999u);
    EXPECT_EQ(a, 55u);
    EXPECT_EQ(b, 333u);

    a64opt_fn_out_free(&out);
}

TEST(A64OptFp16Loop, LiftsLoopStartingAtBlockZero)
{
    // Loop header IS instruction 0 (no separate preheader block in input!):
    // void acc4h(const _Float16 *src, uint64_t nvecs, _Float16 *inout4)
    // Wait: v0 is passed in as argument 0 (live-in to block 0!) and returned in v0!
    // _Float16x4 acc(v0 = init, x0 = src, x1 = nvecs)
    //   0: ldr d1, [x0], #8           (0xFC408401)
    //   1: fadd v0.4h, v0.4h, v1.4h   (0x0E411400)
    //   2: subs x1, x1, #1            (0xF1000421)
    //   3: b.ne -3                    (EncBCond(1, -3)) -> back to 0!
    //   4: ret                        (0xD65F03C0)
    const uint32_t fn[] = {
        0xFC408401u,      // 0: ldr d1, [x0], #8
        0x0E411400u,      // 1: fadd v0.4h, v0.4h, v1.4h
        0xF1000421u,      // 2: subs x1, x1, #1
        EncBCond(1, -3),  // 3: b.ne #0
        0xD65F03C0u,      // 4: ret
    };

    JitCode jit(32768);
    ASSERT_NE(jit.base, nullptr);
    const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t clone_va = orig_va + 4096;

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 1u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    typedef _Float16 float16x4_t __attribute__((ext_vector_type(4)));
    float16x4_t init = {1.0f16, 2.0f16, 3.0f16, 4.0f16};
    alignas(16) _Float16 vals[16] = {
        0.5f16,  -0.5f16, 1.25f16, 0.25f16, 2.0f16, 1.0f16, -1.0f16, 0.5f16,
        0.25f16, 0.75f16, 0.5f16,  1.5f16,  1.0f16, 0.5f16, 0.25f16, -2.0f16,
    };

    using AccFn = float16x4_t (*)(float16x4_t, const _Float16 *, uint64_t);
    float16x4_t ref = jit.As<AccFn>(0)(init, vals, 4);
    float16x4_t opt = jit.As<AccFn>(4096)(init, vals, 4);
    for (int lane = 0; lane < 4; lane++) {
        EXPECT_NEAR(static_cast<float>(opt[lane]), static_cast<float>(ref[lane]), 0.005f) << "lane " << lane;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64OptFp16Loop, Lifts8hUnrolledLdpStpDupLd1Loop)
{
    const uint32_t fn[] = {
        0x4C407443u,      // 0: ld1 {v3.8h}, [x2]
        0xACC10400u,      // 1: ldp q0, q1, [x0], #32
        0x4E160462u,      // 2: dup v2.8h, v3.h[5]
        0x4E421400u,      // 3: fadd v0.8h, v0.8h, v2.8h
        0x6E421C21u,      // 4: fmul v1.8h, v1.8h, v2.8h
        0xAC810420u,      // 5: stp q0, q1, [x1], #32
        0xF1000463u,      // 6: subs x3, x3, #1
        EncBCond(1, -6),  // 7: b.ne #1
        0xD65F03C0u,      // 8: ret
    };

    JitCode jit(32768);
    ASSERT_NE(jit.base, nullptr);
    const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t clone_va = orig_va + 4096;

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 2u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    constexpr size_t kPairs = 8;
    alignas(16) _Float16 src[kPairs * 16];
    alignas(16) _Float16 ref_dst[kPairs * 16] = {};
    alignas(16) _Float16 opt_dst[kPairs * 16] = {};
    alignas(16) _Float16 scale[8] = {0.5f16, 1.0f16, -2.0f16, 3.0f16, 4.0f16, 1.75f16, -0.25f16, 2.5f16};
    for (size_t i = 0; i < kPairs * 16; i++) {
        src[i] = static_cast<_Float16>((static_cast<int>(i % 15) - 7) * 0.5f);
    }

    using PairFn = void (*)(const _Float16 *, _Float16 *, const _Float16 *, uint64_t);
    jit.As<PairFn>(0)(src, ref_dst, scale, kPairs);
    jit.As<PairFn>(4096)(src, opt_dst, scale, kPairs);

    for (size_t i = 0; i < kPairs * 16; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.005f) << "idx " << i;
    }
    a64opt_fn_out_free(&out);
}
#endif

}  // namespace
