#include "cg_rgbaf16_ops.h"

__attribute__((visibility("hidden"))) extern void dsc_cg_constmask_slow(const cg_blt_op_t *op, uint32_t mode);
__attribute__((visibility("hidden"))) extern void dsc_cg_pixelmask_slow(const cg_blt_depth_t *depth,
                                                                        const cg_blt_op_t *op, uint32_t mode);
__attribute__((visibility("hidden"))) extern int dsc_cg_mark_inner_slow(const cg_blt_depth_t *const *depth_ptr,
                                                                        const cg_blt_op_t *op);

static inline void cg_constmask_normal_row(uint16_t *dst, const uint8_t *mask, int32_t width, float32x4_t src_v,
                                           uint64_t src_u64, float src_a)
{
    int32_t x = 0;
    const float32x4_t inv255_v = vdupq_n_f32(CG_INV_255);
    const float32x4_t ones_v = vdupq_n_f32(1.0f);
    const float32x4_t zero_v = vdupq_n_f32(0.0f);
    const int src_opaque = (src_a >= 1.0f);
    const int src_empty = !(src_a > 0.0f);

    if (src_empty)
        return;

    for (; x + 4 <= width; x += 4) {
        uint32_t m4;
        __builtin_memcpy(&m4, mask + x, sizeof(m4));
        if (m4 == 0u)
            continue;
        if (m4 == 0xFFFFFFFFu) {
            if (src_opaque) {
                uint64x2_t pair = vdupq_n_u64(src_u64);
                vst1q_u64((uint64_t *)(dst + x * 4), pair);
                vst1q_u64((uint64_t *)(dst + (x + 2) * 4), pair);
            } else {
                float inv_sa = 1.0f - src_a;
                uint16x8_t d01 = vld1q_u16(dst + x * 4);
                uint16x8_t d23 = vld1q_u16(dst + (x + 2) * 4);
                float32x4_t f0 = vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01))), inv_sa);
                float32x4_t f1 = vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01))), inv_sa);
                float32x4_t f2 = vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d23))), inv_sa);
                float32x4_t f3 = vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d23))), inv_sa);
                vst1q_u16(dst + x * 4,
                          vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)), vreinterpret_u16_f16(vcvt_f16_f32(f1))));
                vst1q_u16(dst + (x + 2) * 4,
                          vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f2)), vreinterpret_u16_f16(vcvt_f16_f32(f3))));
            }
            continue;
        }
        uint8x8_t mb = vreinterpret_u8_u32(vdup_n_u32(m4));
        uint32x4_t mu = vmovl_u16(vget_low_u16(vmovl_u8(mb)));
        float32x4_t mf = vmulq_f32(vcvtq_f32_u32(mu), inv255_v);
        float32x4_t saf = vminnmq_f32(vmaxnmq_f32(vmulq_n_f32(mf, src_a), zero_v), ones_v);
        float32x4_t invf = vsubq_f32(ones_v, saf);
        uint16x8_t d01 = vld1q_u16(dst + x * 4);
        uint16x8_t d23 = vld1q_u16(dst + (x + 2) * 4);
        float32x4_t f0 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 0),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01))), invf, 0);
        float32x4_t f1 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 1),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01))), invf, 1);
        float32x4_t f2 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 2),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d23))), invf, 2);
        float32x4_t f3 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 3),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d23))), invf, 3);
        vst1q_u16(dst + x * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)), vreinterpret_u16_f16(vcvt_f16_f32(f1))));
        vst1q_u16(dst + (x + 2) * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f2)), vreinterpret_u16_f16(vcvt_f16_f32(f3))));
    }
    for (; x < width; x++) {
        uint8_t m = mask[x];
        if (m == 0)
            continue;
        if (m == 255 && src_opaque) {
            __builtin_memcpy(dst + x * 4, &src_u64, sizeof(src_u64));
        } else {
            float mf = (float)m * CG_INV_255;
            float32x4_t sm = vmulq_n_f32(src_v, mf);
            float sa = vgetq_lane_f32(sm, 3);
            if (sa > 0.0f) {
                float sa_c = (sa > 1.0f) ? 1.0f : sa;
                store_rgba16f(dst + x * 4, vfmaq_n_f32(sm, load_rgba16f(dst + x * 4), 1.0f - sa_c));
            }
        }
    }
}

