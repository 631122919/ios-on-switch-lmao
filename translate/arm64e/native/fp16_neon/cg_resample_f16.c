#include <arm_neon.h>
#include <stdint.h>

typedef struct {
    uint32_t offset;
    uint32_t count;
    float weights[];
} cg_resample_filter_t;

static inline float clamp01_cg(float v)
{
    float out = (v < 0.0f) ? 0.0f : v;
    if (v > 1.0f)
        out = 1.0f;
    return out;
}

static inline float32x4_t resample_v4(const float *weights, uint32_t count, const uint16_t *const *src, uint32_t idx)
{
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (uint32_t t = 0; t < count; t++) {
        float w = (float)(__fp16)weights[t];
        float16x4_t s16 = vreinterpret_f16_u16(vld1_u16(src[t] + idx));
        acc = vfmaq_n_f32(acc, vcvt_f32_f16(s16), w);
    }
    return acc;
}

static inline float resample_v1(const float *weights, uint32_t count, const uint16_t *const *src, uint32_t idx)
{
    float acc = 0.0f;
    for (uint32_t t = 0; t < count; t++) {
        float w = (float)(__fp16)weights[t];
        float s = (float)(*(const __fp16 *)(src[t] + idx));
        acc += s * w;
    }
    return acc;
}

static inline uint16_t f32_to_u16(float v)
{
    __fp16 h = (__fp16)v;
    uint16_t bits;
    __builtin_memcpy(&bits, &h, sizeof(bits));
    return bits;
}

__attribute__((visibility("default"))) void switch_resample_float16_v_3cpp_ap(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    int32_t total = width * (int32_t)spp;
    if (total < 4)
        return;
    uint32_t limit = (uint32_t)total & ~3u;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *color_dst = dst[0];
    uint16_t *alpha_dst = dst[1];

    for (uint32_t i = 0; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float c0 = vgetq_lane_f32(v, 0);
        float c1 = vgetq_lane_f32(v, 1);
        float c2 = vgetq_lane_f32(v, 2);
        float ma = vgetq_lane_f32(v, 3);
        if (c0 > ma)
            ma = c0;
        if (c1 > ma)
            ma = c1;
        if (c2 > ma)
            ma = c2;
        uint16x4_t h = vreinterpret_u16_f16(vcvt_f16_f32(v));
        color_dst[0] = vget_lane_u16(h, 0);
        color_dst[1] = vget_lane_u16(h, 1);
        color_dst[2] = vget_lane_u16(h, 2);
        color_dst += 3;
        *alpha_dst++ = f32_to_u16(clamp01_cg(ma));
    }
}

__attribute__((visibility("default"))) void switch_resample_float16_v_3cpp_af(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    int32_t total = width * (int32_t)spp;
    if (total < 4)
        return;
    uint32_t limit = (uint32_t)total & ~3u;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];

    for (uint32_t i = 0; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float ma = vgetq_lane_f32(v, 0);
        float c1 = vgetq_lane_f32(v, 1);
        float c2 = vgetq_lane_f32(v, 2);
        float c3 = vgetq_lane_f32(v, 3);
        if (c1 > ma)
            ma = c1;
        if (c2 > ma)
            ma = c2;
        if (c3 > ma)
            ma = c3;
        v = vsetq_lane_f32(clamp01_cg(ma), v, 0);
        vst1_u16(out, vreinterpret_u16_f16(vcvt_f16_f32(v)));
        out += 4;
    }
}

__attribute__((visibility("default"))) void switch_resample_float16_v_3cpp_al(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    int32_t total = width * (int32_t)spp;
    if (total < 4)
        return;
    uint32_t limit = (uint32_t)total & ~3u;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];

    for (uint32_t i = 0; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float c0 = vgetq_lane_f32(v, 0);
        float c1 = vgetq_lane_f32(v, 1);
        float c2 = vgetq_lane_f32(v, 2);
        float ma = vgetq_lane_f32(v, 3);
        if (c0 > ma)
            ma = c0;
        if (c1 > ma)
            ma = c1;
        if (c2 > ma)
            ma = c2;
        v = vsetq_lane_f32(clamp01_cg(ma), v, 3);
        vst1_u16(out, vreinterpret_u16_f16(vcvt_f16_f32(v)));
        out += 4;
    }
}

