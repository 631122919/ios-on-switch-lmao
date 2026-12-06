// SPDX-License-Identifier: MIT
#include "switch_amx_neon.h"

#include "switch_amx_abi.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {

inline float applyEpilogue(float acc, float alpha, float beta, float oldC, float biasVal, uint32_t flags)
{
    float v = alpha * acc;
    if (beta != 0.0f)
        v = std::fma(beta, oldC, v);
    if ((flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u)
        v += biasVal;
    if ((flags & SWITCH_AMX_GEMM_RELU) != 0u && v < 0.0f)
        v = 0.0f;
    return v;
}

inline void sgemmBlock4x4(uint32_t K, const float *a0, const float *a1, const float *a2, const float *a3,
                          const float *bBase, uint32_t ldb, float out[4][4])
{
#if defined(__aarch64__)
    float32x4_t c0 = vdupq_n_f32(0.0f);
    float32x4_t c1 = vdupq_n_f32(0.0f);
    float32x4_t c2 = vdupq_n_f32(0.0f);
    float32x4_t c3 = vdupq_n_f32(0.0f);
    for (uint32_t k = 0; k < K; ++k) {
        const float32x4_t bv = vld1q_f32(bBase + static_cast<size_t>(k) * ldb);
        c0 = vfmaq_n_f32(c0, bv, a0[k]);
        c1 = vfmaq_n_f32(c1, bv, a1[k]);
        c2 = vfmaq_n_f32(c2, bv, a2[k]);
        c3 = vfmaq_n_f32(c3, bv, a3[k]);
    }
    vst1q_f32(out[0], c0);
    vst1q_f32(out[1], c1);
    vst1q_f32(out[2], c2);
    vst1q_f32(out[3], c3);
#else
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r][c] = 0.0f;
    for (uint32_t k = 0; k < K; ++k) {
        const float *br = bBase + static_cast<size_t>(k) * ldb;
        for (int c = 0; c < 4; ++c) {
            out[0][c] += a0[k] * br[c];
            out[1][c] += a1[k] * br[c];
            out[2][c] += a2[k] * br[c];
            out[3][c] += a3[k] * br[c];
        }
    }
#endif
}

inline void unpackRgba(uint32_t px, float out[4])
{
    out[0] = static_cast<float>(px & 0xFFu);
    out[1] = static_cast<float>((px >> 8u) & 0xFFu);
    out[2] = static_cast<float>((px >> 16u) & 0xFFu);
    out[3] = static_cast<float>((px >> 24u) & 0xFFu);
}

inline uint32_t packRgba(const float v[4])
{
    uint32_t out = 0;
    for (int c = 0; c < 4; ++c) {
        float clamped = std::floor(v[c] + 0.5f);
        if (clamped < 0.0f)
            clamped = 0.0f;
        else if (clamped > 255.0f)
            clamped = 255.0f;
        out |= (static_cast<uint32_t>(clamped) & 0xFFu) << (c * 8);
    }
    return out;
}

}  // namespace

float switch_amx_f16_to_f32(uint16_t h)
{
#if defined(__aarch64__)
    // FCVTL is mandatory ARMv8.0 (not ARMv8.2 FP16 arithmetic).
    const float16x4_t hv = vreinterpret_f16_u16(vdup_n_u16(h));
    return vgetq_lane_f32(vcvt_f32_f16(hv), 0);
#else
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
#endif
}

uint16_t switch_amx_f32_to_f16(float f)
{
#if defined(__aarch64__)
    const float32x4_t fv = vdupq_n_f32(f);
    return vget_lane_u16(vreinterpret_u16_f16(vcvt_f16_f32(fv)), 0);
#else
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0)
            return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13));
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10)
            return static_cast<uint16_t>(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((mant + 0x00001000u) >> 13));
    }
    const uint32_t rounded = mant + 0x00001000u;
    if (rounded & 0x00800000u)
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp + 1) << 10));
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (rounded >> 13));
#endif
}

