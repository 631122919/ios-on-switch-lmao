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

TEST(A64Opt, NonLeafBlAndBlraaCloningLiveDifferentialAndRangeGate)
{
    JitCode arena(128 * 1024);
    ASSERT_NE(arena.base, nullptr);

    // Layout inside MAP_JIT arena:
    //   0x0000: callee_add(x0, x1) -> x0 + x1 + 7
    //   0x1000: orig caller
    //   0x12000: cloned caller (+68 KiB away)
    const uint64_t callee_va = reinterpret_cast<uint64_t>(arena.base) + 0x0000u;
    const uint64_t orig_va = reinterpret_cast<uint64_t>(arena.base) + 0x1000u;
    const uint64_t clone_va = reinterpret_cast<uint64_t>(arena.base) + 0x12000u;

    const uint32_t callee[] = {
        0x8B010000u,  // add x0, x0, x1
        0x91001C00u,  // add x0, x0, #7
        0xD65F03C0u,  // ret
    };
    arena.Write(0x0000u, callee, 3);

    auto enc_bl = [](uint64_t pc, uint64_t tgt) -> uint32_t {
        int64_t off = static_cast<int64_t>(tgt - pc) >> 2;
        return 0x94000000u | (static_cast<uint32_t>(off) & 0x03FFFFFFu);
    };

    // uint64_t caller(uint64_t a, uint64_t b, uint64_t (*cb)(uint64_t, uint64_t))
    //   0: pacibsp
    //   1: stp x20, x19, [sp, #-32]!
    //   2: stp x29, x30, [sp, #16]
    //   3: add x29, sp, #16
    //   4: mov x19, x2               ; save callback
    //   5: bl callee_va              ; direct BL -> x0 = a + b + 7
    //   6: mov x20, x0               ; save first result
    //   7: mov x1, #3
    //   8: movz x17, #0x4321         ; dead PAC discriminator for BLRAA -> MUST BE DCE'D!
    //   9: blraa x19, x17            ; rewritten to blr x19
    //  10: add x0, x0, x20
    //  11: ldp x29, x30, [sp, #16]
    //  12: ldp x20, x19, [sp], #32
    //  13: retab
    const uint32_t caller[] = {
        0xD503237Fu,                      // 0: pacibsp
        0xA9BE4FF4u,                      // 1: stp x20, x19, [sp, #-32]!
        0xA9017BFDu,                      // 2: stp x29, x30, [sp, #16]
        0x910043FDu,                      // 3: add x29, sp, #16
        0xAA0203F3u,                      // 4: mov x19, x2
        enc_bl(orig_va + 20, callee_va),  // 5: bl callee_va
        0xAA0003F4u,                      // 6: mov x20, x0
        0xD2800061u,                      // 7: mov x1, #3
        0xD2886431u,                      // 8: movz x17, #0x4321
        0xD73F0A71u,                      // 9: blraa x19, x17
        0x8B140000u,                      // 10: add x0, x0, x20
        0xA9417BFDu,                      // 11: ldp x29, x30, [sp, #16]
        0xA8C24FF4u,                      // 12: ldp x20, x19, [sp], #32
        0xD65F0FFFu,                      // 13: retab
    };

    struct a64opt_fn_in in = {};
    in.words = caller;
    in.nwords = sizeof(caller) / sizeof(caller[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = true;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.pac_nops_deleted, 1u);
    EXPECT_EQ(out.stats.pac_disc_deleted, 1u);
    EXPECT_EQ(out.stats.rewrite1_count, 2u);  // blraa -> blr, retab -> ret

    arena.Write(0x12000u, out.words, out.nwords);
    using Cb = uint64_t (*)(uint64_t, uint64_t);
    using CallerFn = uint64_t (*)(uint64_t, uint64_t, Cb);
    Cb cb = arena.As<Cb>(0x0000u);
    // First call: 10 + 20 + 7 = 37; second call: 37 + 3 + 7 = 47; sum = 84.
    EXPECT_EQ(arena.As<CallerFn>(0x12000u)(10, 20, cb), 84u);
    a64opt_fn_out_free(&out);

    // Out-of-range BL target (> +-128 MiB from clone_va) must reject cleanly with A64OPT_REJECT_RELOC.
    in.clone_va = orig_va + (140ull << 20);
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_RELOC);
}