static inline void cg_constmask_copy_row(uint16_t *dst, const uint8_t *mask, int32_t width, float32x4_t src_v,
                                         uint64_t src_u64)
{
    int32_t x = 0;
    const float32x4_t inv255_v = vdupq_n_f32(CG_INV_255);
    const float32x4_t ones_v = vdupq_n_f32(1.0f);

    for (; x + 4 <= width; x += 4) {
        uint32_t m4;
        __builtin_memcpy(&m4, mask + x, sizeof(m4));
        if (m4 == 0u)
            continue;
        if (m4 == 0xFFFFFFFFu) {
            uint64x2_t pair = vdupq_n_u64(src_u64);
            vst1q_u64((uint64_t *)(dst + x * 4), pair);
            vst1q_u64((uint64_t *)(dst + (x + 2) * 4), pair);
            continue;
        }
        uint8x8_t mb = vreinterpret_u8_u32(vdup_n_u32(m4));
        uint32x4_t mu = vmovl_u16(vget_low_u16(vmovl_u8(mb)));
        float32x4_t mf = vmulq_f32(vcvtq_f32_u32(mu), inv255_v);
        float32x4_t invf = vsubq_f32(ones_v, mf);
        uint16x8_t d01 = vld1q_u16(dst + x * 4);
        uint16x8_t d23 = vld1q_u16(dst + (x + 2) * 4);
        float32x4_t f0 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 0),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01))), invf, 0);
        float32x4_t f1 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 1),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01))), invf, 1);
        float32x4_t f2 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 2),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d23))), invf, 2);
        float32x4_t f3 = vfmaq_laneq_f32(vmulq_laneq_f32(src_v, mf, 3),
                                         vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d23))), invf, 3);
        vst1q_u16(dst + x * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)), vreinterpret_u16_f16(vcvt_f16_f32(f1))));
        vst1q_u16(dst + (x + 2) * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f2)), vreinterpret_u16_f16(vcvt_f16_f32(f3))));
    }
    for (; x < width; x++) {
        uint8_t m = mask[x];
        if (m == 0)
            continue;
        if (m == 255) {
            __builtin_memcpy(dst + x * 4, &src_u64, sizeof(src_u64));
        } else {
            float mf = (float)m * CG_INV_255;
            store_rgba16f(dst + x * 4, vfmaq_n_f32(vmulq_n_f32(src_v, mf), load_rgba16f(dst + x * 4), 1.0f - mf));
        }
    }
}

static void cg_constmask_fast(const cg_blt_op_t *op, uint32_t mode)
{
    int32_t w = op->width;
    int32_t h = op->height;
    if (w <= 0 || h <= 0)
        return;
    int64_t dst_stride = (int64_t)(op->dst_rb >> 3);
    uint16_t *dst_row = op->dst_base + ((int64_t)op->dst_y * dst_stride + (int64_t)op->dst_x) * 4;
    const uint8_t *mask_row = op->mask + (int64_t)op->mask_y * (int64_t)op->mask_rb + (int64_t)op->mask_x;
    float32x4_t src_v = load_rgba16f(op->src);
    uint64_t src_u64;
    __builtin_memcpy(&src_u64, op->src, sizeof(src_u64));
    float src_a = vgetq_lane_f32(src_v, 3);
    int has_dst_alpha = (op->dst_alpha != 0);

    for (int32_t y = 0; y < h; y++) {
        if (mode == 2) {
            cg_constmask_normal_row(dst_row, mask_row, w, src_v, src_u64, src_a);
        } else if (mode == 1) {
            cg_constmask_copy_row(dst_row, mask_row, w, src_v, src_u64);
        } else {
            for (int32_t x = 0; x < w; x++) {
                uint8_t m = mask_row[x];
                if (m == 0)
                    continue;
                if (m == 255) {
                    float32x4_t d = (mode == 0) ? vdupq_n_f32(0.0f) : load_rgba16f(dst_row + x * 4);
                    store_rgba16f(dst_row + x * 4, cg_blend_unmasked_f32(src_v, d, mode, has_dst_alpha));
                } else {
                    float mf = (float)m * CG_INV_255;
                    float32x4_t d = load_rgba16f(dst_row + x * 4);
                    store_rgba16f(dst_row + x * 4, cg_blend_masked_f32(src_v, d, mf, mode, has_dst_alpha));
                }
            }
        }
        dst_row += dst_stride * 4;
        mask_row += op->mask_rb;
    }
}

