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

#define CSE_SZ 128

typedef struct {
    int epoch;
    ir_op_t op;
    int s1, g1;
    int s2, g2;
    mcc_word_t imm;
    const char *label;
    int dst, dst_gen;
} cse_ent_t;

static int is_cse_op(ir_op_t op) {
    switch (op) {
        case IR_ADDR_GLOBAL: case IR_ADDR_LOCAL: case IR_ADDR_FUNC: case IR_ADDR_STR:
        case IR_ADD: case IR_SUB: case IR_MUL:
        case IR_AND: case IR_OR: case IR_XOR:
        case IR_SHL: case IR_SHR: case IR_SAR:
        case IR_NEG: case IR_NOT: case IR_FNEG:
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        case IR_ITOF: case IR_FTOI:
        case IR_FCMP_EQ: case IR_FCMP_NE: case IR_FCMP_LT: case IR_FCMP_LE:
        case IR_CMP_EQ: case IR_CMP_NE:
        case IR_CMP_LT: case IR_CMP_LE:
        case IR_CMP_ULT: case IR_CMP_ULE:
            return 1;
        default:
            return 0;
    }
}

static unsigned int cse_hash(ir_op_t op, int s1, int g1, int s2, int g2,
                             mcc_word_t imm, const char *label) {
    unsigned int h = (unsigned int)op * 2654435761U;
    h ^= (unsigned int)(s1 + 17) * 40503U;
    h ^= (unsigned int)(g1 + 3) * 12289U;
    h ^= (unsigned int)(s2 + 31) * 24593U;
    h ^= (unsigned int)(g2 + 7) * 49157U;
    h ^= (unsigned int)((mcc_uword_t)imm ^ ((mcc_uword_t)imm >> 16));
    if (label) {
        for (int i = 0; label[i]; i++) h = h * 33U + (unsigned char)label[i];
    }
    return h & (CSE_SZ - 1);
}

static ir_bb_t *resolve_jmp_target(ir_bb_t *bb, int max_hops) {
    int hops = 0;
    while (bb && hops < max_hops) {
        ir_inst_t *first = bb->head;
        while (first && first->op == IR_NOP) first = first->next;
        if (first && first->op == IR_JMP && first->bb1 && first->bb1 != bb) {
            bb = first->bb1;
            hops++;
        } else {
            break;
        }
    }
    return bb;
}

static int cse_lookup_or_insert(cse_ent_t *tab, int bb_epoch, ir_op_t op,
                                int s1, int g1, int s2, int g2,
                                mcc_word_t imm, const char *label,
                                const int *val_gen, int nv,
                                int *hit_dst_out) {
    unsigned int idx = cse_hash(op, s1, g1, s2, g2, imm, label);
    for (int p = 0; p < CSE_SZ; p++) {
        cse_ent_t *e = &tab[(idx + (unsigned int)p) & (CSE_SZ - 1)];
        if (e->epoch != bb_epoch) break;
        if (e->op == op && e->s1 == s1 && e->g1 == g1 && e->s2 == s2 && e->g2 == g2 &&
            e->imm == imm &&
            ((e->label == NULL && label == NULL) ||
             (e->label && label && strcmp(e->label, label) == 0))) {
            if (e->dst >= 0 && e->dst < nv && val_gen[e->dst] == e->dst_gen) {
                *hit_dst_out = e->dst;
                return 1;
            }
        }
    }
    return 0;
}

