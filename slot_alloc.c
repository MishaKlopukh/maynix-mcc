/*
 * slot_alloc.c — Sound CFG-Liveness Linear-Scan Slot Allocator for MAYN
 *
 * MAYN has no GPR file: virtual registers are colored into FP-relative stack
 * slots below pinned locals (`FP - (pinned_words + 1 + slot)`).
 * Single-use immediates tagged by opt.c get slot 0 (folded directly).
 *
 * Uses O(nb * nv / 32) iterative backward liveness + O(nv log nv) Shell sort
 * linear-scan interval coloring, so even very large functions get full slot
 * reuse without O(nv^2) adjacency-matrix blowup.
 */
#include "ir.h"

static void bs_set(unsigned int *bs, int idx) {
    bs[idx >> 5] |= (1U << (idx & 31));
}

static int bs_test(const unsigned int *bs, int idx) {
    return (bs[idx >> 5] & (1U << (idx & 31))) != 0;
}

static int is_folded_imm(ir_func_t *fn, int v) {
    if (v < 0 || v >= fn->nvregs) return 0;
    if (fn->vreg_is_imm && fn->vreg_is_imm[v]) return 1;
    if (fn->vreg_param_off && fn->vreg_param_off[v] > 0) return 1;
    return 0;
}

static int sa_is_emitted(ir_func_t *fn, ir_inst_t *in) {
    if (in->op == IR_NOP) return 0;
    if (in->op == IR_IMM && is_folded_imm(fn, in->dst)) return 0;
    return 1;
}

static int sa_has_later(ir_func_t *fn, ir_bb_t *bb, ir_inst_t *in) {
    for (ir_inst_t *p = in->next; p; p = p->next) {
        if (sa_is_emitted(fn, p)) return 1;
    }
    for (ir_bb_t *b = bb->next; b; b = b->next) {
        for (ir_inst_t *p = b->head; p; p = p->next) {
            if (sa_is_emitted(fn, p)) return 1;
        }
    }
    return 0;
}

