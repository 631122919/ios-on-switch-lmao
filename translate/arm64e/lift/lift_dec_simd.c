// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <inttypes.h>
#include <string.h>

static uint32_t decode_fp8_to_f32_simd(uint32_t imm8)
{
    uint32_t sign = (imm8 >> 7) & 1u;
    uint32_t b = (imm8 >> 6) & 1u;
    uint32_t cd = (imm8 >> 4) & 3u;
    uint32_t efgh = imm8 & 0xFu;
    uint32_t exp = ((b ^ 1u) << 7) | (b ? 0x7Cu : 0u) | cd;
    return (sign << 31) | (exp << 23) | (efgh << 19);
}

static uint64_t decode_fp8_to_f64_simd(uint32_t imm8)
{
    uint64_t sign = (imm8 >> 7) & 1u;
    uint64_t b = (imm8 >> 6) & 1u;
    uint64_t cd = (imm8 >> 4) & 3u;
    uint64_t efgh = imm8 & 0xFu;
    uint64_t exp = ((b ^ 1ull) << 10) | (b ? 0x3FCull : 0ull) | cd;
    return (sign << 63) | (exp << 52) | (efgh << 48);
}

static bool lift_simd_mod_imm(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x9FF80C00u) != 0x0F000400u) {
        return false;
    }
    bool is128 = ((w >> 30) & 1u) != 0;
    uint32_t op = (w >> 29) & 1u;
    uint32_t cmode = (w >> 12) & 0xFu;
    uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
    uint32_t rd = w & 31u;

    uint64_t val64 = 0;
    bool is_orr = false;
    bool is_bic = false;

    if (op == 0) {
        if ((cmode & 9u) == 0) {
            uint32_t sh = ((cmode >> 1) & 3u) * 8u;
            uint32_t v32 = imm8 << sh;
            val64 = ((uint64_t)v32 << 32) | v32;
        } else if ((cmode & 9u) == 1) {
            uint32_t sh = ((cmode >> 1) & 3u) * 8u;
            uint32_t v32 = imm8 << sh;
            val64 = ((uint64_t)v32 << 32) | v32;
            is_orr = true;
        } else if (cmode == 8 || cmode == 10) {
            uint16_t v16 = (uint16_t)(imm8 << ((cmode == 10) ? 8u : 0u));
            val64 = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
        } else if (cmode == 9 || cmode == 11) {
            uint16_t v16 = (uint16_t)(imm8 << ((cmode == 11) ? 8u : 0u));
            val64 = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
            is_orr = true;
        } else if (cmode == 12 || cmode == 13) {
            uint32_t v32 = (cmode == 12) ? ((imm8 << 8) | 0xFFu) : ((imm8 << 16) | 0xFFFFu);
            val64 = ((uint64_t)v32 << 32) | v32;
        } else if (cmode == 14) {
            val64 = (uint64_t)imm8 * 0x0101010101010101ull;
        } else {
            uint32_t f32 = decode_fp8_to_f32_simd(imm8);
            val64 = ((uint64_t)f32 << 32) | f32;
        }
    } else {
        if (cmode == 14) {
            for (unsigned b = 0; b < 8; b++) {
                if ((imm8 >> b) & 1u) {
                    val64 |= 0xFFull << (b * 8u);
                }
            }
        } else if (cmode == 15) {
            if (!is128) {
                return false;
            }
            val64 = decode_fp8_to_f64_simd(imm8);
        } else if ((cmode & 9u) == 0) {
            uint32_t sh = ((cmode >> 1) & 3u) * 8u;
            uint32_t v32 = ~(imm8 << sh);
            val64 = ((uint64_t)v32 << 32) | v32;
        } else if ((cmode & 9u) == 1) {
            uint32_t sh = ((cmode >> 1) & 3u) * 8u;
            uint32_t v32 = imm8 << sh;
            val64 = ((uint64_t)v32 << 32) | v32;
            is_bic = true;
        } else if (cmode == 8 || cmode == 10) {
            uint16_t v16 = (uint16_t)~(imm8 << ((cmode == 10) ? 8u : 0u));
            val64 = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
        } else if (cmode == 9 || cmode == 11) {
            uint16_t v16 = (uint16_t)(imm8 << ((cmode == 11) ? 8u : 0u));
            val64 = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
            is_bic = true;
        } else {
            return false;
        }
    }

    if (is128) {
        uint32_t s = ir_tmp(c), v = ir_tmp(c), v2 = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 0, %" PRIu64 "\n", s, val64);
        ir_emit(c, "  %%t%u = insertelement <2 x i64> zeroinitializer, i64 %%t%u, i32 0\n", v, s);
        ir_emit(c, "  %%t%u = insertelement <2 x i64> %%t%u, i64 %%t%u, i32 1\n", v2, v, s);
        if (is_orr || is_bic) {
            uint32_t old = ir_rd_v_as(c, rd, true, "<2 x i64>");
            if (is_bic) {
                uint32_t inv = ir_tmp(c);
                ir_emit(c, "  %%t%u = xor <2 x i64> %%t%u, <i64 -1, i64 -1>\n", inv, v2);
                v2 = inv;
            }
            uint32_t res = ir_tmp(c);
            ir_emit(c, "  %%t%u = %s <2 x i64> %%t%u, %%t%u\n", res, is_orr ? "or" : "and", old, v2);
            v2 = res;
        }
        ir_wr_v_from(c, rd, true, "<2 x i64>", v2);
    } else {
        uint32_t s = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 0, %" PRIu64 "\n", s, val64);
        if (is_orr || is_bic) {
            uint32_t old = ir_rd_v_as(c, rd, false, "i64");
            if (is_bic) {
                uint32_t inv = ir_tmp(c);
                ir_emit(c, "  %%t%u = xor i64 %%t%u, -1\n", inv, s);
                s = inv;
            }
            uint32_t res = ir_tmp(c);
            ir_emit(c, "  %%t%u = %s i64 %%t%u, %%t%u\n", res, is_orr ? "or" : "and", old, s);
            s = res;
        }
        ir_wr_v_from(c, rd, false, "i64", s);
    }
    return true;
}