TEST(A64OptFp16Loop, LiftsMultiBlockDiamond4hLoopLiveDifferential)
{
    // Multi-block natural loop (4 blocks: header -> then / else -> latch -> header; exit on count == 0):
    // void diamond4h(const _Float16 *a, const _Float16 *b, uint64_t n, _Float16 *out4)
    //   0: movi v0.8b, #0              (0x0F000400) ; preheader
    //   1: cbz x2, #10                 (EncCbz64(2, 10)) -> exit at 11
    //   2: ldr d1, [x0], #8            (0xFC408401) ; loop header (blk 2)
    //   3: ldr d2, [x1], #8            (0xFC408422)
    //   4: tbz w2, #0, #3              (0x36000062) ; if even -> else (idx 7)
    //   5: fadd v0.4h, v0.4h, v1.4h    (0x0E411400) ; then (blk 3)
    //   6: b #2                        (EncB(2))    -> latch (idx 8)
    //   7: fsub v0.4h, v0.4h, v2.4h    (0x0EC21400) ; else (blk 4)
    //   8: fmul v0.4h, v0.4h, v1.4h    (0x2E411C00) ; latch (blk 5)
    //   9: subs x2, x2, #1             (0xF1000442)
    //  10: b.ne -8                     (EncBCond(1, -8)) -> back to 2
    //  11: str d0, [x3]                (0xFD000060) ; exit
    //  12: ret                         (0xD65F03C0)
    const uint32_t fn[] = {
        0x0F000400u,      // 0: movi v0.2s, #0
        EncCbz64(2, 10),  // 1: cbz x2, #11
        0xFC408401u,      // 2: ldr d1, [x0], #8
        0xFC408422u,      // 3: ldr d2, [x1], #8
        0x36000062u,      // 4: tbz w2, #0, #7
        0x0E411400u,      // 5: fadd v0.4h, v0.4h, v1.4h
        EncB(2),          // 6: b #8
        0x0EC21400u,      // 7: fsub v0.4h, v0.4h, v2.4h
        0x2E411C00u,      // 8: fmul v0.4h, v0.4h, v1.4h
        0xF1000442u,      // 9: subs x2, x2, #1
        EncBCond(1, -8),  // 10: b.ne #2
        0xFD000060u,      // 11: str d0, [x3]
        0xD65F03C0u,      // 12: ret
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
    EXPECT_EQ(out.stats.fp16_multiblock_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 3u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    constexpr size_t kN = 12;
    alignas(16) _Float16 a[kN * 4];
    alignas(16) _Float16 b[kN * 4];
    for (size_t i = 0; i < kN * 4; i++) {
        a[i] = static_cast<_Float16>(0.75f + static_cast<float>(i % 5) * 0.125f);
        b[i] = static_cast<_Float16>(0.25f + static_cast<float>(i % 7) * 0.0625f);
    }
    alignas(16) _Float16 ref_out[4] = {};
    alignas(16) _Float16 opt_out[4] = {};
    using Fn = void (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    jit.As<Fn>(0)(a, b, kN, ref_out);
    jit.As<Fn>(4096)(a, b, kN, opt_out);
    for (int lane = 0; lane < 4; lane++) {
        EXPECT_NEAR(static_cast<float>(opt_out[lane]), static_cast<float>(ref_out[lane]), 0.01f) << "lane " << lane;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64OptFp16Loop, LiftsScalarHdMultiBlockLoopWithFcmpFmaddLiveDifferential)
{
    // Scalar-Hd multi-block loop using fadd/fsub/fmul/fmadd/fcmp/ldr h/str h:
    // _Float16 scalar_accum(const _Float16 *a, const _Float16 *b, uint64_t n, _Float16 *dst)
    //   0: fmov h0, wzr              (0x1EE703E0) ; acc = 0.0h
    //   1: ldr h1, [x0], #2          (0x7C402401) ; loop header
    //   2: ldr h2, [x1], #2          (0x7C402422)
    //   3: fcmp h1, #0.0             (0x1EE02028)
    //   4: b.lt #3                   (EncBCond(11, 3)) -> neg branch (idx 7)
    //   5: fmadd h0, h1, h2, h0      (0x1FC20020) ; acc += a[i] * b[i]
    //   6: b #3                      (EncB(3))    -> merge (idx 9)
    //   7: fsub h3, h1, h2           (0x1EE23823) ; diff = a[i] - b[i]
    //   8: fadd h0, h0, h3           (0x1EE32800) ; acc += diff
    //   9: str h0, [x3], #2          (0x7C002460) ; dst[i] = acc
    //  10: subs x2, x2, #1           (0xF1000442)
    //  11: b.ne -10                  (EncBCond(1, -10)) -> header (idx 1)
    //  12: ret                       (0xD65F03C0)
    const uint32_t fn[] = {
        0x1EE703E0u,       // 0: fmov h0, wzr
        0x7C402401u,       // 1: ldr h1, [x0], #2
        0x7C402422u,       // 2: ldr h2, [x1], #2
        0x1EE02028u,       // 3: fcmp h1, #0.0
        EncBCond(11, 3),   // 4: b.lt #7
        0x1FC20020u,       // 5: fmadd h0, h1, h2, h0
        EncB(3),           // 6: b #9
        0x1EE23823u,       // 7: fsub h3, h1, h2
        0x1EE32800u,       // 8: fadd h0, h0, h3
        0x7C002460u,       // 9: str h0, [x3], #2
        0xF1000442u,       // 10: subs x2, x2, #1
        EncBCond(1, -10),  // 11: b.ne #1
        0xD65F03C0u,       // 12: ret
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
    EXPECT_EQ(out.stats.fp16_scalar_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_multiblock_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_loop_ops_lifted, 4u);
    // Word 0 (fmov h0, wzr) outside the loop may be inlined; zero FP16 stubs inside loop.
    EXPECT_LE(out.stats.inlined_sites, 1u);

    jit.Write(0, fn, sizeof(fn) / sizeof(fn[0]));
    jit.Write(4096, out.words, out.nwords);

    constexpr size_t kN = 20;
    _Float16 a[kN], b[kN], ref_dst[kN] = {}, opt_dst[kN] = {};
    for (size_t i = 0; i < kN; i++) {
        a[i] = static_cast<_Float16>((static_cast<int>(i % 9) - 4) * 0.5f);
        b[i] = static_cast<_Float16>((static_cast<int>(i % 7) - 3) * 0.25f);
    }

    using ScalarFn = _Float16 (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    _Float16 ref_r = jit.As<ScalarFn>(0)(a, b, kN, ref_dst);
    _Float16 opt_r = jit.As<ScalarFn>(4096)(a, b, kN, opt_dst);
    EXPECT_NEAR(static_cast<float>(opt_r), static_cast<float>(ref_r), 0.02f);
    for (size_t i = 0; i < kN; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.02f) << "idx " << i;
    }
    a64opt_fn_out_free(&out);
}

TEST(A64OptInline, InlinesStraightAndEarlyReturnTinyLeafCalleesAndRejectsUnsafe)
{
    // Two tiny callees + one unsafe (modifies SP) callee in a lookup map.
    struct CalleeEntry {
        uint64_t va;
        std::vector<uint32_t> words;
    };

    const uint64_t orig_va = 0x100004000ull;
    const uint64_t clone_va = 0x100014000ull;
    const uint64_t c_straight_va = 0x100001000ull;
    const uint64_t c_early_va = 0x100002000ull;
    const uint64_t c_sp_va = 0x100003000ull;

    std::vector<CalleeEntry> table = {
        {c_straight_va,
         {
             0xD503237Fu,  // pacibsp
             0xF9400400u,  // ldr x0, [x0, #8]
             0x8B010000u,  // add x0, x0, x1
             0xD65F0FFFu,  // retab
         }},
        {c_early_va,
         {
             0xD503237Fu,     // pacibsp
             EncCbz64(0, 2),  // cbz x0, #3 (retab)
             0xF9400800u,     // ldr x0, [x0, #16]
             0xD65F0FFFu,     // retab
         }},
        {c_sp_va,
         {
             0xD10043FFu,  // sub sp, sp, #16 (modifies SP -> MUST NOT inline!)
             0x910043FFu,  // add sp, sp, #16
             0xD65F03C0u,  // ret
         }},
    };

    auto lookup = [](void *ctx, uint64_t va, uint32_t *max_w) -> const uint32_t * {
        auto *tab = static_cast<const std::vector<CalleeEntry> *>(ctx);
        for (const auto &e : *tab) {
            if (e.va == va) {
                *max_w = static_cast<uint32_t>(e.words.size());
                return e.words.data();
            }
        }
        return nullptr;
    };

    auto enc_bl = [](uint64_t pc, uint64_t tgt) -> uint32_t {
        int64_t off = static_cast<int64_t>(tgt - pc) >> 2;
        return 0x94000000u | (static_cast<uint32_t>(off) & 0x03FFFFFFu);
    };

    // uint64_t caller(const uint64_t *p, uint64_t delta, const uint64_t *q)
    //   0: pacibsp
    //   1: stp x20, x19, [sp, #-32]!
    //   2: stp x29, x30, [sp, #16]
    //   3: add x29, sp, #16
    //   4: mov x19, x2
    //   5: bl c_straight_va          ; x0 = p[1] + delta
    //   6: mov x20, x0
    //   7: mov x0, x19
    //   8: bl c_early_va             ; x0 = q ? q[2] : 0
    //   9: add x0, x0, x20
    //  10: ldp x29, x30, [sp, #16]
    //  11: ldp x20, x19, [sp], #32
    //  12: retab
    const uint32_t caller[] = {
        0xD503237Fu, 0xA9BE4FF4u, 0xA9017BFDu,
        0x910043FDu, 0xAA0203F3u, enc_bl(orig_va + 20, c_straight_va),
        0xAA0003F4u, 0xAA1303E0u, enc_bl(orig_va + 32, c_early_va),
        0x8B140000u, 0xA9417BFDu, 0xA8C24FF4u,
        0xD65F0FFFu,
    };

    struct a64opt_fn_in in = {};
    in.words = caller;
    in.nwords = sizeof(caller) / sizeof(caller[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = true;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;
    in.enable_tiny_inline = true;
    in.lookup_callee = lookup;
    in.lookup_ctx = &table;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.callees_inlined, 2u);
    for (uint32_t i = 0; i < out.nwords; i++) {
        EXPECT_NE(out.words[i] & 0xFC000000u, 0x94000000u) << "unexpected BL left at word " << i;
    }

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    using Fn = uint64_t (*)(const uint64_t *, uint64_t, const uint64_t *);
    uint64_t p[3] = {10, 100, 1000};
    uint64_t q[3] = {20, 200, 2000};
    EXPECT_EQ(jit.As<Fn>()(p, 5, q), 100u + 5u + 2000u);
    EXPECT_EQ(jit.As<Fn>()(p, 5, nullptr), 100u + 5u);
    a64opt_fn_out_free(&out);

    // Callee modifying SP must NOT be inlined.
    const uint32_t call_sp[] = {
        0xD503237Fu, 0xA9BF7BFDu, enc_bl(orig_va + 8, c_sp_va), 0xA8C17BFDu, 0xD65F0FFFu,
    };
    in.words = call_sp;
    in.nwords = sizeof(call_sp) / sizeof(call_sp[0]);
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    EXPECT_EQ(out.stats.callees_inlined, 0u);
    a64opt_fn_out_free(&out);

    // Caller that reads x30 after BL must NOT inline the callee (would lose x30 = return PC).
    const uint32_t call_x30_live[] = {
        0xD503237Fu, 0xA9BF7BFDu, enc_bl(orig_va + 8, c_straight_va),
        0xAA1E03E0u,  // mov x0, x30
        0xA8C17BFDu, 0xD65F0FFFu,
    };
    in.words = call_x30_live;
    in.nwords = sizeof(call_x30_live) / sizeof(call_x30_live[0]);
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    EXPECT_EQ(out.stats.callees_inlined, 0u);
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, TinyInlineUnlocksFp16LoopLifting)
{
    const uint64_t orig_va = 0x190010000ull;
    const uint64_t clone_va = 0x190020000ull;
    const uint64_t step_va = 0x19000F000ull;

    // Tiny leaf helper: add x0, x0, #2; ret
    const uint32_t step_callee[] = {
        0x91000800u,  // add x0, x0, #2
        0xD65F03C0u,  // ret
    };

    struct LookupCtx {
        uint64_t va;
        const uint32_t *words;
        uint32_t n;
    } lctx = {step_va, step_callee, 2};

    auto lookup = [](void *ctx, uint64_t va, uint32_t *max_w) -> const uint32_t * {
        const auto *c = static_cast<const LookupCtx *>(ctx);
        if (va != c->va)
            return nullptr;
        *max_w = c->n;
        return c->words;
    };
    auto enc_bl = [](uint64_t pc, uint64_t tgt) -> uint32_t {
        int64_t off = static_cast<int64_t>(tgt - pc) >> 2;
        return 0x94000000u | (static_cast<uint32_t>(off) & 0x03FFFFFFu);
    };

    // Scalar-Hd accumulation loop calling tiny leaf helper to advance pointer.
    //   0: stp x29, x30, [sp, #-16]!
    //   1: ldr h1, [x0]
    //   2: fadd h0, h0, h1
    //   3: bl step_va               ; x0 += 2 (inlined -> unlocks FP16 loop lifting!)
    //   4: subs x1, x1, #1
    //   5: b.ne #1
    //   6: ldp x29, x30, [sp], #16
    //   7: ret
    const uint32_t fn[] = {
        0xA9BF7BFDu, 0x7D400001u,     0x1EE12800u, enc_bl(orig_va + 12, step_va),
        0xF1000421u, EncBCond(1, -4), 0xA8C17BFDu, 0xD65F03C0u,
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = true;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;
    in.enable_tiny_inline = true;
    in.lookup_callee = lookup;
    in.lookup_ctx = &lctx;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.callees_inlined, 1u);
    EXPECT_EQ(out.stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(out.stats.fp16_scalar_loops_lifted, 1u);
    EXPECT_EQ(out.stats.inlined_sites, 0u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    alignas(16) _Float16 data[4] = {1.5f16, 2.25f16, -0.75f16, 4.0f16};
    using SumInitFn = _Float16 (*)(_Float16, const _Float16 *, uint64_t);
    EXPECT_NEAR(static_cast<float>(jit.As<SumInitFn>()(0.5f16, data, 4)), 7.5f, 0.01f);
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, RejectsFallthroughOffEndOnTrailingCondBranch)
{
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xF1000400u,  // subs x0, x0, #1
        EncBCond(1, -1),
    };
    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x190010000ull;
    in.clone_va = 0x190020000ull;
    in.allow_calls = true;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_UNSAFE);
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, AllowLayoutOnlyClonesPureArm64Function)
{
    const uint32_t fn[] = {
        0x91000400u,  // add x0, x0, #1
        0xD65F03C0u,  // ret
    };
    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x190010000ull;
    in.clone_va = 0x190020000ull;

    struct a64opt_fn_out out = {};
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_NO_BENEFIT);

    in.allow_layout_only = true;
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.nwords, 2u);
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, PreservesOutlinedReturnRegistersAcrossPacAndDce)
{
    // Exact LLVM MachineOutliner sequence (AppleMediaServices async function pointer resolver):
    //   mov   x16, x8
    //   mov   x17, #0x720f             ; overwritten by ldrsw x17 -> dead discriminator, deleted
    //   autda x16, x17                 ; 6-word dead PAC check -> deleted
    //   mov   x17, x16
    //   xpacd x17
    //   cmp   x16, x17
    //   b.eq  +8
    //   brk   #0xc472
    //   ldrsw x17, [x16, #0]!
    //   add   x16, x16, x17            ; live outlined return value in x16 -> MUST survive
    //   mov   x17, #0x720f             ; live across plain RET -> MUST survive
    //   pacia x16, x17                 ; PAC NOP -> deleted
    //   ret
    const uint32_t fn[] = {
        0xAA0803F0u,  // mov x16, x8
        0xD28E41F1u,  // mov x17, #0x720f
        0xDAC11A30u,  // autda x16, x17
        0xAA1003F1u,  // mov x17, x16
        0xDAC147F1u,  // xpacd x17
        0xEB11021Fu,  // cmp x16, x17
        0x54000040u,  // b.eq +8
        0xD4388E40u,  // brk #0xc472
        0xB8800E11u,  // ldrsw x17, [x16, #0]!
        0x8B110210u,  // add x16, x16, x17
        0xD28E41F1u,  // mov x17, #0x720f
        0xDAC10230u,  // pacia x16, x17
        0xD65F03C0u,  // ret
    };

    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x18c829d70ull;
    in.clone_va = 0x18ffe5000ull;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.dead_checks_deleted, 1u);
    EXPECT_EQ(out.stats.pac_nops_deleted, 1u);
    EXPECT_EQ(out.stats.pac_disc_deleted, 1u);

    bool has_add_x16 = false;
    for (uint32_t i = 0; i < out.nwords; i++) {
        if (out.words[i] == 0x8B110210u) {
            has_add_x16 = true;
        }
    }
    EXPECT_TRUE(has_add_x16);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0x1000u, out.words, out.nwords);

    const uint64_t wrap_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t opt_va = wrap_va + 0x1000u;
    const int64_t bl_off = static_cast<int64_t>(opt_va - (wrap_va + 8u)) >> 2;
    const uint32_t wrapper[] = {
        0xA9BF7BFDu,                                                 // stp x29, x30, [sp, #-16]!
        0xAA0003E8u,                                                 // mov x8, x0
        0x94000000u | (static_cast<uint32_t>(bl_off) & 0x3FFFFFFu),  // bl opt_va
        0xAA1003E0u,                                                 // mov x0, x16
        0xA8C17BFDu,                                                 // ldp x29, x30, [sp], #16
        0xD65F03C0u,                                                 // ret
    };
    jit.Write(0, wrapper, sizeof(wrapper) / sizeof(wrapper[0]));

    int32_t rel_slot = -0x1c5edc;
    using WrapFn = uint64_t (*)(const int32_t *);
    const uint64_t expected = static_cast<uint64_t>(reinterpret_cast<intptr_t>(&rel_slot) + rel_slot);
    EXPECT_EQ(jit.As<WrapFn>(0)(&rel_slot), expected);
    a64opt_fn_out_free(&out);
}

TEST(A64Opt, PreservesNonAapcsRegistersAcrossInlineLse)
{
    auto verify_preserved = [](const uint32_t *fn_words, uint32_t nwords, bool check_x16_x17) {
        struct a64opt_fn_in in = {};
        in.words = fn_words;
        in.nwords = nwords;
        in.orig_va = 0x190010000ull;
        in.clone_va = 0x190020000ull;
        in.enable_fp16_loop = true;
        in.enable_cold_split = true;

        struct a64opt_fn_out out = {};
        ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
        AssertStrictlyArmv80(out);
        EXPECT_EQ(out.stats.inlined_sites, 1u);

        JitCode jit(16384);
        ASSERT_NE(jit.base, nullptr);
        jit.Write(0x1000u, out.words, out.nwords);

        // Wrapper(uint64_t *ptr, uint64_t delta, uint64_t out_regs[9]):
        // loads distinct sentinels into x9..x17, calls optimized fn(x0=ptr, x1=delta),
        // and stores x9..x17 into out_regs[0..8].
        const uint64_t wrap_va = reinterpret_cast<uint64_t>(jit.base);
        const uint64_t opt_va = wrap_va + 0x1000u;
        std::vector<uint32_t> wrap = {
            0xA9BE4FF4u,  // stp x20, x19, [sp, #-32]!
            0xA9017BFDu,  // stp x29, x30, [sp, #16]
            0xAA0203F3u,  // mov x19, x2 (out_regs)
        };
        for (uint32_t r = 9; r <= 17; r++) {
            wrap.push_back(0xD2800000u | (((0x100u + r) & 0xFFFFu) << 5) | r);  // movz xR, #(0x100 + r)
        }
        const uint64_t bl_pc = wrap_va + 4ull * wrap.size();
        const int64_t bl_off = static_cast<int64_t>(opt_va - bl_pc) >> 2;
        wrap.push_back(0x94000000u | (static_cast<uint32_t>(bl_off) & 0x3FFFFFFu));
        for (uint32_t r = 9; r <= 17; r++) {
            uint32_t imm = (r - 9u);
            wrap.push_back(0xF9000260u | (imm << 10) | r);  // str xR, [x19, #8*(r-9)]
        }
        wrap.push_back(0xA9417BFDu);  // ldp x29, x30, [sp, #16]
        wrap.push_back(0xA8C24FF4u);  // ldp x20, x19, [sp], #32
        wrap.push_back(0xD65F03C0u);  // ret
        jit.Write(0, wrap.data(), wrap.size());

        uint64_t val = 41;
        uint64_t saved[9] = {};
        using WrapFn = uint64_t (*)(uint64_t *, uint64_t, uint64_t *);
        EXPECT_EQ(jit.As<WrapFn>(0)(&val, 1, saved), 41u);
        EXPECT_EQ(val, 42u);
        for (uint32_t r = 9; r <= 15; r++) {
            EXPECT_EQ(saved[r - 9], 0x100u + r) << "clobbered x" << r;
        }
        if (check_x16_x17) {
            EXPECT_EQ(saved[16 - 9], 0x110u) << "clobbered x16";
            EXPECT_EQ(saved[17 - 9], 0x111u) << "clobbered x17";
        }
        a64opt_fn_out_free(&out);
    };

    // preserve_most with PAC-LR: x9..x15 must be preserved across inline LSE.
    const uint32_t preserve_most_fn[] = {
        0xD503237Fu,  // pacibsp
        0xF8E10000u,  // ldaddal x1, x0, [x0]
        0xD65F0FFFu,  // retab
    };
    verify_preserved(preserve_most_fn, 3, false);

    // Outlined plain-RET function: x9..x17 must all be preserved across inline LSE.
    const uint32_t outlined_fn[] = {
        0xF8E10000u,  // ldaddal x1, x0, [x0]
        0xD65F03C0u,  // ret
    };
    verify_preserved(outlined_fn, 2, true);
}

TEST(A64Opt, KeepsPacgaOperandsAndExpandsInline)
{
    // Mirrors libobjc's namedClassTableHash: chains PACGA across two 64-bit chunks and returns top 32 bits.
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xD2800008u,  // mov x8, #0
        0x9AC03108u,  // pacga x8, x8, x0
        0x9AC13108u,  // pacga x8, x8, x1
        0xD360FD00u,  // lsr x0, x8, #32
        0xD65F0FFFu,  // retab
    };
    struct a64opt_fn_in in = {};
    in.words = fn;
    in.nwords = sizeof(fn) / sizeof(fn[0]);
    in.orig_va = 0x18040e528ull;
    in.clone_va = 0x187fe8000ull;

    struct a64opt_fn_out out = {};
    ASSERT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_OK);
    AssertStrictlyArmv80(out);
    EXPECT_EQ(out.stats.pac_disc_deleted, 0u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, out.words, out.nwords);
    using HashFn = uint64_t (*)(uint64_t, uint64_t);
    const uint64_t c0 = 0x676E69727453534Eull;  // "NSString"
    const uint64_t c1 = 0x0000007765695649ull;  // "IView\0\0\0"
    const uint64_t expected = a64x_eval_pacga(a64x_eval_pacga(0, c0), c1) >> 32;
    EXPECT_NE(expected, 0u);
    EXPECT_EQ(jit.As<HashFn>(0)(c0, c1), expected);
    EXPECT_NE(jit.As<HashFn>(0)(c0, c1), jit.As<HashFn>(0)(c1, c0));
    a64opt_fn_out_free(&out);
}
#endif

}  // namespace