void slot_alloc_func(mcc_arena_t *arena, ir_func_t *fn) {
    if (!fn) return;

    /* Compute frame pointer usage and RP save requirement (shared with codegen).
       In MAYN hardware, every write to REG_IP overwrites REG_RP with old_IP + len. */
    int has_asm = 0;
    int has_ip_write = 0;
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            if (in->op == IR_ASM) { has_asm = 1; has_ip_write = 1; }
            else if (in->op == IR_CALL || in->op == IR_DIV || in->op == IR_UDIV ||
                     in->op == IR_MOD || in->op == IR_UMOD ||
                     in->op == IR_FADD || in->op == IR_FSUB || in->op == IR_FMUL || in->op == IR_FDIV ||
                     in->op == IR_ITOF || in->op == IR_FTOI ||
                     in->op == IR_FCMP_EQ || in->op == IR_FCMP_NE ||
                     in->op == IR_FCMP_LT || in->op == IR_FCMP_LE || in->op == IR_BR) {
                has_ip_write = 1;
            } else if (in->op == IR_JMP) {
                int elided = 0;
                if (mcc_target.opt_level >= 1 && in->bb1) {
                    int any = 0;
                    for (ir_inst_t *p = in->next; p; p = p->next) {
                        if (sa_is_emitted(fn, p)) { any = 1; break; }
                    }
                    if (!any) {
                        ir_bb_t *cur = bb->next;
                        while (cur && cur != in->bb1) {
                            for (ir_inst_t *p = cur->head; p; p = p->next) {
                                if (sa_is_emitted(fn, p)) { any = 1; break; }
                            }
                            if (any) break;
                            cur = cur->next;
                        }
                        if (cur == in->bb1 && !any) elided = 1;
                    }
                }
                if (!elided) has_ip_write = 1;
            } else if (in->op == IR_RET) {
                int elided = (mcc_target.opt_level >= 1 && !sa_has_later(fn, bb, in));
                if (!elided) has_ip_write = 1;
            }
        }
    }
    fn->use_fp = (mcc_target.opt_level == 0 || fn->is_variadic || has_asm) ? 1 : 0;
    fn->save_rp = (fn->use_fp || has_ip_write) ? 1 : 0;

    int nv = fn->nvregs;
    fn->vreg_slot = arena_alloc(arena, (size_t)(nv + 1) * sizeof(int));
    fn->vreg_reg = arena_alloc(arena, (size_t)(nv + 1) * sizeof(int));
    if (nv == 0) {
        fn->frame_size = fn->pinned_words;
        return;
    }

    int nb = fn->nbbs;
    int nwords = (nv + 31) >> 5;
    if (nwords < 1) nwords = 1;

    int *bb_start = mcc_calloc((size_t)nb + 1, sizeof(int));
    int *bb_end = mcc_calloc((size_t)nb + 1, sizeof(int));
    int *iv_start = mcc_malloc((size_t)nv * sizeof(int));
    int *iv_end = mcc_malloc((size_t)nv * sizeof(int));
    int *defined = mcc_calloc((size_t)nv, sizeof(int));

    for (int v = 0; v < nv; v++) {
        iv_start[v] = 0x7fffffff;
        iv_end[v] = -1;
    }

    unsigned int *use_set = mcc_calloc((size_t)nb * (size_t)nwords, sizeof(unsigned int));
    unsigned int *def_set = mcc_calloc((size_t)nb * (size_t)nwords, sizeof(unsigned int));
    unsigned int *live_in = mcc_calloc((size_t)nb * (size_t)nwords, sizeof(unsigned int));
    unsigned int *live_out = mcc_calloc((size_t)nb * (size_t)nwords, sizeof(unsigned int));
    int *succ1 = mcc_malloc((size_t)nb * sizeof(int));
    int *succ2 = mcc_malloc((size_t)nb * sizeof(int));
    for (int b = 0; b < nb; b++) { succ1[b] = -1; succ2[b] = -1; }

    /* Linearize non-NOP instructions, record BB spans, use/def sets, successors, and raw intervals */
    int pos = 0;
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        int b = bb->id;
        unsigned int *u = use_set + (size_t)b * (size_t)nwords;
        unsigned int *d = def_set + (size_t)b * (size_t)nwords;
        int start_pos = pos + 1;
        int any = 0;

        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            pos++;
            any = 1;

            if (in->op == IR_JMP && in->bb1 && in->bb1->id < nb) {
                succ1[b] = in->bb1->id;
            } else if (in->op == IR_BR) {
                if (in->bb1 && in->bb1->id < nb) succ1[b] = in->bb1->id;
                if (in->bb2 && in->bb2->id < nb) succ2[b] = in->bb2->id;
            }

            if (in->src1 >= 0 && in->src1 < nv && !is_folded_imm(fn, in->src1)) {
                int v = in->src1;
                if (!bs_test(d, v)) bs_set(u, v);
                if (pos < iv_start[v]) iv_start[v] = pos;
                if (pos > iv_end[v]) iv_end[v] = pos;
            }
            if (in->src2 >= 0 && in->src2 < nv && !is_folded_imm(fn, in->src2)) {
                int v = in->src2;
                if (!bs_test(d, v)) bs_set(u, v);
                if (pos < iv_start[v]) iv_start[v] = pos;
                if (pos > iv_end[v]) iv_end[v] = pos;
            }
            for (int i = 0; i < in->nargs; i++) {
                int v = in->args[i];
                if (v >= 0 && v < nv && !is_folded_imm(fn, v)) {
                    if (!bs_test(d, v)) bs_set(u, v);
                    if (pos < iv_start[v]) iv_start[v] = pos;
                    if (pos > iv_end[v]) iv_end[v] = pos;
                }
            }
            if (in->dst >= 0 && in->dst < nv && !is_folded_imm(fn, in->dst)) {
                int v = in->dst;
                defined[v] = 1;
                bs_set(d, v);
                if (pos < iv_start[v]) iv_start[v] = pos;
                if (pos > iv_end[v]) iv_end[v] = pos;
            }
        }

        if (any) {
            bb_start[b] = start_pos;
            bb_end[b] = pos;
        } else {
            bb_start[b] = pos;
            bb_end[b] = pos;
        }
    }

    /* Iterative backward dataflow for live_in / live_out (reverse block order) */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int b = nb - 1; b >= 0; b--) {
            int s1 = succ1[b];
            int s2 = succ2[b];
            unsigned int *li = live_in + (size_t)b * (size_t)nwords;
            unsigned int *u = use_set + (size_t)b * (size_t)nwords;
            if (s1 < 0 && s2 < 0) {
                for (int w = 0; w < nwords; w++) {
                    if (u[w] != li[w]) { li[w] = u[w]; changed = 1; }
                }
                continue;
            }
            unsigned int *lo = live_out + (size_t)b * (size_t)nwords;
            unsigned int *d = def_set + (size_t)b * (size_t)nwords;
            unsigned int *sli1 = (s1 >= 0) ? (live_in + (size_t)s1 * (size_t)nwords) : NULL;
            unsigned int *sli2 = (s2 >= 0) ? (live_in + (size_t)s2 * (size_t)nwords) : NULL;
            for (int w = 0; w < nwords; w++) {
                unsigned int nlo = (sli1 ? sli1[w] : 0U) | (sli2 ? sli2[w] : 0U);
                if (nlo != lo[w]) { lo[w] = nlo; changed = 1; }
                unsigned int nli = u[w] | (nlo & ~d[w]);
                if (nli != li[w]) { li[w] = nli; changed = 1; }
            }
        }
    }

    /* Extend live intervals across every BB where a vreg is live_in / live_out */
    for (int b = 0; b < nb; b++) {
        unsigned int *li = live_in + (size_t)b * (size_t)nwords;
        unsigned int *lo = live_out + (size_t)b * (size_t)nwords;
        int bs = bb_start[b];
        int be = bb_end[b];
        for (int w = 0; w < nwords; w++) {
            unsigned int m = li[w] | lo[w];
            if (!m) continue;
            int base = w << 5;
            for (int bit = 0; bit < 32; bit++) {
                int v = base + bit;
                if (v >= nv) break;
                unsigned int mask = 1U << bit;
                if (li[w] & mask) {
                    if (bs < iv_start[v]) iv_start[v] = bs;
                    if (bs > iv_end[v]) iv_end[v] = bs;
                }
                if (lo[w] & mask) {
                    if (be < iv_start[v]) iv_start[v] = be;
                    if (be > iv_end[v]) iv_end[v] = be;
                }
            }
        }
    }

    /* Collect active vregs and Shell-sort by iv_start ascending */
    int *order = mcc_malloc((size_t)nv * sizeof(int));
    int nact = 0;
    for (int v = 0; v < nv; v++) {
        if (defined[v] && !is_folded_imm(fn, v) && iv_end[v] >= iv_start[v]) {
            order[nact++] = v;
        } else {
            fn->vreg_slot[v] = 0;
        }
    }

    int gap = nact >> 1;
    while (gap > 0) {
        for (int i = gap; i < nact; i++) {
            int key = order[i];
            int ks = iv_start[key];
            int j = i;
            while (j >= gap && iv_start[order[j - gap]] > ks) {
                order[j] = order[j - gap];
                j -= gap;
            }
            order[j] = key;
        }
        gap >>= 1;
    }

    /* Greedy linear-scan register + slot coloring */
    int *slot_end = mcc_malloc((size_t)(nact + 1) * sizeof(int));
    int nslots = 0;

    /* Track clobber positions for RP(1), RC(6), RB(5), RA(4) */
    int npos = pos + 1;
    unsigned char *clob = mcc_calloc((size_t)npos, 1);
    int cpos = 0;
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            cpos++;
            if (cpos >= npos) break;
            if (in->op == IR_CALL || in->op == IR_DIV || in->op == IR_UDIV ||
                in->op == IR_MOD || in->op == IR_UMOD ||
                in->op == IR_FADD || in->op == IR_FSUB || in->op == IR_FMUL || in->op == IR_FDIV ||
                in->op == IR_ITOF || in->op == IR_FTOI ||
                in->op == IR_FCMP_EQ || in->op == IR_FCMP_NE ||
                in->op == IR_FCMP_LT || in->op == IR_FCMP_LE || in->op == IR_ASM ||
                in->op == IR_BR) {
                clob[cpos] |= 15; /* clobbers RP, RC, RB, RA */
            } else if (in->op == IR_JMP) {
                clob[cpos] |= 1;  /* clobbers RP */
            } else if (in->op == IR_RET) {
                clob[cpos] |= 9;  /* clobbers RP, RA */
            } else if (in->op == IR_STORE) {
                clob[cpos] |= 4;  /* clobbers RB */
            } else if (in->op == IR_LOAD || in->op == IR_CMP_NE ||
                       in->op == IR_CMP_LE || in->op == IR_CMP_ULE) {
                clob[cpos] |= 8;  /* clobbers RA */
            } else if (in->op == IR_ADD || in->op == IR_SUB) {
                if (fn->vreg_is_imm && in->src2 >= 0 && in->src2 < nv &&
                    fn->vreg_is_imm[in->src2]) {
                    clob[cpos] |= 8;  /* immediate fast path clobbers RA */
                }
            }
        }
    }

    int reg_id[4]   = { 6, 5, 1, 4 }; /* RC, RB, RP, RA */
    int reg_mask[4] = { 2, 4, 1, 8 };
    int reg_end[4]  = { -1, -1, -1, -1 };

    for (int i = 0; i < nact; i++) {
        int v = order[i];
        int s_start = iv_start[v];
        int s_end = iv_end[v];
        int chosen_reg = 0;
        if (mcc_target.opt_level >= 1) {
            for (int r = 0; r < 4; r++) {
                if (reg_id[r] == 1 && !fn->save_rp) continue;
                if (reg_end[r] >= s_start) continue;
                int ok = 1;
                int hi = (s_end < npos) ? s_end : (npos - 1);
                for (int p = s_start; p <= hi; p++) {
                    if (clob[p] & reg_mask[r]) { ok = 0; break; }
                }
                if (ok) {
                    chosen_reg = reg_id[r];
                    reg_end[r] = s_end;
                    break;
                }
            }
        }
        if (chosen_reg > 0) {
            fn->vreg_reg[v] = chosen_reg;
            continue;
        }
        int chosen = -1;
        for (int s = 0; s < nslots; s++) {
            if (slot_end[s] < s_start) {
                chosen = s;
                slot_end[s] = s_end;
                break;
            }
        }
        if (chosen < 0) {
            chosen = nslots++;
            slot_end[chosen] = s_end;
        }
        fn->vreg_slot[v] = fn->pinned_words + chosen + 1;
    }

    fn->frame_size = fn->pinned_words + nslots;

    free(clob);

    free(bb_start);
    free(bb_end);
    free(iv_start);
    free(iv_end);
    free(defined);
    free(use_set);
    free(def_set);
    free(live_in);
    free(live_out);
    free(succ1);
    free(succ2);
    free(order);
    free(slot_end);
}
