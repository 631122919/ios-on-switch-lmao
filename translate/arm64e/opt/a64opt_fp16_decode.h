// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64OPT_FP16_DECODE_H
#define A64OPT_FP16_DECODE_H

#include <stdbool.h>
#include <stdint.h>

enum fp16_mode {
    FP16_MODE_NONE = 0,
    FP16_MODE_4H,
    FP16_MODE_8H,
};

enum fp16_op_kind {
    OP_UNSUPPORTED = 0,
    OP_THREE_SAME,
    OP_TWO_MISC,
    OP_BY_ELEM,
    OP_DUP_ELEM,
    OP_LDR_VEC,
    OP_STR_VEC,
    OP_LDP_VEC,
    OP_STP_VEC,
    OP_MOV_VEC,
    OP_ZERO_VEC,
};

struct fp16_decoded {
    enum fp16_op_kind kind;
    enum fp16_mode mode;
    uint32_t d, d2, n, m;
    uint32_t elem_idx;
    uint32_t s4_word;
    bool reads_d;
};

bool a64opt_decode_fp16_loop_op(uint32_t w, struct fp16_decoded *out);

#endif /* A64OPT_FP16_DECODE_H */