static void cse_insert(cse_ent_t *tab, int bb_epoch, ir_op_t op,
                       int s1, int g1, int s2, int g2,
                       mcc_word_t imm, const char *label,
                       int dst, int dst_gen) {
    unsigned int idx = cse_hash(op, s1, g1, s2, g2, imm, label);
    for (int p = 0; p < CSE_SZ; p++) {
        cse_ent_t *e = &tab[(idx + (unsigned int)p) & (CSE_SZ - 1)];
        if (e->epoch != bb_epoch) {
            e->epoch = bb_epoch;
            e->op = op;
            e->s1 = s1; e->g1 = g1;
            e->s2 = s2; e->g2 = g2;
            e->imm = imm;
            e->label = label;
            e->dst = dst;
            e->dst_gen = dst_gen;
            return;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Leaf static/inline function inlining                                       */
/* -------------------------------------------------------------------------- */
static int is_inline_eligible(ir_func_t *fn, int *inst_cnt_out) {
    if (!fn || (!fn->is_static && !fn->is_inline) || fn->is_variadic) return 0;
    if (fn->pinned_words != 0 || !fn->entry) return 0;
    for (int p = 0; p < fn->nparams; p++) {
        if (!fn->param_vregs || fn->param_vregs[p] < 0) return 0;
    }
    int max_insts = fn->is_inline ? 24 : 16;
    int cnt = 0;
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;
            if (in->op == IR_ASM || in->op == IR_CALL ||
                in->op == IR_ADDR_LOCAL || in->op == IR_LOAD_FP || in->op == IR_STORE_FP ||
                in->op == IR_DIV || in->op == IR_UDIV || in->op == IR_MOD || in->op == IR_UMOD ||
                in->op == IR_FADD || in->op == IR_FSUB || in->op == IR_FMUL || in->op == IR_FDIV ||
                in->op == IR_ITOF || in->op == IR_FTOI ||
                in->op == IR_FCMP_EQ || in->op == IR_FCMP_NE ||
                in->op == IR_FCMP_LT || in->op == IR_FCMP_LE) {
                return 0;
            }
            cnt++;
            if (cnt > max_insts) return 0;
        }
    }
    if (cnt == 0) return 0;
    if (inst_cnt_out) *inst_cnt_out = cnt;
    return 1;
}

static int is_single_bb_callee(ir_func_t *fn) {
    if (fn->nbbs != 1 || !fn->entry) return 0;
    for (ir_inst_t *in = fn->entry->head; in; in = in->next) {
        if (in->op == IR_NOP) continue;
        if (in->op == IR_JMP || in->op == IR_BR) return 0;
        if (in->op == IR_RET) {
            ir_inst_t *p = in->next;
            while (p && p->op == IR_NOP) p = p->next;
            if (p != NULL) return 0;
        }
    }
    return 1;
}

static ir_inst_t *clone_inst(mcc_arena_t *arena, ir_inst_t *src, const int *vmap, int nv) {
    ir_inst_t *ni = arena_alloc(arena, sizeof(ir_inst_t));
    *ni = *src;
    ni->prev = NULL;
    ni->next = NULL;
    ni->bb1 = NULL;
    ni->bb2 = NULL;
    ni->args = NULL;
    ni->nargs = 0;
    if (ni->dst >= 0 && ni->dst < nv) ni->dst = vmap[ni->dst];
    if (ni->src1 >= 0 && ni->src1 < nv) ni->src1 = vmap[ni->src1];
    if (ni->src2 >= 0 && ni->src2 < nv) ni->src2 = vmap[ni->src2];
    return ni;
}

static void bb_append(ir_bb_t *bb, ir_inst_t *ni) {
    ni->prev = bb->tail;
    ni->next = NULL;
    if (bb->tail) bb->tail->next = ni;
    else bb->head = ni;
    bb->tail = ni;
}

static void bb_insert_before(ir_bb_t *bb, ir_inst_t *pos, ir_inst_t *ni) {
    ni->next = pos;
    ni->prev = pos->prev;
    if (pos->prev) pos->prev->next = ni;
    else bb->head = ni;
    pos->prev = ni;
}

static void renumber_bbs(ir_func_t *fn) {
    int id = 0;
    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) bb->id = id++;
    fn->nbbs = id;
}