void switch_amx_neon_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                           const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                           uint32_t flags)
{
    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;

    if (!transA && !transB) {
        uint32_t i = 0;
        for (; i + 4 <= M; i += 4) {
            const float *a0 = A + static_cast<size_t>(i + 0) * lda;
            const float *a1 = A + static_cast<size_t>(i + 1) * lda;
            const float *a2 = A + static_cast<size_t>(i + 2) * lda;
            const float *a3 = A + static_cast<size_t>(i + 3) * lda;
            uint32_t j = 0;
            for (; j + 4 <= N; j += 4) {
                float blk[4][4];
                sgemmBlock4x4(K, a0, a1, a2, a3, B + j, ldb, blk);
                for (uint32_t r = 0; r < 4; ++r) {
                    float *cr = C + static_cast<size_t>(i + r) * ldc + j;
                    for (uint32_t c = 0; c < 4; ++c) {
                        const float bVal = bias ? bias[j + c] : 0.0f;
                        const float oldC = (beta != 0.0f) ? cr[c] : 0.0f;
                        cr[c] = applyEpilogue(blk[r][c], alpha, beta, oldC, bVal, flags);
                    }
                }
            }
            for (; j < N; ++j) {
                for (uint32_t r = 0; r < 4; ++r) {
                    const float *ar = A + static_cast<size_t>(i + r) * lda;
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < K; ++k)
                        acc = std::fma(ar[k], B[static_cast<size_t>(k) * ldb + j], acc);
                    float &dst = C[static_cast<size_t>(i + r) * ldc + j];
                    dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
                }
            }
        }
        for (; i < M; ++i) {
            const float *ar = A + static_cast<size_t>(i) * lda;
            for (uint32_t j = 0; j < N; ++j) {
                float acc = 0.0f;
                for (uint32_t k = 0; k < K; ++k)
                    acc = std::fma(ar[k], B[static_cast<size_t>(k) * ldb + j], acc);
                float &dst = C[static_cast<size_t>(i) * ldc + j];
                dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
            }
        }
        return;
    }

    if (!transA && transB) {
        // Common BNNS fully-connected layout: B is stored transposed (N x K), so inner dot products are contiguous.
        for (uint32_t i = 0; i < M; ++i) {
            const float *ar = A + static_cast<size_t>(i) * lda;
            for (uint32_t j = 0; j < N; ++j) {
                const float *br = B + static_cast<size_t>(j) * ldb;
                uint32_t k = 0;
#if defined(__aarch64__)
                float32x4_t accv = vdupq_n_f32(0.0f);
                for (; k + 4 <= K; k += 4)
                    accv = vfmaq_f32(accv, vld1q_f32(ar + k), vld1q_f32(br + k));
                float acc = vaddvq_f32(accv);
#else
                float acc = 0.0f;
#endif
                for (; k < K; ++k)
                    acc = std::fma(ar[k], br[k], acc);
                float &dst = C[static_cast<size_t>(i) * ldc + j];
                dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
            }
        }
        return;
    }

    for (uint32_t i = 0; i < M; ++i) {
        for (uint32_t j = 0; j < N; ++j) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < K; ++k) {
                const float av = transA ? A[static_cast<size_t>(k) * lda + i] : A[static_cast<size_t>(i) * lda + k];
                const float bv = transB ? B[static_cast<size_t>(j) * ldb + k] : B[static_cast<size_t>(k) * ldb + j];
                acc = std::fma(av, bv, acc);
            }
            float &dst = C[static_cast<size_t>(i) * ldc + j];
            dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
        }
    }
}

void switch_amx_neon_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                           const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc, const uint16_t *bias,
                           uint32_t flags)
{
    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;

    std::vector<float> aBuf(static_cast<size_t>(M) * K);
    std::vector<float> bBuf(static_cast<size_t>(K) * N);
    std::vector<float> cBuf(static_cast<size_t>(M) * N);
    std::vector<float> biasBuf;

    for (uint32_t i = 0; i < M; ++i)
        for (uint32_t k = 0; k < K; ++k)
            aBuf[static_cast<size_t>(i) * K + k] = switch_amx_f16_to_f32(transA ? A[static_cast<size_t>(k) * lda + i]
                                                                                : A[static_cast<size_t>(i) * lda + k]);

    for (uint32_t k = 0; k < K; ++k)
        for (uint32_t j = 0; j < N; ++j)
            bBuf[static_cast<size_t>(k) * N + j] = switch_amx_f16_to_f32(transB ? B[static_cast<size_t>(j) * ldb + k]
                                                                                : B[static_cast<size_t>(k) * ldb + j]);

    if (beta != 0.0f) {
        for (uint32_t i = 0; i < M; ++i)
            for (uint32_t j = 0; j < N; ++j)
                cBuf[static_cast<size_t>(i) * N + j] = switch_amx_f16_to_f32(C[static_cast<size_t>(i) * ldc + j]);
    }

    const float *biasPtr = nullptr;
    if ((flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u && bias != nullptr) {
        biasBuf.resize(N);
        for (uint32_t j = 0; j < N; ++j)
            biasBuf[j] = switch_amx_f16_to_f32(bias[j]);
        biasPtr = biasBuf.data();
    }

    const uint32_t packedFlags = flags & ~(SWITCH_AMX_GEMM_TRANS_A | SWITCH_AMX_GEMM_TRANS_B);
    switch_amx_neon_sgemm(M, N, K, alpha, aBuf.data(), K, bBuf.data(), N, beta, cBuf.data(), N, biasPtr, packedFlags);

    for (uint32_t i = 0; i < M; ++i)
        for (uint32_t j = 0; j < N; ++j)
            C[static_cast<size_t>(i) * ldc + j] = switch_amx_f32_to_f16(cBuf[static_cast<size_t>(i) * N + j]);
}

void switch_amx_neon_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                  const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                  const float *bias, uint32_t flags)
{
    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;

    std::vector<float> aBuf(static_cast<size_t>(M) * K);
    std::vector<float> bBuf(static_cast<size_t>(K) * N);

    for (uint32_t i = 0; i < M; ++i)
        for (uint32_t k = 0; k < K; ++k)
            aBuf[static_cast<size_t>(i) * K + k] = switch_amx_f16_to_f32(transA ? A[static_cast<size_t>(k) * lda + i]
                                                                                : A[static_cast<size_t>(i) * lda + k]);

    for (uint32_t k = 0; k < K; ++k)
        for (uint32_t j = 0; j < N; ++j)
            bBuf[static_cast<size_t>(k) * N + j] = switch_amx_f16_to_f32(transB ? B[static_cast<size_t>(j) * ldb + k]
                                                                                : B[static_cast<size_t>(k) * ldb + j]);

    const uint32_t packedFlags = flags & ~(SWITCH_AMX_GEMM_TRANS_A | SWITCH_AMX_GEMM_TRANS_B);
    switch_amx_neon_sgemm(M, N, K, alpha, aBuf.data(), K, bBuf.data(), N, beta, C, ldc, bias, packedFlags);
}