__attribute__((visibility("default"))) void switch_cg_rgba_f16_constmask(const cg_blt_op_t *op, uint32_t mode)
{
    if (!op->mask || mode > 12u || op->dst_rb < 0 || op->mask_rb < 0) {
        __attribute__((musttail)) return dsc_cg_constmask_slow(op, mode);
    }
    cg_constmask_fast(op, mode);
}

static inline void cg_pixelmask_normal_row(uint16_t *dst, const uint16_t *src, const uint8_t *mask, int32_t width)
{
    int32_t x = 0;
    const float32x4_t inv255_v = vdupq_n_f32(CG_INV_255);
    const float32x4_t ones_v = vdupq_n_f32(1.0f);
    const float32x4_t zero_v = vdupq_n_f32(0.0f);

    for (; x + 4 <= width; x += 4) {
        uint32_t m4;
        __builtin_memcpy(&m4, mask + x, sizeof(m4));
        if (m4 == 0u)
            continue;
        uint16x8_t s01 = vld1q_u16(src + x * 4);
        uint16x8_t s23 = vld1q_u16(src + (x + 2) * 4);
        uint16x8_t d01 = vld1q_u16(dst + x * 4);
        uint16x8_t d23 = vld1q_u16(dst + (x + 2) * 4);
        float32x4_t sf0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(s01)));
        float32x4_t sf1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(s01)));
        float32x4_t sf2 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(s23)));
        float32x4_t sf3 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(s23)));
        float32x4_t df0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01)));
        float32x4_t df1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01)));
        float32x4_t df2 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d23)));
        float32x4_t df3 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d23)));
        if (m4 != 0xFFFFFFFFu) {
            uint8x8_t mb = vreinterpret_u8_u32(vdup_n_u32(m4));
            float32x4_t mf = vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(mb)))), inv255_v);
            sf0 = vmulq_laneq_f32(sf0, mf, 0);
            sf1 = vmulq_laneq_f32(sf1, mf, 1);
            sf2 = vmulq_laneq_f32(sf2, mf, 2);
            sf3 = vmulq_laneq_f32(sf3, mf, 3);
        }
        float32x4_t sa0 = vdupq_laneq_f32(sf0, 3);
        float32x4_t sa1 = vdupq_laneq_f32(sf1, 3);
        float32x4_t sa2 = vdupq_laneq_f32(sf2, 3);
        float32x4_t sa3 = vdupq_laneq_f32(sf3, 3);
        uint32x4_t gt0 = vcgtq_f32(sa0, zero_v);
        uint32x4_t gt1 = vcgtq_f32(sa1, zero_v);
        uint32x4_t gt2 = vcgtq_f32(sa2, zero_v);
        uint32x4_t gt3 = vcgtq_f32(sa3, zero_v);
        float32x4_t o0 =
            vbslq_f32(gt0, vaddq_f32(sf0, vfmsq_f32(df0, df0, vminnmq_f32(vmaxnmq_f32(sa0, zero_v), ones_v))), df0);
        float32x4_t o1 =
            vbslq_f32(gt1, vaddq_f32(sf1, vfmsq_f32(df1, df1, vminnmq_f32(vmaxnmq_f32(sa1, zero_v), ones_v))), df1);
        float32x4_t o2 =
            vbslq_f32(gt2, vaddq_f32(sf2, vfmsq_f32(df2, df2, vminnmq_f32(vmaxnmq_f32(sa2, zero_v), ones_v))), df2);
        float32x4_t o3 =
            vbslq_f32(gt3, vaddq_f32(sf3, vfmsq_f32(df3, df3, vminnmq_f32(vmaxnmq_f32(sa3, zero_v), ones_v))), df3);
        vst1q_u16(dst + x * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(o0)), vreinterpret_u16_f16(vcvt_f16_f32(o1))));
        vst1q_u16(dst + (x + 2) * 4,
                  vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(o2)), vreinterpret_u16_f16(vcvt_f16_f32(o3))));
    }
    for (; x < width; x++) {
        uint8_t m = mask[x];
        if (m == 0)
            continue;
        float32x4_t s = load_rgba16f(src + x * 4);
        if (m != 255)
            s = vmulq_n_f32(s, (float)m * CG_INV_255);
        float sa = vgetq_lane_f32(s, 3);
        if (sa > 0.0f) {
            float sa_c = (sa > 1.0f) ? 1.0f : sa;
            float32x4_t d = load_rgba16f(dst + x * 4);
            store_rgba16f(dst + x * 4, vaddq_f32(s, vfmsq_n_f32(d, d, sa_c)));
        }
    }
}