__attribute__((visibility("default"))) void switch_resample_float16_v_Ncpp_ap(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    uint32_t step = spp;
    int32_t total = width * (int32_t)step;
    if (total <= 0)
        return;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *color_dst = dst[0];
    uint16_t *alpha_dst = dst[1];
    float running_max = 0.0f;
    uint32_t next_end = step;
    uint32_t i = 0;
    uint32_t limit = (uint32_t)total & ~3u;

    for (; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float lanes[4];
        vst1q_f32(lanes, v);
        uint16x4_t h = vreinterpret_u16_f16(vcvt_f16_f32(v));
        uint16_t h16[4];
        vst1_u16(h16, h);
        for (uint32_t k = 0; k < 4; k++) {
            if (running_max < lanes[k])
                running_max = lanes[k];
            if (i + k + 1 == next_end) {
                *alpha_dst++ = f32_to_u16(clamp01_cg(running_max));
                next_end += step;
                running_max = 0.0f;
            } else {
                *color_dst++ = h16[k];
            }
        }
    }
    for (; i < (uint32_t)total; i++) {
        float val = resample_v1(weights, count, src, i);
        if (running_max < val)
            running_max = val;
        if (i + 1 == next_end) {
            *alpha_dst++ = f32_to_u16(clamp01_cg(running_max));
            next_end += step;
            running_max = 0.0f;
        } else {
            *color_dst++ = f32_to_u16(val);
        }
    }
}

__attribute__((visibility("default"))) void switch_resample_float16_v_Ncpp_af(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    uint32_t step = spp;
    int32_t total = width * (int32_t)step;
    if (total <= 0)
        return;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];
    float running_max = 0.0f;
    uint32_t next_end = step;
    uint32_t i = 0;
    uint32_t limit = (uint32_t)total & ~3u;

    for (; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float lanes[4];
        vst1q_f32(lanes, v);
        uint16x4_t h = vreinterpret_u16_f16(vcvt_f16_f32(v));
        uint16_t h16[4];
        vst1_u16(h16, h);
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t idx = i + k;
            if (running_max < lanes[k])
                running_max = lanes[k];
            out[idx] = h16[k];
            if (idx + 1 == next_end) {
                out[idx + 1 - step] = f32_to_u16(clamp01_cg(running_max));
                next_end += step;
                running_max = 0.0f;
            }
        }
    }
    for (; i < (uint32_t)total; i++) {
        float val = resample_v1(weights, count, src, i);
        if (running_max < val)
            running_max = val;
        out[i] = f32_to_u16(val);
        if (i + 1 == next_end) {
            out[i + 1 - step] = f32_to_u16(clamp01_cg(running_max));
            next_end += step;
            running_max = 0.0f;
        }
    }
}

__attribute__((visibility("default"))) void switch_resample_float16_v_Ncpp_al(const cg_resample_filter_t *filter,
                                                                              void *unused, uint8_t spp, int32_t width,
                                                                              uint16_t **dst,
                                                                              const uint16_t *const *src)
{
    (void)unused;
    uint32_t step = spp;
    int32_t total = width * (int32_t)step;
    if (total <= 0)
        return;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];
    float running_max = 0.0f;
    uint32_t next_end = step;
    uint32_t i = 0;
    uint32_t limit = (uint32_t)total & ~3u;

    for (; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float lanes[4];
        vst1q_f32(lanes, v);
        uint16x4_t h = vreinterpret_u16_f16(vcvt_f16_f32(v));
        uint16_t h16[4];
        vst1_u16(h16, h);
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t idx = i + k;
            if (running_max < lanes[k])
                running_max = lanes[k];
            if (idx + 1 == next_end) {
                out[idx] = f32_to_u16(clamp01_cg(running_max));
                next_end += step;
                running_max = 0.0f;
            } else {
                out[idx] = h16[k];
            }
        }
    }
    for (; i < (uint32_t)total; i++) {
        float val = resample_v1(weights, count, src, i);
        if (running_max < val)
            running_max = val;
        if (i + 1 == next_end) {
            out[i] = f32_to_u16(clamp01_cg(running_max));
            next_end += step;
            running_max = 0.0f;
        } else {
            out[i] = f32_to_u16(val);
        }
    }
}