bool switch_amx_cpu_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                  uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                  uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                  uint32_t flags, uint32_t bg_pixel)
{
    if (!src || !dst || !src_w || !src_h || !dst_w || !dst_h || (kw & 1u) == 0u || (kh & 1u) == 0u)
        return false;

    const int rx = static_cast<int>(kw >> 1u);
    const int ry = static_cast<int>(kh >> 1u);
    const int y_min = std::max(0, static_cast<int>(off_y) - ry);
    const int y_max = std::min(static_cast<int>(src_h) - 1, static_cast<int>(off_y) + static_cast<int>(dst_h) - 1 + ry);
    if (y_max < y_min)
        return false;
    const uint32_t inter_h = static_cast<uint32_t>(y_max - y_min + 1);
    const size_t inter_elems = static_cast<size_t>(inter_h) * dst_w;
    if (inter_elems > (128ull << 20) / (4u * sizeof(float)))
        return false;

    std::vector<float> inter(inter_elems * 4u);
    float bg[4];
    unpackRgba(bg_pixel, bg);

    for (uint32_t iy = 0; iy < inter_h; ++iy) {
        const uint32_t sy = static_cast<uint32_t>(y_min) + iy;
        const uint32_t *srow = src + static_cast<size_t>(sy) * src_stride;
        float *irow = inter.data() + static_cast<size_t>(iy) * dst_w * 4u;
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const int cx = static_cast<int>(dx + off_x);
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int kx = -rx; kx <= rx; ++kx) {
                const int sx = cx + kx;
                float px[4];
                if (sx >= 0 && sx < static_cast<int>(src_w)) {
                    unpackRgba(srow[sx], px);
                } else if (edge_mode == SWITCH_AMX_EDGE_EXTEND) {
                    const int clamped = std::clamp(sx, 0, static_cast<int>(src_w) - 1);
                    unpackRgba(srow[clamped], px);
                } else if (edge_mode == SWITCH_AMX_EDGE_BG_FILL) {
                    std::memcpy(px, bg, sizeof(px));
                } else {
                    continue;
                }
                const float w = (mode == 0u) ? 1.0f : static_cast<float>((rx + 1) - std::abs(kx));
                for (int c = 0; c < 4; ++c)
                    sum[c] += px[c] * w;
                wsum += w;
            }
            const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
            for (int c = 0; c < 4; ++c)
                irow[dx * 4u + c] = sum[c] * inv;
        }
    }

    const bool leaveAlpha = (flags & SWITCH_VIMAGE_LEAVE_ALPHA) != 0u;
    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const int cy = static_cast<int>(dy + off_y);
        uint32_t *drow = dst + static_cast<size_t>(dy) * dst_stride;
        const uint32_t *srow = src + static_cast<size_t>(dy + off_y) * src_stride;
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int ky = -ry; ky <= ry; ++ky) {
                const int sy = cy + ky;
                const float *vp = nullptr;
                if (sy >= 0 && sy < static_cast<int>(src_h)) {
                    vp = inter.data() + (static_cast<size_t>(sy - y_min) * dst_w + dx) * 4u;
                } else if (edge_mode == SWITCH_AMX_EDGE_EXTEND) {
                    const int clamped = std::clamp(sy, 0, static_cast<int>(src_h) - 1);
                    vp = inter.data() + (static_cast<size_t>(clamped - y_min) * dst_w + dx) * 4u;
                } else if (edge_mode == SWITCH_AMX_EDGE_BG_FILL) {
                    vp = bg;
                } else {
                    continue;
                }
                const float w = (mode == 0u) ? 1.0f : static_cast<float>((ry + 1) - std::abs(ky));
                for (int c = 0; c < 4; ++c)
                    sum[c] += vp[c] * w;
                wsum += w;
            }
            const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
            float res[4] = {sum[0] * inv, sum[1] * inv, sum[2] * inv, sum[3] * inv};
            uint32_t out_px = packRgba(res);
            if (leaveAlpha) {
                const uint32_t orig = srow[dx + off_x];
                out_px = (out_px & 0xFFFFFF00u) | (orig & 0x000000FFu);
            }
            drow[dx] = out_px;
        }
    }
    return true;
}