void ir_inline_program(mcc_arena_t *arena, ir_prog_t *prog) {
    if (!prog || mcc_target.opt_level < 2) return;

    for (ir_func_t *caller = prog->funcs; caller; caller = caller->next) {
        if (caller->nvregs >= 1500) continue;
        int inlines_done = 0;

        for (ir_bb_t *bb = caller->bbs; bb && inlines_done < 24 && caller->nvregs < 1500; bb = bb->next) {
            for (ir_inst_t *in = bb->head; in && inlines_done < 24 && caller->nvregs < 1500; ) {
                ir_inst_t *nxt = in->next;
                if (in->op != IR_CALL || !in->label) {
                    in = nxt;
                    continue;
                }
                ir_func_t *callee = NULL;
                for (ir_func_t *f = prog->funcs; f; f = f->next) {
                    if (f != caller && strcmp(f->name, in->label) == 0) { callee = f; break; }
                }
                if (!callee || in->nargs != callee->nparams || !is_inline_eligible(callee, NULL)) {
                    in = nxt;
                    continue;
                }

                int cnv = callee->nvregs;
                int *vmap = (cnv > 0) ? mcc_malloc((size_t)cnv * sizeof(int)) : NULL;
                for (int v = 0; v < cnv; v++) vmap[v] = caller->nvregs++;

                if (is_single_bb_callee(callee)) {
                    /* Fast path: splice straight into caller BB */
                    for (ir_inst_t *ci = callee->entry->head; ci; ci = ci->next) {
                        if (ci->op == IR_NOP) continue;
                        if (ci->op == IR_PARAM) {
                            int pi = -1;
                            for (int p = 0; p < callee->nparams; p++) {
                                if (callee->param_vregs[p] == ci->dst) { pi = p; break; }
                            }
                            if (pi >= 0) {
                                ir_inst_t *mv = arena_alloc(arena, sizeof(ir_inst_t));
                                mv->op = IR_MOV;
                                mv->dst = vmap[ci->dst];
                                mv->src1 = in->args[pi];
                                mv->src2 = -1;
                                bb_insert_before(bb, in, mv);
                            }
                            continue;
                        }
                        if (ci->op == IR_RET) {
                            if (in->dst >= 0 && ci->src1 >= 0 && ci->src1 < cnv) {
                                ir_inst_t *mv = arena_alloc(arena, sizeof(ir_inst_t));
                                mv->op = IR_MOV;
                                mv->dst = in->dst;
                                mv->src1 = vmap[ci->src1];
                                mv->src2 = -1;
                                bb_insert_before(bb, in, mv);
                            }
                            continue;
                        }
                        ir_inst_t *ni = clone_inst(arena, ci, vmap, cnv);
                        bb_insert_before(bb, in, ni);
                    }
                    in->op = IR_NOP;
                    in->dst = -1;
                    in->src1 = -1;
                    in->src2 = -1;
                    in->args = NULL;
                    in->nargs = 0;
                    in->label = NULL;
                    if (vmap) free(vmap);
                    inlines_done++;
                    in = nxt;
                    continue;
                }

                /* General multi-BB leaf inline */
                int cnb = callee->nbbs;
                ir_bb_t **bbmap = mcc_malloc((size_t)cnb * sizeof(ir_bb_t *));
                for (int i = 0; i < cnb; i++) {
                    bbmap[i] = arena_alloc(arena, sizeof(ir_bb_t));
                    bbmap[i]->id = i;
                }
                ir_bb_t *cont_bb = arena_alloc(arena, sizeof(ir_bb_t));
                cont_bb->head = nxt;
                cont_bb->tail = (nxt) ? bb->tail : NULL;
                if (nxt) nxt->prev = NULL;
                cont_bb->next = bb->next;

                for (ir_bb_t *cb = callee->bbs; cb; cb = cb->next) {
                    ir_bb_t *nb_dst = bbmap[cb->id];
                    for (ir_inst_t *ci = cb->head; ci; ci = ci->next) {
                        if (ci->op == IR_NOP) continue;
                        if (ci->op == IR_PARAM) {
                            int pi = -1;
                            for (int p = 0; p < callee->nparams; p++) {
                                if (callee->param_vregs[p] == ci->dst) { pi = p; break; }
                            }
                            if (pi >= 0) {
                                ir_inst_t *mv = arena_alloc(arena, sizeof(ir_inst_t));
                                mv->op = IR_MOV;
                                mv->dst = vmap[ci->dst];
                                mv->src1 = in->args[pi];
                                mv->src2 = -1;
                                bb_append(nb_dst, mv);
                            }
                            continue;
                        }
                        if (ci->op == IR_RET) {
                            if (in->dst >= 0 && ci->src1 >= 0 && ci->src1 < cnv) {
                                ir_inst_t *mv = arena_alloc(arena, sizeof(ir_inst_t));
                                mv->op = IR_MOV;
                                mv->dst = in->dst;
                                mv->src1 = vmap[ci->src1];
                                mv->src2 = -1;
                                bb_append(nb_dst, mv);
                            }
                            ir_inst_t *jmp = arena_alloc(arena, sizeof(ir_inst_t));
                            jmp->op = IR_JMP;
                            jmp->dst = -1; jmp->src1 = -1; jmp->src2 = -1;
                            jmp->bb1 = cont_bb;
                            bb_append(nb_dst, jmp);
                            continue;
                        }
                        ir_inst_t *ni = clone_inst(arena, ci, vmap, cnv);
                        if (ci->bb1 && ci->bb1->id >= 0 && ci->bb1->id < cnb) ni->bb1 = bbmap[ci->bb1->id];
                        if (ci->bb2 && ci->bb2->id >= 0 && ci->bb2->id < cnb) ni->bb2 = bbmap[ci->bb2->id];
                        bb_append(nb_dst, ni);
                    }
                }

                /* Replace call instruction with JMP to inlined entry, truncate caller BB */
                in->op = IR_JMP;
                in->dst = -1; in->src1 = -1; in->src2 = -1;
                in->args = NULL; in->nargs = 0; in->label = NULL;
                in->bb1 = bbmap[callee->entry->id];
                in->bb2 = NULL;
                in->next = NULL;
                bb->tail = in;

                /* Splice bbmap[0..cnb-1] + cont_bb right after bb */
                ir_bb_t *cur = bb;
                for (ir_bb_t *cb = callee->bbs; cb; cb = cb->next) {
                    cur->next = bbmap[cb->id];
                    cur = bbmap[cb->id];
                }
                cur->next = cont_bb;
                renumber_bbs(caller);

                free(bbmap);
                if (vmap) free(vmap);
                inlines_done++;
                break; /* caller BB was split; loop advances to inlined BBs and cont_bb */
            }
        }
    }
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
    cse_ent_t *cse_tab = (mcc_target.opt_level >= 2) ? mcc_calloc(CSE_SZ, sizeof(cse_ent_t)) : NULL;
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
                    case IR_SHL:
                        if (mcc_target.arch == ARCH_MAYN32) {
                            mcc_uword_t m32 = (mcc_uword_t)0xFFFFFFFFUL;
                            mcc_uword_t v32 = ((mcc_uword_t)a << ((mcc_uword_t)b & 31)) & m32;
                            r = (v32 & (mcc_uword_t)0x80000000UL) ? (mcc_word_t)(v32 | ~m32) : (mcc_word_t)v32;
                        } else {
                            r = (mcc_word_t)((mcc_uword_t)a << ((mcc_uword_t)b & 63));
                        }
                        break;
                    case IR_SHR:
                        if (mcc_target.arch == ARCH_MAYN32) {
                            mcc_uword_t m32 = (mcc_uword_t)0xFFFFFFFFUL;
                            r = (mcc_word_t)(((mcc_uword_t)a & m32) >> ((mcc_uword_t)b & 31));
                        } else {
                            r = (mcc_word_t)((mcc_uword_t)a >> ((mcc_uword_t)b & 63));
                        }
                        break;
                    case IR_SAR:
                        if (mcc_target.arch == ARCH_MAYN32) {
                            mcc_uword_t m32 = (mcc_uword_t)0xFFFFFFFFUL;
                            mcc_uword_t v32 = (mcc_uword_t)a & m32;
                            mcc_word_t s32 = (v32 & (mcc_uword_t)0x80000000UL) ? (mcc_word_t)(v32 | ~m32) : (mcc_word_t)v32;
                            r = s32 >> ((mcc_uword_t)b & 31);
                        } else {
                            r = a >> ((mcc_uword_t)b & 63);
                        }
                        break;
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
                        if (noff >= min_off && noff <= max_off) {
                            int rg = val_gen[rb];
                            kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                            base_of[in->dst] = rb;
                            off_of[in->dst] = noff;
                            base_epoch[in->dst] = bb_epoch;
                            base_src_gen[in->dst] = rg;
                            continue;
                        }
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

            /* Local CSE (value numbering) for pure expressions */
            if (cse_tab && in->dst >= 0 && in->dst < nv && is_cse_op(in->op)) {
                int s1 = in->src1;
                int s2 = in->src2;
                int g1 = (s1 >= 0 && s1 < nv) ? val_gen[s1] : -1;
                int g2 = (s2 >= 0 && s2 < nv) ? val_gen[s2] : -1;
                int hit_dst = -1;
                if (cse_lookup_or_insert(cse_tab, bb_epoch, in->op, s1, g1, s2, g2,
                                         in->imm, in->label, val_gen, nv, &hit_dst) &&
                    hit_dst != in->dst) {
                    in->op = IR_MOV;
                    in->src1 = hit_dst;
                    in->src2 = -1;
                    in->imm = 0;
                    in->label = NULL;
                    int hg = val_gen[hit_dst];
                    kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                    copy_of[in->dst] = hit_dst;
                    copy_epoch[in->dst] = bb_epoch;
                    copy_src_gen[in->dst] = hg;
                    continue;
                }
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
                if (in->dst != s1 && in->dst != s2) {
                    cse_insert(cse_tab, bb_epoch, in->op, s1, g1, s2, g2,
                               in->imm, in->label, in->dst, val_gen[in->dst]);
                }
                continue;
            }

            if (in->dst >= 0) {
                kill_vreg(val_gen, const_epoch, copy_epoch, base_epoch, loc_epoch, nv, in->dst);
            }
        }
    }
    if (cse_tab) free(cse_tab);

    /* Pass 2: Jump threading, degenerate branch folding & unreachable BB compaction */
    if (fn->entry) {
        int max_hops = fn->nbbs + 1;
        fn->entry = resolve_jmp_target(fn->entry, max_hops);
        for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
            for (ir_inst_t *in = bb->head; in; in = in->next) {
                if (in->op == IR_JMP && in->bb1) {
                    in->bb1 = resolve_jmp_target(in->bb1, max_hops);
                } else if (in->op == IR_BR) {
                    if (in->bb1) in->bb1 = resolve_jmp_target(in->bb1, max_hops);
                    if (in->bb2) in->bb2 = resolve_jmp_target(in->bb2, max_hops);
                    if (in->bb1 && in->bb1 == in->bb2) {
                        in->op = IR_JMP;
                        in->bb2 = NULL;
                        in->src1 = -1;
                    }
                }
            }
        }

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
        ir_bb_t *prev_bb = NULL;
        ir_bb_t *bb = fn->bbs;
        while (bb) {
            ir_bb_t *next_bb = bb->next;
            if (!bb->visited) {
                if (prev_bb) prev_bb->next = next_bb;
                else fn->bbs = next_bb;
            } else {
                prev_bb = bb;
            }
            bb = next_bb;
        }
        renumber_bbs(fn);
    }

    /* Pass 3: Fixpoint dead code elimination (pure unused vregs) */
    int *uses = mcc_calloc((size_t)nv, sizeof(int));
    int *defs = mcc_calloc((size_t)nv, sizeof(int));
    for (int iter = 0; iter < 4; iter++) {
        memset(uses, 0, (size_t)nv * sizeof(int));
        memset(defs, 0, (size_t)nv * sizeof(int));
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
        int dce_changed = 0;
        for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
            for (ir_inst_t *in = bb->head; in; in = in->next) {
                if (in->op == IR_NOP) continue;
                if (in->dst >= 0 && in->dst < nv && uses[in->dst] == 0 && !in->is_volatile &&
                    in->op != IR_CALL && in->op != IR_STORE && in->op != IR_LOAD &&
                    in->op != IR_LOAD_FP && in->op != IR_STORE_FP &&
                    in->op != IR_ASM && in->op != IR_RET && in->op != IR_JMP && in->op != IR_BR) {
                    in->op = IR_NOP;
                    dce_changed = 1;
                }
            }
        }
        if (!dce_changed) break;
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