static inline int cg_ranges_overlap(const void *a, size_t a_bytes, const void *b, size_t b_bytes)
{
    uintptr_t a0 = (uintptr_t)a, a1 = a0 + a_bytes;
    uintptr_t b0 = (uintptr_t)b, b1 = b0 + b_bytes;
    return a0 < b1 && b0 < a1;
}

__attribute__((visibility("default"))) void switch_cg_rgba_f16_pixelmask(const cg_blt_depth_t *depth,
                                                                         const cg_blt_op_t *op, uint32_t mode)
{
    if (!op->mask || mode > 12u || (op->flags & 0xFF00u) != 0x100u || (depth->flags & 0x30u) == 0u || op->dst_rb < 0 ||
        op->src_rb < 0 || op->mask_rb < 0) {
        __attribute__((musttail)) return dsc_cg_pixelmask_slow(depth, op, mode);
    }
    int32_t w = op->width;
    int32_t h = op->height;
    if (w <= 0 || h <= 0)
        return;

    int64_t dst_stride = (int64_t)(op->dst_rb >> 3);
    int64_t src_stride = (int64_t)(op->src_rb >> 3);
    uint16_t *dst_row = op->dst_base + ((int64_t)op->dst_y * dst_stride + (int64_t)op->dst_x) * 4;
    const uint16_t *src_row = op->src + ((int64_t)op->src_y * src_stride + (int64_t)op->src_x) * 4;
    const uint8_t *mask_row = op->mask + (int64_t)op->mask_y * (int64_t)op->mask_rb + (int64_t)op->mask_x;

    size_t dst_span = (size_t)(h - 1) * (size_t)op->dst_rb + (size_t)w * 8u;
    size_t src_span = (size_t)(h - 1) * (size_t)op->src_rb + (size_t)w * 8u;
    if (cg_ranges_overlap(dst_row, dst_span, src_row, src_span)) {
        __attribute__((musttail)) return dsc_cg_pixelmask_slow(depth, op, mode);
    }

    int has_dst_alpha = (op->dst_alpha != 0);
    int force_src_alpha = (op->src_alpha == 0);

    for (int32_t y = 0; y < h; y++) {
        if (mode == 2 && !force_src_alpha) {
            cg_pixelmask_normal_row(dst_row, src_row, mask_row, w);
        } else {
            for (int32_t x = 0; x < w; x++) {
                uint8_t m = mask_row[x];
                if (m == 0)
                    continue;
                float32x4_t s = load_rgba16f(src_row + x * 4);
                if (force_src_alpha)
                    s = vsetq_lane_f32(1.0f, s, 3);
                if (m == 255) {
                    float32x4_t d = (mode <= 1) ? vdupq_n_f32(0.0f) : load_rgba16f(dst_row + x * 4);
                    store_rgba16f(dst_row + x * 4, cg_blend_unmasked_f32(s, d, mode, has_dst_alpha));
                } else {
                    float mf = (float)m * CG_INV_255;
                    float32x4_t d = load_rgba16f(dst_row + x * 4);
                    store_rgba16f(dst_row + x * 4, cg_blend_masked_f32(s, d, mf, mode, has_dst_alpha));
                }
            }
        }
        dst_row += dst_stride * 4;
        src_row += src_stride * 4;
        mask_row += op->mask_rb;
    }
}

