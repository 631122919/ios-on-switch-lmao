// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_fp16_decode.h"
#include "a64opt_internal.h"

#include <stdlib.h>
#include <string.h>

static uint32_t enc_fcvtl(bool hi, uint32_t d, uint32_t n)
{
    return 0x0E217800u | ((uint32_t)hi << 30) | (n << 5) | d;
}

static uint32_t enc_fcvtn(bool hi, uint32_t d, uint32_t n)
{
    return 0x0E216800u | ((uint32_t)hi << 30) | (n << 5) | d;
}

static uint32_t enc_mov_16b(uint32_t d, uint32_t n)
{
    return 0x4EA01C00u | (n << 16) | (n << 5) | d;
}

static uint32_t enc_movi_4s_zero(uint32_t d)
{
    return 0x4F000400u | d;
}

static uint32_t enc_dup_4s(uint32_t d, uint32_t n, uint32_t lane)
{
    return 0x4E040400u | ((lane & 3u) << 19) | (n << 5) | d;
}

static uint32_t patch_v3(uint32_t base, uint32_t d, uint32_t n, uint32_t m)
{
    return (base & ~0x001F03FFu) | (m << 16) | (n << 5) | d;
}

static uint32_t patch_v2(uint32_t base, uint32_t d, uint32_t n)
{
    return (base & ~0x3FFu) | (n << 5) | d;
}

static struct a64opt_ir make_synth_raw(uint32_t w)
{
    struct a64opt_ir ir;
    memset(&ir, 0, sizeof(ir));
    ir.word = w;
    ir.orig_idx = UINT32_MAX;
    ir.kind = IR_RAW;
    ir.flags = IR_FLAG_FP16_LIFTED;
    ir.target_blk = -1;
    return ir;
}

static bool push_widen(struct a64opt_blk *b, enum fp16_mode mode, uint32_t reg, const uint32_t hi_reg[32])
{
    if (mode == FP16_MODE_8H) {
        struct a64opt_ir hi_w = make_synth_raw(enc_fcvtl(true, hi_reg[reg], reg));
        if (!a64opt_blk_push(b, &hi_w)) {
            return false;
        }
    }
    struct a64opt_ir lo_w = make_synth_raw(enc_fcvtl(false, reg, reg));
    return a64opt_blk_push(b, &lo_w);
}

static bool push_narrow(struct a64opt_blk *b, enum fp16_mode mode, uint32_t dst, uint32_t src,
                        const uint32_t hi_reg[32])
{
    struct a64opt_ir lo_n = make_synth_raw(enc_fcvtn(false, dst, src));
    if (!a64opt_blk_push(b, &lo_n)) {
        return false;
    }
    if (mode == FP16_MODE_8H) {
        struct a64opt_ir hi_n = make_synth_raw(enc_fcvtn(true, dst, hi_reg[src]));
        if (!a64opt_blk_push(b, &hi_n)) {
            return false;
        }
    }
    return true;
}

static bool pick_free_vreg(uint32_t *avail, uint32_t *out_reg)
{
    uint32_t order_masks[3] = {0xFFFF0000u, 0x000000FFu, 0x0000FF00u};
    for (int pass = 0; pass < 3; pass++) {
        uint32_t m = *avail & order_masks[pass];
        if (m) {
            uint32_t r = (uint32_t)__builtin_ctz(m);
            *avail &= ~(1u << r);
            *out_reg = r;
            return true;
        }
    }
    return false;
}