static bool lift_simd_copy(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x8FE08400u) != 0x0E000400u) {
        return false;
    }
    bool is_scalar = ((w >> 28) & 1u) != 0;
    bool is128 = ((w >> 30) & 1u) != 0;
    uint32_t op = (w >> 29) & 1u;
    uint32_t imm5 = (w >> 16) & 0x1Fu;
    uint32_t imm4 = (w >> 11) & 0xFu;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rd = w & 31u;
    if (imm5 == 0) {
        return false;
    }
    unsigned tz = (unsigned)__builtin_ctz(imm5);
    if (tz > 3u) {
        return false;
    }
    uint32_t idx = imm5 >> (tz + 1u);
    static const char *const kEty[4] = {"i8", "i16", "i32", "i64"};
    static const char *const kVty128[4] = {"<16 x i8>", "<8 x i16>", "<4 x i32>", "<2 x i64>"};
    static const char *const kVty64[4] = {"<8 x i8>", "<4 x i16>", "<2 x i32>", "i64"};
    const char *ety = kEty[tz];
    const char *vty128 = kVty128[tz];

    if (is_scalar) {
        if (!is128 || op != 0 || imm4 != 0) {
            return false;
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128);
        uint32_t elem = ir_tmp(c), ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        ir_emit(c, "  %%t%u = insertelement %s zeroinitializer, %s %%t%u, i32 0\n", ins, vty128, ety, elem);
        ir_wr_v_from(c, rd, true, vty128, ins);
        return true;
    }

    if (op == 1 && is128) {
        uint32_t src_idx = imm4 >> tz;
        uint32_t new_w4 = 0;
        if (c->spec->fp16_widen && tz == 1 && idx < 4 && src_idx < 4 &&
            (c->wide_f32[rn] || c->wide_v4f32[rn] || c->wide_f32[rd] || c->wide_v4f32[rd])) {
            uint32_t dw = c->wide_v4f32[rd];
            if (!dw) {
                if (c->wide_f32[rd]) {
                    dw = ir_tmp(c);
                    ir_emit(c, "  %%t%u = insertelement <4 x float> zeroinitializer, float %%t%u, i32 0\n", dw,
                            c->wide_f32[rd]);
                } else {
                    dw = ir_rd_v4h_v4f32(c, rd);
                }
            }
            uint32_t sf;
            if (src_idx == 0 && c->wide_f32[rn]) {
                sf = c->wide_f32[rn];
            } else {
                uint32_t sw = ir_rd_v4h_v4f32(c, rn);
                sf = ir_tmp(c);
                ir_emit(c, "  %%t%u = extractelement <4 x float> %%t%u, i32 %u\n", sf, sw, src_idx);
            }
            new_w4 = ir_tmp(c);
            ir_emit(c, "  %%t%u = insertelement <4 x float> %%t%u, float %%t%u, i32 %u\n", new_w4, dw, sf, idx);
        } else if (c->spec->fp16_widen && tz == 2 && idx < 2 && src_idx < 2 && c->wide_v4f32[rd]) {
            uint32_t dw = c->wide_v4f32[rd];
            uint32_t sw = ir_rd_v4h_v4f32(c, rn);
            new_w4 = ir_tmp(c);
            uint32_t s0 = src_idx * 2u;
            if (idx == 1) {
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> %%t%u, "
                        "<4 x i32> <i32 0, i32 1, i32 %u, i32 %u>\n",
                        new_w4, dw, sw, 4u + s0, 5u + s0);
            } else {
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> %%t%u, "
                        "<4 x i32> <i32 %u, i32 %u, i32 6, i32 7>\n",
                        new_w4, sw, dw, s0, s0 + 1u);
            }
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128);
        uint32_t dst = ir_rd_v_as(c, rd, true, vty128);
        uint32_t elem = ir_tmp(c), ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, src_idx);
        ir_emit(c, "  %%t%u = insertelement %s %%t%u, %s %%t%u, i32 %u\n", ins, vty128, dst, ety, elem, idx);
        ir_wr_v_from(c, rd, true, vty128, ins);
        if (new_w4) {
            c->wide_v4f32[rd] = new_w4;
        }
        return true;
    }

    if (op == 0 && imm4 == 0) {
        uint32_t new_w4 = 0;
        if (c->spec->fp16_widen && !is128 && tz == 1 && idx < 4 && (c->wide_f32[rn] || c->wide_v4f32[rn])) {
            uint32_t sf;
            if (idx == 0 && c->wide_f32[rn]) {
                sf = c->wide_f32[rn];
            } else {
                uint32_t sw = ir_rd_v4h_v4f32(c, rn);
                sf = ir_tmp(c);
                ir_emit(c, "  %%t%u = extractelement <4 x float> %%t%u, i32 %u\n", sf, sw, idx);
            }
            uint32_t fi = ir_tmp(c);
            new_w4 = ir_tmp(c);
            ir_emit(c, "  %%t%u = insertelement <4 x float> poison, float %%t%u, i32 0\n", fi, sf);
            ir_emit(c, "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <4 x i32> zeroinitializer\n",
                    new_w4, fi);
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128);
        uint32_t elem = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        uint32_t lanes = (is128 ? 16u : 8u) >> tz;
        if (lanes == 1) {
            ir_wr_v_from(c, rd, false, "i64", elem);
            return true;
        }
        const char *dty = is128 ? vty128 : kVty64[tz];
        uint32_t ins = ir_tmp(c), splat = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertelement %s poison, %s %%t%u, i32 0\n", ins, dty, ety, elem);
        ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <%u x i32> zeroinitializer\n", splat, dty, ins, dty,
                lanes);
        ir_wr_v_from(c, rd, is128, dty, splat);
        if (new_w4) {
            c->wide_v4f32[rd] = new_w4;
        }
        return true;
    }

    if (op == 0 && imm4 == 1) {
        uint32_t elem;
        if (tz == 3) {
            elem = ir_rd_x(c, rn);
        } else {
            uint32_t g = ir_rd_w(c, rn);
            if (tz == 2) {
                elem = g;
            } else {
                elem = ir_tmp(c);
                ir_emit(c, "  %%t%u = trunc i32 %%t%u to %s\n", elem, g, ety);
            }
        }
        uint32_t lanes = (is128 ? 16u : 8u) >> tz;
        if (lanes == 1) {
            ir_wr_v_from(c, rd, false, "i64", elem);
            return true;
        }
        const char *dty = is128 ? vty128 : kVty64[tz];
        uint32_t ins = ir_tmp(c), splat = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertelement %s poison, %s %%t%u, i32 0\n", ins, dty, ety, elem);
        ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <%u x i32> zeroinitializer\n", splat, dty, ins, dty,
                lanes);
        ir_wr_v_from(c, rd, is128, dty, splat);
        return true;
    }

    if (op == 0 && imm4 == 3 && is128) {
        uint32_t elem;
        if (tz == 3) {
            elem = ir_rd_x(c, rn);
        } else {
            uint32_t g = ir_rd_w(c, rn);
            if (tz == 2) {
                elem = g;
            } else {
                elem = ir_tmp(c);
                ir_emit(c, "  %%t%u = trunc i32 %%t%u to %s\n", elem, g, ety);
            }
        }
        uint32_t dst = ir_rd_v_as(c, rd, true, vty128);
        uint32_t ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertelement %s %%t%u, %s %%t%u, i32 %u\n", ins, vty128, dst, ety, elem, idx);
        ir_wr_v_from(c, rd, true, vty128, ins);
        return true;
    }

    if (op == 0 && (imm4 == 5 || imm4 == 7)) {
        uint32_t src = ir_rd_v_as(c, rn, true, vty128);
        uint32_t elem = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        if (imm4 == 7) {
            if (is128 && tz == 3) {
                ir_wr_x(c, rd, elem);
            } else if (tz == 2) {
                ir_wr_w(c, rd, elem);
            } else {
                uint32_t z = ir_tmp(c);
                ir_emit(c, "  %%t%u = zext %s %%t%u to i32\n", z, ety, elem);
                ir_wr_w(c, rd, z);
            }
        } else {
            uint32_t s = ir_tmp(c);
            ir_emit(c, "  %%t%u = sext %s %%t%u to %s\n", s, ety, elem, is128 ? "i64" : "i32");
            if (is128) {
                ir_wr_x(c, rd, s);
            } else {
                ir_wr_w(c, rd, s);
            }
        }
        return true;
    }

    return false;
}

bool lift_decode_simd(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    (void)idx;
    return lift_simd_mod_imm(c, w) || lift_simd_copy(c, w) || lift_decode_simd_int(c, w) || lift_decode_simd_fp(c, w);
}
