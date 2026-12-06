#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *data;
    size_t height;
    size_t width;
    size_t rowBytes;
} vimage_buf_t;

__attribute__((visibility("default"))) long switch_vimage_premultiply_rgba16f(const vimage_buf_t *src,
                                                                              const vimage_buf_t *dest, uint32_t flags)
{
    (void)flags;
    size_t height = dest->height;
    size_t width = dest->width;
    if (height == 0 || width == 0)
        return 0;

    const uint8_t *src_row = (const uint8_t *)src->data;
    uint8_t *dst_row = (uint8_t *)dest->data;
    size_t src_rb = src->rowBytes;
    size_t dst_rb = dest->rowBytes;
    const uint16x8_t rgb_mask = {0xFFFF, 0xFFFF, 0xFFFF, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0};
    const uint16x4_t rgb_mask4 = {0xFFFF, 0xFFFF, 0xFFFF, 0};

    for (size_t y = 0; y < height; y++) {
        const uint16_t *sp = (const uint16_t *)src_row;
        uint16_t *dp = (uint16_t *)dst_row;
        size_t x = 0;
        for (; x + 4 <= width; x += 4) {
            uint16x8_t raw01 = vld1q_u16(sp);
            uint16x8_t raw23 = vld1q_u16(sp + 8);
            sp += 16;
            float32x4_t f0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw01)));
            float32x4_t f1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw01)));
            float32x4_t f2 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw23)));
            float32x4_t f3 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw23)));
            f0 = vmulq_laneq_f32(f0, f0, 3);
            f1 = vmulq_laneq_f32(f1, f1, 3);
            f2 = vmulq_laneq_f32(f2, f2, 3);
            f3 = vmulq_laneq_f32(f3, f3, 3);
            uint16x8_t out01 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)), vreinterpret_u16_f16(vcvt_f16_f32(f1)));
            uint16x8_t out23 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f2)), vreinterpret_u16_f16(vcvt_f16_f32(f3)));
            // Preserve raw 16-bit alpha lane verbatim (including -0.0 and NaN payloads).
            vst1q_u16(dp, vbslq_u16(rgb_mask, out01, raw01));
            vst1q_u16(dp + 8, vbslq_u16(rgb_mask, out23, raw23));
            dp += 16;
        }
        for (; x < width; x++) {
            uint16x4_t raw = vld1_u16(sp);
            sp += 4;
            float32x4_t f = vcvt_f32_f16(vreinterpret_f16_u16(raw));
            f = vmulq_laneq_f32(f, f, 3);
            uint16x4_t out = vreinterpret_u16_f16(vcvt_f16_f32(f));
            vst1_u16(dp, vbsl_u16(rgb_mask4, out, raw));
            dp += 4;
        }
        src_row += src_rb;
        dst_row += dst_rb;
    }
    return 0;
}

__attribute__((visibility("default"))) long
switch_vimage_unpremultiply_rgba16f(const vimage_buf_t *src, const vimage_buf_t *dest, uint32_t flags)
{
    (void)flags;
    size_t height = dest->height;
    size_t width = dest->width;
    if (height == 0 || width == 0)
        return 0;

    const uint8_t *src_row = (const uint8_t *)src->data;
    uint8_t *dst_row = (uint8_t *)dest->data;
    size_t src_rb = src->rowBytes;
    size_t dst_rb = dest->rowBytes;
    const uint16x8_t rgb_mask = {0xFFFF, 0xFFFF, 0xFFFF, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0};
    const uint16x4_t rgb_mask4 = {0xFFFF, 0xFFFF, 0xFFFF, 0};

    for (size_t y = 0; y < height; y++) {
        const uint16_t *sp = (const uint16_t *)src_row;
        uint16_t *dp = (uint16_t *)dst_row;
        size_t x = 0;
        for (; x + 4 <= width; x += 4) {
            uint16x8_t raw01 = vld1q_u16(sp);
            uint16x8_t raw23 = vld1q_u16(sp + 8);
            sp += 16;
            float32x4_t f0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw01)));
            float32x4_t f1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw01)));
            float32x4_t f2 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw23)));
            float32x4_t f3 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw23)));
            float32x4_t a0 = vdupq_laneq_f32(f0, 3);
            float32x4_t a1 = vdupq_laneq_f32(f1, 3);
            float32x4_t a2 = vdupq_laneq_f32(f2, 3);
            float32x4_t a3 = vdupq_laneq_f32(f3, 3);
            uint32x4_t z0 = vceqzq_f32(a0);
            uint32x4_t z1 = vceqzq_f32(a1);
            uint32x4_t z2 = vceqzq_f32(a2);
            uint32x4_t z3 = vceqzq_f32(a3);
            float32x4_t q0 = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f0, a0)), z0));
            float32x4_t q1 = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f1, a1)), z1));
            float32x4_t q2 = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f2, a2)), z2));
            float32x4_t q3 = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f3, a3)), z3));
            uint16x8_t out01 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(q0)), vreinterpret_u16_f16(vcvt_f16_f32(q1)));
            uint16x8_t out23 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(q2)), vreinterpret_u16_f16(vcvt_f16_f32(q3)));
            vst1q_u16(dp, vbslq_u16(rgb_mask, out01, raw01));
            vst1q_u16(dp + 8, vbslq_u16(rgb_mask, out23, raw23));
            dp += 16;
        }
        for (; x < width; x++) {
            uint16x4_t raw = vld1_u16(sp);
            sp += 4;
            float32x4_t f = vcvt_f32_f16(vreinterpret_f16_u16(raw));
            float32x4_t a = vdupq_laneq_f32(f, 3);
            uint32x4_t z = vceqzq_f32(a);
            float32x4_t q = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f, a)), z));
            uint16x4_t out = vreinterpret_u16_f16(vcvt_f16_f32(q));
            vst1_u16(dp, vbsl_u16(rgb_mask4, out, raw));
            dp += 4;
        }
        src_row += src_rb;
        dst_row += dst_rb;
    }
    return 0;
}