static bool emit_lifted_insn(struct a64opt_blk *nb, const struct a64opt_ir *ir, const struct fp16_decoded *dec,
                             enum fp16_mode mode, uint32_t promoted, const uint32_t hi_reg[32], uint32_t vtmp,
                             uint32_t vtmp2)
{
    switch (dec->kind) {
    case OP_THREE_SAME: {
        struct a64opt_ir lo = make_synth_raw(patch_v3(dec->s4_word, dec->d, dec->n, dec->m));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi =
                make_synth_raw(patch_v3(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n], hi_reg[dec->m]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_TWO_MISC: {
        struct a64opt_ir lo = make_synth_raw(patch_v2(dec->s4_word, dec->d, dec->n));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(patch_v2(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_BY_ELEM: {
        uint32_t src_v = (dec->elem_idx < 4u) ? dec->m : hi_reg[dec->m];
        struct a64opt_ir dup = make_synth_raw(enc_dup_4s(vtmp, src_v, dec->elem_idx & 3u));
        struct a64opt_ir lo = make_synth_raw(patch_v3(dec->s4_word, dec->d, dec->n, vtmp));
        if (!a64opt_blk_push(nb, &dup) || !a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(patch_v3(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n], vtmp));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_DUP_ELEM: {
        uint32_t src_v = (dec->elem_idx < 4u) ? dec->n : hi_reg[dec->n];
        struct a64opt_ir lo = make_synth_raw(enc_dup_4s(dec->d, src_v, dec->elem_idx & 3u));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_mov_16b(hi_reg[dec->d], dec->d));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_LDR_VEC:
        return a64opt_blk_push(nb, ir) && push_widen(nb, mode, dec->d, hi_reg);
    case OP_STR_VEC: {
        if (!push_narrow(nb, mode, vtmp, dec->d, hi_reg)) {
            return false;
        }
        struct a64opt_ir st = *ir;
        st.word = (st.word & ~31u) | vtmp;
        return a64opt_blk_push(nb, &st);
    }
    case OP_LDP_VEC:
        if (!a64opt_blk_push(nb, ir)) {
            return false;
        }
        if ((promoted & (1u << dec->d)) && !push_widen(nb, mode, dec->d, hi_reg)) {
            return false;
        }
        if ((promoted & (1u << dec->d2)) && !push_widen(nb, mode, dec->d2, hi_reg)) {
            return false;
        }
        return true;
    case OP_STP_VEC: {
        bool p1 = (promoted & (1u << dec->d)) != 0;
        bool p2 = (promoted & (1u << dec->d2)) != 0;
        uint32_t r1 = dec->d;
        uint32_t r2 = dec->d2;
        if (p1) {
            if (!push_narrow(nb, mode, vtmp, dec->d, hi_reg)) {
                return false;
            }
            r1 = vtmp;
        }
        if (p2) {
            if (p1 && dec->d2 == dec->d) {
                r2 = vtmp;
            } else {
                uint32_t dst = p1 ? vtmp2 : vtmp;
                if (!push_narrow(nb, mode, dst, dec->d2, hi_reg)) {
                    return false;
                }
                r2 = dst;
            }
        }
        struct a64opt_ir st = *ir;
        st.word = (st.word & ~(31u | (31u << 10))) | r1 | (r2 << 10);
        return a64opt_blk_push(nb, &st);
    }
    case OP_MOV_VEC: {
        struct a64opt_ir lo = make_synth_raw(enc_mov_16b(dec->d, dec->n));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_mov_16b(hi_reg[dec->d], hi_reg[dec->n]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_ZERO_VEC: {
        struct a64opt_ir lo = make_synth_raw(enc_movi_4s_zero(dec->d));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_movi_4s_zero(hi_reg[dec->d]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

static bool try_lift_loop_block(struct a64opt_func *fn, uint32_t h_id)
{
    struct a64opt_blk *h = &fn->blks[h_id];
    if (!h->reachable || h->is_cold || h->ends_term) {
        return false;
    }

    int32_t exit_id = -1;
    int back_slot = -1;
    if (h->succ[1] == (int32_t)h_id && h->succ[0] >= 0 && h->succ[0] != (int32_t)h_id) {
        back_slot = 1;
        exit_id = h->succ[0];
    } else if (h->succ[0] == (int32_t)h_id && h->succ[1] >= 0 && h->succ[1] != (int32_t)h_id) {
        back_slot = 0;
        exit_id = h->succ[1];
    } else {
        return false;
    }

    enum fp16_mode mode = FP16_MODE_NONE;
    uint32_t promoted = 0;
    uint32_t fp16_op_count = 0;
    uint32_t loop_v_used = 0;
    bool need_vtmp = false;
    bool need_vtmp2 = false;

    for (uint32_t k = 0; k < h->ninsns; k++) {
        const struct a64opt_ir *ir = &h->insns[k];
        if (ir->kind == IR_DELETED) {
            continue;
        }
        if (a64opt_is_call(ir->word)) {
            return false;
        }
        uint32_t vr = 0, vw = 0;
        if (!a64x_vregs_public(ir->word, &vr, &vw)) {
            return false;
        }
        loop_v_used |= vr | vw;

        if (ir->kind == IR_STUB_SITE && a64x_classify(ir->word) == A64X_FP16) {
            struct fp16_decoded dec;
            if (!a64opt_decode_fp16_loop_op(ir->word, &dec)) {
                return false;
            }
            if (mode == FP16_MODE_NONE) {
                mode = dec.mode;
            } else if (mode != dec.mode) {
                return false;
            }
            promoted |= (1u << dec.d) | (1u << dec.n);
            if (dec.kind == OP_THREE_SAME || dec.kind == OP_BY_ELEM) {
                promoted |= (1u << dec.m);
            }
            if (dec.kind == OP_BY_ELEM) {
                need_vtmp = true;
            }
            fp16_op_count++;
        }
    }

    if (fp16_op_count == 0 || promoted == 0) {
        return false;
    }

    bool grew = true;
    while (grew) {
        grew = false;
        for (uint32_t k = 0; k < h->ninsns; k++) {
            const struct a64opt_ir *ir = &h->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            struct fp16_decoded dec;
            if (a64opt_decode_fp16_loop_op(ir->word, &dec) && (dec.kind == OP_MOV_VEC || dec.kind == OP_DUP_ELEM)) {
                uint32_t pair = (1u << dec.d) | (1u << dec.n);
                if ((promoted & pair) && (promoted & pair) != pair) {
                    if (dec.mode != mode) {
                        return false;
                    }
                    promoted |= pair;
                    grew = true;
                }
            }
        }
    }

    uint32_t written_before_read = 0;
    uint32_t read_before_write = 0;
    for (uint32_t k = 0; k < h->ninsns; k++) {
        const struct a64opt_ir *ir = &h->insns[k];
        if (ir->kind == IR_DELETED) {
            continue;
        }
        uint32_t vr = 0, vw = 0;
        a64x_vregs_public(ir->word, &vr, &vw);
        if (!((vr | vw) & promoted)) {
            continue;
        }
        struct fp16_decoded dec;
        if (!a64opt_decode_fp16_loop_op(ir->word, &dec) || dec.mode != mode) {
            return false;
        }
        uint32_t rmask = 0, wmask = 0;
        switch (dec.kind) {
        case OP_THREE_SAME:
        case OP_BY_ELEM:
            rmask = (1u << dec.n) | (1u << dec.m) | (dec.reads_d ? (1u << dec.d) : 0u);
            wmask = 1u << dec.d;
            break;
        case OP_TWO_MISC:
        case OP_MOV_VEC:
        case OP_DUP_ELEM:
            rmask = 1u << dec.n;
            wmask = 1u << dec.d;
            break;
        case OP_LDR_VEC:
        case OP_ZERO_VEC:
            wmask = 1u << dec.d;
            break;
        case OP_STR_VEC:
            rmask = 1u << dec.d;
            need_vtmp = true;
            break;
        case OP_LDP_VEC:
            wmask = ((1u << dec.d) | (1u << dec.d2)) & promoted;
            break;
        case OP_STP_VEC:
            rmask = ((1u << dec.d) | (1u << dec.d2)) & promoted;
            need_vtmp = true;
            if ((promoted & (1u << dec.d)) && (promoted & (1u << dec.d2)) && dec.d != dec.d2) {
                need_vtmp2 = true;
            }
            break;
        default:
            return false;
        }
        read_before_write |= rmask & ~written_before_read;
        written_before_read |= wmask;
    }

    /* Never allocate callee-saved v8..v15 as extra scratch registers. */
    uint32_t avail_v = ~(loop_v_used | h->vreg_live_in | h->vreg_live_out | fn->blks[exit_id].vreg_live_in);
    avail_v &= ~0x0000FF00u;

    uint32_t vtmp = 0, vtmp2 = 0;
    if (need_vtmp && !pick_free_vreg(&avail_v, &vtmp)) {
        return false;
    }
    if (need_vtmp2 && !pick_free_vreg(&avail_v, &vtmp2)) {
        return false;
    }

    uint32_t hi_reg[32];
    memset(hi_reg, 0, sizeof(hi_reg));
    if (mode == FP16_MODE_8H) {
        for (uint32_t v = 0; v < 32; v++) {
            if ((promoted & (1u << v)) && !pick_free_vreg(&avail_v, &hi_reg[v])) {
                return false;
            }
        }
    }

    uint32_t need_widen = promoted & (read_before_write | (fn->blks[exit_id].vreg_live_in & ~written_before_read));
    uint32_t need_narrow = promoted & fn->blks[exit_id].vreg_live_in;

    int32_t pre_id = need_widen ? a64opt_func_add_blk(fn) : -1;
    if (need_widen && pre_id < 0) {
        return false;
    }
    int32_t ext_blk_id = need_narrow ? a64opt_func_add_blk(fn) : -1;
    if (need_narrow && ext_blk_id < 0) {
        return false;
    }

    uint32_t body_id = h_id;
    if (pre_id >= 0 && h_id == 0) {
        struct a64opt_blk saved_h = fn->blks[0];
        fn->blks[pre_id] = saved_h;
        memset(&fn->blks[0], 0, sizeof(fn->blks[0]));
        fn->blks[0].succ[0] = pre_id;
        fn->blks[0].succ[1] = -1;
        fn->blks[0].reachable = true;
        body_id = (uint32_t)pre_id;
        pre_id = 0;
        fn->blks[body_id].succ[back_slot] = (int32_t)body_id;
        for (uint32_t k = 0; k < fn->blks[body_id].ninsns; k++) {
            struct a64opt_ir *ir = &fn->blks[body_id].insns[k];
            if (ir->kind == IR_BRANCH_INT && ir->target_blk == 0) {
                ir->target_blk = (int32_t)body_id;
            }
        }
    } else if (pre_id >= 0) {
        fn->blks[pre_id].succ[0] = (int32_t)body_id;
        fn->blks[pre_id].succ[1] = -1;
        fn->blks[pre_id].reachable = true;
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (bi == body_id || bi == (uint32_t)pre_id) {
                continue;
            }
            struct a64opt_blk *pb = &fn->blks[bi];
            for (int s = 0; s < 2; s++) {
                if (pb->succ[s] == (int32_t)body_id) {
                    pb->succ[s] = pre_id;
                }
            }
            for (uint32_t k = 0; k < pb->ninsns; k++) {
                if (pb->insns[k].kind == IR_BRANCH_INT && pb->insns[k].target_blk == (int32_t)body_id) {
                    pb->insns[k].target_blk = pre_id;
                }
            }
        }
    }

    if (pre_id >= 0) {
        for (uint32_t v = 0; v < 32; v++) {
            if ((need_widen & (1u << v)) && !push_widen(&fn->blks[pre_id], mode, v, hi_reg)) {
                return false;
            }
        }
    }

    if (ext_blk_id >= 0) {
        fn->blks[ext_blk_id].succ[0] = exit_id;
        fn->blks[ext_blk_id].succ[1] = -1;
        fn->blks[ext_blk_id].reachable = true;
        for (uint32_t v = 0; v < 32; v++) {
            if ((need_narrow & (1u << v)) && !push_narrow(&fn->blks[ext_blk_id], mode, v, v, hi_reg)) {
                return false;
            }
        }
        fn->blks[body_id].succ[1 - back_slot] = ext_blk_id;
        for (uint32_t k = 0; k < fn->blks[body_id].ninsns; k++) {
            struct a64opt_ir *ir = &fn->blks[body_id].insns[k];
            if (ir->kind == IR_BRANCH_INT && ir->target_blk == exit_id) {
                ir->target_blk = ext_blk_id;
            }
        }
    }

    struct a64opt_blk *body = &fn->blks[body_id];
    struct a64opt_blk nb;
    memset(&nb, 0, sizeof(nb));
    nb.succ[0] = body->succ[0];
    nb.succ[1] = body->succ[1];
    nb.reachable = body->reachable;
    nb.is_cold = body->is_cold;
    nb.ends_term = body->ends_term;

    for (uint32_t k = 0; k < body->ninsns; k++) {
        const struct a64opt_ir *ir = &body->insns[k];
        if (ir->kind == IR_DELETED) {
            continue;
        }
        uint32_t vr = 0, vw = 0;
        a64x_vregs_public(ir->word, &vr, &vw);
        if (!((vr | vw) & promoted)) {
            if (!a64opt_blk_push(&nb, ir)) {
                free(nb.insns);
                return false;
            }
            continue;
        }
        struct fp16_decoded dec;
        a64opt_decode_fp16_loop_op(ir->word, &dec);
        if (!emit_lifted_insn(&nb, ir, &dec, mode, promoted, hi_reg, vtmp, vtmp2)) {
            free(nb.insns);
            return false;
        }
    }

    free(body->insns);
    *body = nb;
    fn->stats.fp16_loops_lifted++;
    fn->stats.fp16_loop_ops_lifted += fp16_op_count;
    return true;
}

bool a64opt_lift_fp16_loops(struct a64opt_func *fn)
{
    bool lifted_any = false;
    uint32_t orig_nblks = fn->nblks;
    for (uint32_t bi = 0; bi < orig_nblks; bi++) {
        if (try_lift_loop_block(fn, bi)) {
            lifted_any = true;
            a64opt_compute_reach_and_cold(fn);
            a64opt_compute_liveness(fn);
        }
    }
    return lifted_any;
}