__attribute__((visibility("default"))) int switch_cg_rgba_f16_mark_inner(const cg_blt_depth_t *const *depth_ptr,
                                                                         const cg_blt_op_t *op)
{
    const cg_blt_depth_t *depth = *depth_ptr;
    uint32_t flags = op->flags;
    uint32_t mode_idx = ((flags & 0xFFu) << 2) | ((op->src_alpha == 0) ? 2u : 0u) | ((op->dst_alpha == 0) ? 1u : 0u);
    int32_t mode = depth->mode_table[mode_idx];
    if (mode > 27)
        return -1;
    int32_t w = op->width;
    int32_t h = op->height;
    if (w < 1 || h < 1)
        return 0;

    uint32_t src_kind = flags & 0xFF00u;
    if (op->mask) {
        if ((flags & 0xFF0000u) != 0x50000u && (op->mask_bpp & ~8u) == 0u && src_kind == 0x400u &&
            (uint32_t)mode <= 12u && op->dst_rb >= 0 && op->mask_rb >= 0) {
            cg_constmask_fast(op, (uint32_t)mode);
            return 1;
        }
        __attribute__((musttail)) return dsc_cg_mark_inner_slow(depth_ptr, op);
    }

    if ((uint32_t)mode > 12u || op->dst_rb < 0) {
        __attribute__((musttail)) return dsc_cg_mark_inner_slow(depth_ptr, op);
    }

    int64_t dst_stride = (int64_t)(op->dst_rb >> 3);
    uint16_t *dst_row = op->dst_base + ((int64_t)op->dst_y * dst_stride + (int64_t)op->dst_x) * 4;
    int has_dst_alpha = (op->dst_alpha != 0);

    if (src_kind == 0x400u) {
        float32x4_t src_v = load_rgba16f(op->src);
        uint64_t fill_u64 = 0;
        if (mode == 1)
            __builtin_memcpy(&fill_u64, op->src, sizeof(fill_u64));
        float sa = vgetq_lane_f32(src_v, 3);
        float inv_sa = 1.0f - sa;
        for (int32_t y = 0; y < h; y++) {
            int32_t x = 0;
            if (mode == 0 || mode == 1 || (mode == 2 && sa >= 1.0f)) {
                uint64_t val = (mode == 0) ? 0ull : fill_u64;
                if (mode == 2)
                    __builtin_memcpy(&val, op->src, sizeof(val));
                uint64x2_t pair = vdupq_n_u64(val);
                for (; x + 4 <= w; x += 4) {
                    vst1q_u64((uint64_t *)(dst_row + x * 4), pair);
                    vst1q_u64((uint64_t *)(dst_row + (x + 2) * 4), pair);
                }
                for (; x < w; x++)
                    __builtin_memcpy(dst_row + x * 4, &val, sizeof(val));
            } else if (mode == 2) {
                if (sa > 0.0f) {
                    for (; x + 2 <= w; x += 2) {
                        uint16x8_t d01 = vld1q_u16(dst_row + x * 4);
                        float32x4_t f0 =
                            vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01))), inv_sa);
                        float32x4_t f1 =
                            vfmaq_n_f32(src_v, vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01))), inv_sa);
                        vst1q_u16(dst_row + x * 4, vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)),
                                                                vreinterpret_u16_f16(vcvt_f16_f32(f1))));
                    }
                    for (; x < w; x++)
                        store_rgba16f(dst_row + x * 4, vfmaq_n_f32(src_v, load_rgba16f(dst_row + x * 4), inv_sa));
                }
            } else {
                for (; x < w; x++)
                    store_rgba16f(dst_row + x * 4, cg_blend_unmasked_f32(src_v, load_rgba16f(dst_row + x * 4),
                                                                         (uint32_t)mode, has_dst_alpha));
            }
            dst_row += dst_stride * 4;
        }
        return 1;
    }

    if (src_kind == 0x100u && op->src_rb >= 0) {
        int64_t src_stride = (int64_t)(op->src_rb >> 3);
        const uint16_t *src_row = op->src + ((int64_t)op->src_y * src_stride + (int64_t)op->src_x) * 4;
        size_t dst_span = (size_t)(h - 1) * (size_t)op->dst_rb + (size_t)w * 8u;
        size_t src_span = (size_t)(h - 1) * (size_t)op->src_rb + (size_t)w * 8u;
        if (cg_ranges_overlap(dst_row, dst_span, src_row, src_span)) {
            __attribute__((musttail)) return dsc_cg_mark_inner_slow(depth_ptr, op);
        }
        int force_src_alpha = (op->src_alpha == 0);
        const float32x4_t zero_v = vdupq_n_f32(0.0f);
        const float32x4_t ones_v = vdupq_n_f32(1.0f);
        for (int32_t y = 0; y < h; y++) {
            int32_t x = 0;
            if (mode == 1 && !force_src_alpha) {
                for (; x + 4 <= w; x += 4) {
                    vst1q_u16(dst_row + x * 4, vld1q_u16(src_row + x * 4));
                    vst1q_u16(dst_row + (x + 2) * 4, vld1q_u16(src_row + (x + 2) * 4));
                }
                for (; x < w; x++)
                    vst1_u16(dst_row + x * 4, vld1_u16(src_row + x * 4));
            } else if (mode == 2 && !force_src_alpha) {
                for (; x + 2 <= w; x += 2) {
                    uint16x8_t s01 = vld1q_u16(src_row + x * 4);
                    uint16x8_t d01 = vld1q_u16(dst_row + x * 4);
                    float32x4_t s0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(s01)));
                    float32x4_t s1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(s01)));
                    float32x4_t d0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(d01)));
                    float32x4_t d1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(d01)));
                    float32x4_t a0 = vdupq_laneq_f32(s0, 3);
                    float32x4_t a1 = vdupq_laneq_f32(s1, 3);
                    float32x4_t b0 = vfmaq_f32(s0, d0, vsubq_f32(ones_v, a0));
                    float32x4_t b1 = vfmaq_f32(s1, d1, vsubq_f32(ones_v, a1));
                    float32x4_t o0 = vbslq_f32(vcgtq_f32(a0, zero_v), vbslq_f32(vcgeq_f32(a0, ones_v), s0, b0), d0);
                    float32x4_t o1 = vbslq_f32(vcgtq_f32(a1, zero_v), vbslq_f32(vcgeq_f32(a1, ones_v), s1, b1), d1);
                    vst1q_u16(dst_row + x * 4, vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(o0)),
                                                            vreinterpret_u16_f16(vcvt_f16_f32(o1))));
                }
                for (; x < w; x++)
                    store_rgba16f(dst_row + x * 4,
                                  cg_normal_f32(load_rgba16f(src_row + x * 4), load_rgba16f(dst_row + x * 4)));
            } else {
                for (; x < w; x++) {
                    float32x4_t s = load_rgba16f(src_row + x * 4);
                    if (force_src_alpha)
                        s = vsetq_lane_f32(1.0f, s, 3);
                    float32x4_t d = (mode <= 1) ? zero_v : load_rgba16f(dst_row + x * 4);
                    store_rgba16f(dst_row + x * 4, cg_blend_unmasked_f32(s, d, (uint32_t)mode, has_dst_alpha));
                }
            }
            dst_row += dst_stride * 4;
            src_row += src_stride * 4;
        }
        return 1;
    }

    __attribute__((musttail)) return dsc_cg_mark_inner_slow(depth_ptr, op);
}
