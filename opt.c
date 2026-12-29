/*
 * opt.c — Middle-end IR Optimizations for mcc
 */
#include "ir.h"

static int is_pow2_val(mcc_uword_t x, int *shift_out) {
    if (x == 0 || (x & (x - 1)) != 0) return 0;
    int sh = 0;
    while ((x & 1) == 0) { x >>= 1; sh++; }
    if (shift_out) *shift_out = sh;
    return 1;
}

static void kill_vreg(int *val_gen, int *const_epoch, int *copy_epoch,
                      int *base_epoch, int *loc_epoch, int nv, int dst) {
    if (dst < 0 || dst >= nv) return;
    val_gen[dst]++;
    const_epoch[dst] = 0;
    copy_epoch[dst] = 0;
    base_epoch[dst] = 0;
    loc_epoch[dst] = 0;
}

static int resolve_copy(const int *copy_of, const int *copy_epoch, const int *copy_src_gen,
                        const int *val_gen, int bb_epoch, int nv, int v) {
    if (v >= 0 && v < nv && copy_epoch[v] == bb_epoch) {
        int s = copy_of[v];
        if (s >= 0 && s < nv && copy_src_gen[v] == val_gen[s]) {
            return s;
        }
    }
    return v;
}

void ir_optimize_func(mcc_arena_t *arena, ir_func_t *fn) {
    if (!fn || fn->nvregs == 0) return;

    int nv = fn->nvregs;
    fn->vreg_is_imm = arena_alloc(arena, (size_t)nv * sizeof(int));
    fn->vreg_imm_val = arena_alloc(arena, (size_t)nv * sizeof(mcc_word_t));

    if (mcc_target.opt_level <= 0) return;

    int *const_epoch  = mcc_calloc((size_t)nv, sizeof(int));
    mcc_word_t *const_val = mcc_calloc((size_t)nv, sizeof(mcc_word_t));
    int *copy_of      = mcc_calloc((size_t)nv, sizeof(int));
    int *copy_epoch   = mcc_calloc((size_t)nv, sizeof(int));
    int *copy_src_gen = mcc_calloc((size_t)nv, sizeof(int));
    int *val_gen      = mcc_calloc((size_t)nv, sizeof(int));
    int *base_of      = mcc_calloc((size_t)nv, sizeof(int));
    mcc_word_t *off_of = mcc_calloc((size_t)nv, sizeof(mcc_word_t));
    int *base_epoch   = mcc_calloc((size_t)nv, sizeof(int));
    int *base_src_gen = mcc_calloc((size_t)nv, sizeof(int));
    mcc_word_t *loc_off = mcc_calloc((size_t)nv, sizeof(mcc_word_t));
    int *loc_epoch    = mcc_calloc((size_t)nv, sizeof(int));
    int is32 = (mcc_target.arch == ARCH_MAYN32);
    mcc_word_t min_off = is32 ? (mcc_word_t)-2048 : (mcc_word_t)-8388608;
    mcc_word_t max_off = is32 ? (mcc_word_t)2047  : (mcc_word_t)8388607;
    int bb_epoch = 0;

    /* Pass 1: Local constant folding, algebraic identities, base+off folding, copy prop */
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        bb_epoch++;

        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;

            in->src1 = resolve_copy(copy_of, copy_epoch, copy_src_gen, val_gen, bb_epoch, nv, in->src1);
            in->src2 = resolve_copy(copy_of, copy_epoch, copy_src_gen, val_gen, bb_epoch, nv, in->src2);
            for (int i = 0; i < in->nargs; i++) {
                in->args[i] = resolve_copy(copy_of, copy_epoch, copy_src_gen, val_gen, bb_epoch, nv, in->args[i]);
            }

            if (in->op == IR_IMM && in->dst >= 0 && in->dst < nv) {
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                const_epoch[in->dst] = bb_epoch;
                const_val[in->dst] = in->imm;
                continue;
            }
            if (in->op == IR_ADDR_LOCAL && in->dst >= 0 && in->dst < nv) {
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                loc_epoch[in->dst] = bb_epoch;
                loc_off[in->dst] = in->imm;
                continue;
            }
            if (in->op == IR_LOAD && in->src1 >= 0 && in->src1 < nv) {
                if (loc_epoch[in->src1] == bb_epoch) {
                    mcc_word_t noff = loc_off[in->src1] + in->imm;
                    if (noff >= min_off && noff <= max_off) {
                        in->op = IR_LOAD_FP;
                        in->imm = noff;
                        in->src1 = -1;
                    }
                } else if (base_epoch[in->src1] == bb_epoch &&
                           base_src_gen[in->src1] == val_gen[base_of[in->src1]]) {
                    mcc_word_t noff = in->imm + off_of[in->src1];
                    if (noff >= min_off && noff <= max_off) {
                        in->src1 = base_of[in->src1];
                        in->imm = noff;
                    }
                }
            }
            if (in->op == IR_STORE && in->src1 >= 0 && in->src1 < nv) {
                if (loc_epoch[in->src1] == bb_epoch) {
                    mcc_word_t noff = loc_off[in->src1] + in->imm;
                    if (noff >= min_off && noff <= max_off) {
                        in->op = IR_STORE_FP;
                        in->imm = noff;
                        in->src1 = -1;
                    }
                } else if (base_epoch[in->src1] == bb_epoch &&
                           base_src_gen[in->src1] == val_gen[base_of[in->src1]]) {
                    mcc_word_t noff = in->imm + off_of[in->src1];
                    if (noff >= min_off && noff <= max_off) {
                        in->src1 = base_of[in->src1];
                        in->imm = noff;
                    }
                }
            }
            if (in->op == IR_MOV && in->dst >= 0 && in->dst < nv && in->src1 >= 0 && in->src1 < nv) {
                if (in->dst == in->src1) {
                    in->op = IR_NOP;
                    continue;
                }
                int src_is_k = (const_epoch[in->src1] == bb_epoch);
                mcc_word_t src_kv = const_val[in->src1];
                int src_g = val_gen[in->src1];
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                if (src_is_k) {
                    in->op = IR_IMM;
                    in->imm = src_kv;
                    in->src1 = -1;
                    const_epoch[in->dst] = bb_epoch;
                    const_val[in->dst] = src_kv;
                } else {
                    copy_of[in->dst] = in->src1;
                    copy_epoch[in->dst] = bb_epoch;
                    copy_src_gen[in->dst] = src_g;
                }
                continue;
            }

            /* Commutative constant canonicalization: move constant to src2 */
            if ((in->op == IR_ADD || in->op == IR_MUL || in->op == IR_AND ||
                 in->op == IR_OR  || in->op == IR_XOR ||
                 in->op == IR_CMP_EQ || in->op == IR_CMP_NE) &&
                in->src1 >= 0 && in->src1 < nv && in->src2 >= 0 && in->src2 < nv &&
                const_epoch[in->src1] == bb_epoch && const_epoch[in->src2] != bb_epoch) {
                int tmp_s = in->src1;
                in->src1 = in->src2;
                in->src2 = tmp_s;
            }

            /* Same-operand algebraic identities */
            if (in->dst >= 0 && in->dst < nv && in->src1 >= 0 && in->src1 < nv &&
                in->src1 == in->src2) {
                if (in->op == IR_SUB || in->op == IR_XOR ||
                    in->op == IR_CMP_NE || in->op == IR_CMP_LT || in->op == IR_CMP_ULT) {
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = 0; in->src1 = -1; in->src2 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = 0;
                    continue;
                }
                if (in->op == IR_CMP_EQ || in->op == IR_CMP_LE || in->op == IR_CMP_ULE) {
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = 1; in->src1 = -1; in->src2 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = 1;
                    continue;
                }
                if (in->op == IR_AND || in->op == IR_OR) {
                    if (in->dst == in->src1) {
                        in->op = IR_NOP;
                        continue;
                    }
                    int src_g = val_gen[in->src1];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_MOV; in->src2 = -1;
                    copy_of[in->dst] = in->src1;
                    copy_epoch[in->dst] = bb_epoch;
                    copy_src_gen[in->dst] = src_g;
                    continue;
                }
            }

            /* Constant branch folding */
            if (in->op == IR_BR && in->src1 >= 0 && in->src1 < nv && const_epoch[in->src1] == bb_epoch) {
                ir_bb_t *target = const_val[in->src1] ? in->bb1 : in->bb2;
                in->op = IR_JMP;
                in->bb1 = target;
                in->bb2 = NULL;
                in->src1 = -1;
                continue;
            }

            /* Unary constant folding */
            if (in->dst >= 0 && in->dst < nv && in->src1 >= 0 && in->src1 < nv &&
                in->src2 < 0 && const_epoch[in->src1] == bb_epoch) {
                if (in->op == IR_NEG) {
                    mcc_word_t r = -const_val[in->src1];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = r; in->src1 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = r;
                    continue;
                }
                if (in->op == IR_NOT) {
                    mcc_word_t r = ~const_val[in->src1];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = r; in->src1 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = r;
                    continue;
                }
            }

            /* Binary constant folding */
            if (in->dst >= 0 && in->dst < nv && in->src1 >= 0 && in->src1 < nv &&
                in->src2 >= 0 && in->src2 < nv &&
                const_epoch[in->src1] == bb_epoch && const_epoch[in->src2] == bb_epoch) {
                mcc_word_t a = const_val[in->src1];
                mcc_word_t b = const_val[in->src2];
                mcc_word_t r = 0;
                int folded = 1;
                switch (in->op) {
                    case IR_ADD: r = a + b; break;
                    case IR_SUB: r = a - b; break;
                    case IR_MUL: r = a * b; break;
                    case IR_DIV:
                        if (b) {
#ifdef __MAYN__
                            r = (mcc_word_t)u_sdiv((int)a, (int)b);
#else
                            r = a / b;
#endif
                        } else folded = 0;
                        break;
                    case IR_MOD:
                        if (b) {
#ifdef __MAYN__
                            r = (mcc_word_t)u_smod((int)a, (int)b);
#else
                            r = a % b;
#endif
                        } else folded = 0;
                        break;
                    case IR_SHL: r = (mcc_word_t)((mcc_uword_t)a << b); break;
                    case IR_SHR: r = (mcc_word_t)((mcc_uword_t)a >> b); break;
                    case IR_SAR: r = a >> b; break;
                    case IR_AND: r = a & b; break;
                    case IR_OR:  r = a | b; break;
                    case IR_XOR: r = a ^ b; break;
                    case IR_CMP_EQ: r = (a == b) ? 1 : 0; break;
                    case IR_CMP_NE: r = (a != b) ? 1 : 0; break;
                    case IR_CMP_LT: r = (a < b) ? 1 : 0; break;
                    case IR_CMP_LE: r = (a <= b) ? 1 : 0; break;
                    case IR_CMP_ULT: r = ((mcc_uword_t)a < (mcc_uword_t)b) ? 1 : 0; break;
                    case IR_CMP_ULE: r = ((mcc_uword_t)a <= (mcc_uword_t)b) ? 1 : 0; break;
                    default: folded = 0; break;
                }
                if (folded) {
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = r; in->src1 = -1; in->src2 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = r;
                    continue;
                }
            }

            /* Algebraic identities & base+offset tracking when src2 is const */
            if (in->dst >= 0 && in->dst < nv && in->src1 >= 0 && in->src1 < nv &&
                in->src2 >= 0 && in->src2 < nv && const_epoch[in->src2] == bb_epoch) {
                mcc_word_t b = const_val[in->src2];
                int sh = 0;
                if ((in->op == IR_ADD || in->op == IR_SUB || in->op == IR_OR ||
                     in->op == IR_XOR || in->op == IR_SHL || in->op == IR_SHR || in->op == IR_SAR) && b == 0) {
                    if (in->dst == in->src1) {
                        in->op = IR_NOP;
                        continue;
                    }
                    int src_g = val_gen[in->src1];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_MOV; in->src2 = -1;
                    copy_of[in->dst] = in->src1;
                    copy_epoch[in->dst] = bb_epoch;
                    copy_src_gen[in->dst] = src_g;
                    continue;
                }
                if (in->op == IR_MUL && b == 1) {
                    if (in->dst == in->src1) {
                        in->op = IR_NOP;
                        continue;
                    }
                    int src_g = val_gen[in->src1];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_MOV; in->src2 = -1;
                    copy_of[in->dst] = in->src1;
                    copy_epoch[in->dst] = bb_epoch;
                    copy_src_gen[in->dst] = src_g;
                    continue;
                }
                if ((in->op == IR_MUL || in->op == IR_AND) && b == 0) {
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    in->op = IR_IMM; in->imm = 0; in->src1 = -1; in->src2 = -1;
                    const_epoch[in->dst] = bb_epoch; const_val[in->dst] = 0;
                    continue;
                }
                if ((in->op == IR_ADD || in->op == IR_SUB) && b != 0) {
                    mcc_word_t delta = (in->op == IR_ADD) ? b : -b;
                    if (loc_epoch[in->src1] == bb_epoch) {
                        mcc_word_t noff = loc_off[in->src1] + delta;
                        kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                        loc_epoch[in->dst] = bb_epoch;
                        loc_off[in->dst] = noff;
                        continue;
                    }
                    if (base_epoch[in->src1] == bb_epoch &&
                        base_src_gen[in->src1] == val_gen[base_of[in->src1]]) {
                        int rb = base_of[in->src1];
                        mcc_word_t noff = off_of[in->src1] + delta;
                        int rg = val_gen[rb];
                        kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                        base_of[in->dst] = rb;
                        off_of[in->dst] = noff;
                        base_epoch[in->dst] = bb_epoch;
                        base_src_gen[in->dst] = rg;
                        continue;
                    }
                    int rb = in->src1;
                    int rg = val_gen[rb];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    base_of[in->dst] = rb;
                    off_of[in->dst] = delta;
                    base_epoch[in->dst] = bb_epoch;
                    base_src_gen[in->dst] = rg;
                    continue;
                }
                if (mcc_target.opt_level >= 2 && in->op == IR_MUL && b > 1 && is_pow2_val((mcc_uword_t)b, &sh)) {
                    /* Handled directly in codegen without allocating a new vreg */
                    (void)sh;
                }
            }

            if (in->dst >= 0) {
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
            }
        }
    }

    /* Pass 2: Unreachable basic block elimination (BFS from entry) */
    if (fn->entry) {
        for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) bb->visited = 0;
        ir_bb_t **q = mcc_calloc((size_t)fn->nbbs + 1, sizeof(ir_bb_t *));
        int qh = 0, qt = 0;
        fn->entry->visited = 1;
        q[qt++] = fn->entry;
        while (qh < qt) {
            ir_bb_t *bb = q[qh++];
            for (ir_inst_t *in = bb->head; in; in = in->next) {
                if (in->op == IR_JMP && in->bb1 && !in->bb1->visited) {
                    in->bb1->visited = 1; q[qt++] = in->bb1;
                } else if (in->op == IR_BR) {
                    if (in->bb1 && !in->bb1->visited) { in->bb1->visited = 1; q[qt++] = in->bb1; }
                    if (in->bb2 && !in->bb2->visited) { in->bb2->visited = 1; q[qt++] = in->bb2; }
                }
            }
        }
        free(q);
        for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
            if (!bb->visited) {
                for (ir_inst_t *in = bb->head; in; in = in->next) in->op = IR_NOP;
            }
        }
    }

    /* Pass 3: Dead code elimination (pure unused vregs) */
    int *uses = mcc_calloc((size_t)nv, sizeof(int));
    int *defs = mcc_calloc((size_t)nv, sizeof(int));
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            if (in->dst >= 0 && in->dst < nv) defs[in->dst]++;
            if (in->src1 >= 0 && in->src1 < nv) uses[in->src1]++;
            if (in->src2 >= 0 && in->src2 < nv) uses[in->src2]++;
            for (int i = 0; i < in->nargs; i++) {
                if (in->args[i] >= 0 && in->args[i] < nv) uses[in->args[i]]++;
            }
        }
    }
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            if (in->dst >= 0 && in->dst < nv && uses[in->dst] == 0 &&
                in->op != IR_CALL && in->op != IR_STORE && in->op != IR_LOAD &&
                in->op != IR_LOAD_FP && in->op != IR_STORE_FP &&
                in->op != IR_ASM && in->op != IR_RET && in->op != IR_JMP && in->op != IR_BR) {
                in->op = IR_NOP;
            }
        }
    }

    /* Pass 3b: Coalesce single-use def immediately followed by IR_MOV */
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP || in->op == IR_STORE || in->op == IR_STORE_FP ||
                in->op == IR_JMP || in->op == IR_BR || in->op == IR_RET || in->op == IR_ASM) continue;
            if (in->dst >= 0 && in->dst < nv && defs[in->dst] == 1 && uses[in->dst] == 1) {
                ir_inst_t *nxt = in->next;
                while (nxt && nxt->op == IR_NOP) nxt = nxt->next;
                if (nxt && nxt->op == IR_MOV && nxt->src1 == in->dst &&
                    nxt->dst >= 0 && nxt->dst < nv) {
                    in->dst = nxt->dst;
                    nxt->op = IR_NOP;
                }
            }
        }
    }

    /* Pass 4: Tag single-def, single-use local IR_IMM vregs for immediate folding in codegen */
    memset(uses, 0, (size_t)nv * sizeof(int));
    memset(defs, 0, (size_t)nv * sizeof(int));
    int *def_bb = mcc_malloc((size_t)nv * sizeof(int));
    int *def_bb_any = mcc_malloc((size_t)nv * sizeof(int));
    int *use_bb = mcc_malloc((size_t)nv * sizeof(int));
    for (int i = 0; i < nv; i++) { def_bb[i] = -1; def_bb_any[i] = -1; use_bb[i] = -1; }

    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            if (in->dst >= 0 && in->dst < nv) {
                defs[in->dst]++;
                def_bb_any[in->dst] = bb->id;
                if (in->op == IR_IMM) {
                    def_bb[in->dst] = bb->id;
                    fn->vreg_imm_val[in->dst] = in->imm;
                } else {
                    def_bb[in->dst] = -2;
                }
            }
            if (in->src1 >= 0 && in->src1 < nv) { uses[in->src1]++; use_bb[in->src1] = bb->id; }
            if (in->src2 >= 0 && in->src2 < nv) { uses[in->src2]++; use_bb[in->src2] = bb->id; }
            for (int i = 0; i < in->nargs; i++) {
                int av = in->args[i];
                if (av >= 0 && av < nv) { uses[av]++; use_bb[av] = bb->id; }
            }
        }
    }
    fn->vreg_uses = arena_alloc(arena, (size_t)nv * sizeof(int));
    memcpy(fn->vreg_uses, uses, (size_t)nv * sizeof(int));
    fn->vreg_param_off = arena_alloc(arena, (size_t)nv * sizeof(int));
    fn->vreg_single_local = arena_alloc(arena, (size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) {
        if (defs[v] == 1 && uses[v] == 1) {
            if (def_bb[v] >= 0 && def_bb[v] == use_bb[v]) {
                fn->vreg_is_imm[v] = 1;
            } else if (def_bb_any[v] >= 0 && def_bb_any[v] == use_bb[v]) {
                fn->vreg_single_local[v] = 1;
            }
        }
    }
    if (!fn->is_variadic) {
        for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
            for (ir_inst_t *in = bb->head; in; in = in->next) {
                if (in->op == IR_PARAM && in->dst >= 0 && in->dst < nv &&
                    defs[in->dst] == 1 && in->imm > 0) {
                    fn->vreg_param_off[in->dst] = (int)in->imm;
                    fn->vreg_is_imm[in->dst] = 0;
                    fn->vreg_single_local[in->dst] = 0;
                    in->op = IR_NOP;
                }
            }
        }
    }

    free(const_epoch);
    free(const_val);
    free(copy_of);
    free(copy_epoch);
    free(copy_src_gen);
    free(val_gen);
    free(base_of);
    free(off_of);
    free(base_epoch);
    free(base_src_gen);
    free(loc_off);
    free(loc_epoch);
    free(uses);
    free(defs);
    free(def_bb);
    free(def_bb_any);
    free(use_bb);
}
