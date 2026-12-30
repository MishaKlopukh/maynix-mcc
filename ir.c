/*
 * ir.c — AST to 3-Address CFG IR Lowering for mcc
 */
#include "ir.h"

typedef struct label_map {
    const char *name;
    ir_bb_t *bb;
    struct label_map *next;
} label_map_t;

typedef struct case_entry {
    int is_default;
    mcc_word_t val;
    ir_bb_t *bb;
    struct case_entry *next;
} case_entry_t;

typedef struct switch_ctx {
    case_entry_t *cases;
    case_entry_t *tail;
    ir_bb_t *def_bb;
    struct switch_ctx *prev;
} switch_ctx_t;

typedef struct {
    mcc_arena_t *arena;
    ir_prog_t *prog;
    ir_func_t *fn;
    type_t *ret_ty;
    ir_bb_t *cur_bb;
    ir_bb_t *bb_tail;

    /* Break / Continue / Switch targets */
    ir_bb_t *break_bb;
    ir_bb_t *continue_bb;
    switch_ctx_t *cur_switch;

    /* Goto label map */
    label_map_t *labels;

    /* Local variable vreg mapping (non-pinned scalars) */
    int *sym_vreg;
    int max_syms;
} lower_t;

static ir_bb_t *new_bb(lower_t *l) {
    ir_bb_t *bb = arena_alloc(l->arena, sizeof(ir_bb_t));
    bb->id = l->fn->nbbs++;
    if (l->bb_tail) l->bb_tail->next = bb;
    else l->fn->bbs = bb;
    l->bb_tail = bb;
    return bb;
}

static ir_bb_t *get_label_bb(lower_t *l, const char *name) {
    for (label_map_t *m = l->labels; m; m = m->next) {
        if (strcmp(m->name, name) == 0) return m->bb;
    }
    label_map_t *m = arena_alloc(l->arena, sizeof(label_map_t));
    m->name = name;
    m->bb = new_bb(l);
    m->next = l->labels;
    l->labels = m;
    return m->bb;
}

static int new_vreg(lower_t *l) {
    return l->fn->nvregs++;
}

static ir_inst_t *emit_ir(lower_t *l, ir_op_t op, int dst, int src1, int src2) {
    ir_inst_t *in = arena_alloc(l->arena, sizeof(ir_inst_t));
    in->op = op;
    in->dst = dst;
    in->src1 = src1;
    in->src2 = src2;
    if (l->cur_bb->tail) {
        in->prev = l->cur_bb->tail;
        l->cur_bb->tail->next = in;
        l->cur_bb->tail = in;
    } else {
        l->cur_bb->head = l->cur_bb->tail = in;
    }
    return in;
}

static int bb_terminated(ir_bb_t *bb) {
    if (!bb || !bb->tail) return 0;
    ir_op_t op = bb->tail->op;
    return op == IR_JMP || op == IR_BR || op == IR_RET;
}

static const char *sym_link_name(sym_t *s) {
    return s->link_name ? s->link_name : s->name;
}

/* -------------------------------------------------------------------------- */
/* Pre-pass: mark address-taken locals (iterative, never recurses on ->next)  */
/* -------------------------------------------------------------------------- */
static void mark_addr_taken(node_t *n) {
    if (!n) return;
    switch (n->kind) {
        case ND_ADDR:
            if (n->lhs && n->lhs->kind == ND_VAR && n->lhs->sym && !n->lhs->sym->is_global) {
                n->lhs->sym->is_addr_taken = 1;
            }
            mark_addr_taken(n->lhs);
            break;
        case ND_BLOCK:
            for (node_t *st = n->body; st; st = st->next) mark_addr_taken(st);
            break;
        case ND_CALL:
            mark_addr_taken(n->lhs);
            for (node_t *a = n->args; a; a = a->next) mark_addr_taken(a);
            break;
        case ND_INIT_LIST:
            for (node_t *it = n->init_items; it; it = it->next) mark_addr_taken(it);
            break;
        default:
            mark_addr_taken(n->lhs);
            mark_addr_taken(n->rhs);
            mark_addr_taken(n->cond);
            mark_addr_taken(n->then_b);
            mark_addr_taken(n->else_b);
            mark_addr_taken(n->init);
            mark_addr_taken(n->inc);
            mark_addr_taken(n->body);
            break;
    }
}

/* -------------------------------------------------------------------------- */
/* Expression & Lvalue Lowering                                               */
/* -------------------------------------------------------------------------- */
static int lower_expr(lower_t *l, node_t *n);

static int emit_imm(lower_t *l, mcc_word_t val) {
    int d = new_vreg(l);
    emit_ir(l, IR_IMM, d, -1, -1)->imm = val;
    return d;
}

static int lower_addr(lower_t *l, node_t *n) {
    if (n->kind == ND_VAR) {
        if (n->ty && n->ty->kind == TY_FUNC) {
            int d = new_vreg(l);
            emit_ir(l, IR_ADDR_FUNC, d, -1, -1)->label = sym_link_name(n->sym);
            return d;
        }
        if (n->sym->is_global) {
            int d = new_vreg(l);
            emit_ir(l, IR_ADDR_GLOBAL, d, -1, -1)->label = sym_link_name(n->sym);
            return d;
        }
        int d = new_vreg(l);
        emit_ir(l, IR_ADDR_LOCAL, d, -1, -1)->imm = n->sym->fp_offset;
        return d;
    }
    if (n->kind == ND_DEREF) {
        return lower_expr(l, n->lhs);
    }
    if (n->kind == ND_MEMBER) {
        int base = lower_addr(l, n->lhs);
        if (n->member->offset == 0) return base;
        int off = emit_imm(l, n->member->offset);
        int d = new_vreg(l);
        emit_ir(l, IR_ADD, d, base, off);
        return d;
    }
    if (n->kind == ND_CAST) {
        return lower_addr(l, n->lhs);
    }
    mcc_die(n->file, n->line, "not an lvalue");
    return -1;
}

static void emit_copy_words(lower_t *l, int dst_addr, int src_addr, int nwords) {
    for (int i = 0; i < nwords; i++) {
        int sa = src_addr;
        int da = dst_addr;
        if (i > 0) {
            int off = emit_imm(l, i);
            sa = new_vreg(l);
            emit_ir(l, IR_ADD, sa, src_addr, off);
            int off2 = emit_imm(l, i);
            da = new_vreg(l);
            emit_ir(l, IR_ADD, da, dst_addr, off2);
        }
        int tmp = new_vreg(l);
        emit_ir(l, IR_LOAD, tmp, sa, -1);
        emit_ir(l, IR_STORE, -1, da, tmp);
    }
}

static void lower_init_list(lower_t *l, int base_addr, node_t *list) {
    int total = (list->ty && list->ty->size > 0) ? list->ty->size : 0;
    /* Zero-fill aggregate first */
    for (int i = 0; i < total; i++) {
        int da = base_addr;
        if (i > 0) {
            int off = emit_imm(l, i);
            da = new_vreg(l);
            emit_ir(l, IR_ADD, da, base_addr, off);
        }
        int z = emit_imm(l, 0);
        emit_ir(l, IR_STORE, -1, da, z);
    }
    /* Store each explicit initializer item */
    for (node_t *it = list->init_items; it; it = it->next) {
        int v = lower_expr(l, it);
        int da = base_addr;
        if (it->init_offset > 0) {
            int off = emit_imm(l, it->init_offset);
            da = new_vreg(l);
            emit_ir(l, IR_ADD, da, base_addr, off);
        }
        emit_ir(l, IR_STORE, -1, da, v);
    }
}

static ir_op_t binop_to_ir(node_kind_t k, int is_unsigned) {
    switch (k) {
        case ND_ADD: return IR_ADD;
        case ND_SUB: return IR_SUB;
        case ND_MUL: return IR_MUL;
        case ND_DIV: return is_unsigned ? IR_UDIV : IR_DIV;
        case ND_MOD: return is_unsigned ? IR_UMOD : IR_MOD;
        case ND_SHL: return IR_SHL;
        case ND_SHR: return is_unsigned ? IR_SHR : IR_SAR;
        case ND_BITAND: return IR_AND;
        case ND_BITOR: return IR_OR;
        case ND_BITXOR: return IR_XOR;
        case ND_EQ: return IR_CMP_EQ;
        case ND_NE: return IR_CMP_NE;
        case ND_LT: return is_unsigned ? IR_CMP_ULT : IR_CMP_LT;
        case ND_LE: return is_unsigned ? IR_CMP_ULE : IR_CMP_LE;
        default: return IR_ADD;
    }
}

static int lower_expr(lower_t *l, node_t *n);

static int is_bool_expr(node_t *n) {
    if (!n) return 0;
    return n->kind == ND_EQ || n->kind == ND_NE || n->kind == ND_LT ||
           n->kind == ND_LE || n->kind == ND_GT || n->kind == ND_GE ||
           n->kind == ND_NOT || n->kind == ND_LAND || n->kind == ND_LOR;
}

static void lower_cond(lower_t *l, node_t *n, ir_bb_t *true_bb, ir_bb_t *false_bb) {
    if (!n) {
        emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = false_bb;
        return;
    }
    if (n->kind == ND_LAND) {
        ir_bb_t *mid_bb = new_bb(l);
        lower_cond(l, n->lhs, mid_bb, false_bb);
        l->cur_bb = mid_bb;
        lower_cond(l, n->rhs, true_bb, false_bb);
        return;
    }
    if (n->kind == ND_LOR) {
        ir_bb_t *mid_bb = new_bb(l);
        lower_cond(l, n->lhs, true_bb, mid_bb);
        l->cur_bb = mid_bb;
        lower_cond(l, n->rhs, true_bb, false_bb);
        return;
    }
    if (n->kind == ND_NOT) {
        lower_cond(l, n->lhs, false_bb, true_bb);
        return;
    }
    int c = lower_expr(l, n);
    ir_inst_t *br = emit_ir(l, IR_BR, -1, c, -1);
    br->bb1 = true_bb;
    br->bb2 = false_bb;
}

static int coerce_vreg(lower_t *l, int v, type_t *src_ty, type_t *dst_ty) {
    int sf = ty_is_float(src_ty);
    int df = ty_is_float(dst_ty);
    if (!sf && df) {
        int d = new_vreg(l);
        if (l->prog) l->prog->uses_float = 1;
        emit_ir(l, IR_ITOF, d, v, -1);
        return d;
    }
    if (sf && !df && ty_is_int(dst_ty)) {
        int d = new_vreg(l);
        if (l->prog) l->prog->uses_float = 1;
        emit_ir(l, IR_FTOI, d, v, -1);
        return d;
    }
    return v;
}

static int lower_expr(lower_t *l, node_t *n) {
    if (!n) return -1;
    switch (n->kind) {
        case ND_NUM:
            return emit_imm(l, (mcc_word_t)n->ival);

        case ND_FLOAT:
            if (l->prog) l->prog->uses_float = 1;
            return emit_imm(l, (mcc_word_t)n->fval);

        case ND_STR: {
            int d = new_vreg(l);
            emit_ir(l, IR_ADDR_STR, d, -1, -1)->imm = n->str_id;
            return d;
        }

        case ND_VAR: {
            if (n->ty && n->ty->kind == TY_FUNC) {
                int d = new_vreg(l);
                emit_ir(l, IR_ADDR_FUNC, d, -1, -1)->label = sym_link_name(n->sym);
                return d;
            }
            if (n->ty && ty_is_aggregate(n->ty)) {
                return lower_addr(l, n);
            }
            if (!n->sym->is_global && !n->sym->is_pinned &&
                n->sym->id < l->max_syms && l->sym_vreg[n->sym->id] >= 0) {
                return l->sym_vreg[n->sym->id];
            }
            int addr = lower_addr(l, n);
            int d = new_vreg(l);
            ir_inst_t *ld = emit_ir(l, IR_LOAD, d, addr, -1);
            if ((n->ty && n->ty->is_volatile) || (n->sym && n->sym->ty && n->sym->ty->is_volatile)) ld->is_volatile = 1;
            return d;
        }

        case ND_ADDR:
            return lower_addr(l, n->lhs);

        case ND_DEREF: {
            int addr = lower_expr(l, n->lhs);
            if (n->ty && (ty_is_aggregate(n->ty) || n->ty->kind == TY_FUNC)) return addr;
            int d = new_vreg(l);
            ir_inst_t *ld = emit_ir(l, IR_LOAD, d, addr, -1);
            if (n->ty && n->ty->is_volatile) ld->is_volatile = 1;
            return d;
        }

        case ND_MEMBER: {
            int addr = lower_addr(l, n);
            if (n->ty && ty_is_aggregate(n->ty)) return addr;
            int d = new_vreg(l);
            ir_inst_t *ld = emit_ir(l, IR_LOAD, d, addr, -1);
            if (n->ty && n->ty->is_volatile) ld->is_volatile = 1;
            return d;
        }

        case ND_INIT_LIST: {
            /* Compound literal or standalone initializer (rare) */
            if (n->init_items) return lower_expr(l, n->init_items);
            return emit_imm(l, 0);
        }

        case ND_ASSIGN: {
            if (n->rhs->kind == ND_INIT_LIST) {
                int addr = lower_addr(l, n->lhs);
                lower_init_list(l, addr, n->rhs);
                return addr;
            }
            if (n->lhs->ty && ty_is_aggregate(n->lhs->ty)) {
                int dst_addr = lower_addr(l, n->lhs);
                int src_addr = lower_addr(l, n->rhs);
                emit_copy_words(l, dst_addr, src_addr, n->lhs->ty->size);
                return dst_addr;
            }
            int rhs = lower_expr(l, n->rhs);
            rhs = coerce_vreg(l, rhs, n->rhs->ty, n->lhs->ty);
            if (n->lhs->kind == ND_VAR && !n->lhs->sym->is_global && !n->lhs->sym->is_pinned &&
                n->lhs->sym->id < l->max_syms && l->sym_vreg[n->lhs->sym->id] >= 0) {
                emit_ir(l, IR_MOV, l->sym_vreg[n->lhs->sym->id], rhs, -1);
                return rhs;
            }
            int addr = lower_addr(l, n->lhs);
            ir_inst_t *st = emit_ir(l, IR_STORE, -1, addr, rhs);
            if ((n->lhs->ty && n->lhs->ty->is_volatile) ||
                (n->lhs->sym && n->lhs->sym->ty && n->lhs->sym->ty->is_volatile)) {
                st->is_volatile = 1;
            }
            return rhs;
        }

        case ND_COMPOUND_ASSIGN: {
            int is_ptr = (n->lhs->ty && n->lhs->ty->kind == TY_PTR);
            int step = (is_ptr && n->lhs->ty->base && n->lhs->ty->base->size > 1)
                       ? n->lhs->ty->base->size : 1;
            int is_u = (n->lhs->ty && n->lhs->ty->is_unsigned);
            int is_f = ty_is_float(n->lhs->ty);
            ir_op_t op = binop_to_ir(n->assign_op, is_u);
            if (is_f) {
                if (l->prog) l->prog->uses_float = 1;
                if (n->assign_op == ND_ADD) op = IR_FADD;
                else if (n->assign_op == ND_SUB) op = IR_FSUB;
                else if (n->assign_op == ND_MUL) op = IR_FMUL;
                else if (n->assign_op == ND_DIV) op = IR_FDIV;
            }

            if (n->lhs->kind == ND_VAR && !n->lhs->sym->is_global && !n->lhs->sym->is_pinned &&
                n->lhs->sym->id < l->max_syms && l->sym_vreg[n->lhs->sym->id] >= 0) {
                int v = l->sym_vreg[n->lhs->sym->id];
                int rhs = lower_expr(l, n->rhs);
                if (is_ptr && (n->assign_op == ND_ADD || n->assign_op == ND_SUB) && step > 1) {
                    int sv = emit_imm(l, step);
                    int sc = new_vreg(l);
                    emit_ir(l, IR_MUL, sc, rhs, sv);
                    rhs = sc;
                }
                int res = new_vreg(l);
                if (is_f) rhs = coerce_vreg(l, rhs, n->rhs->ty, ty_float());
                emit_ir(l, op, res, v, rhs);
                emit_ir(l, IR_MOV, v, res, -1);
                return res;
            }
            int addr = lower_addr(l, n->lhs);
            int cur = new_vreg(l);
            emit_ir(l, IR_LOAD, cur, addr, -1);
            int rhs = lower_expr(l, n->rhs);
            if (is_f) rhs = coerce_vreg(l, rhs, n->rhs->ty, ty_float());
            if (is_ptr && (n->assign_op == ND_ADD || n->assign_op == ND_SUB) && step > 1) {
                int sv = emit_imm(l, step);
                int sc = new_vreg(l);
                emit_ir(l, IR_MUL, sc, rhs, sv);
                rhs = sc;
            }
            int res = new_vreg(l);
            emit_ir(l, op, res, cur, rhs);
            emit_ir(l, IR_STORE, -1, addr, res);
            return res;
        }

        case ND_NEG: {
            int s = lower_expr(l, n->lhs);
            int d = new_vreg(l);
            if (ty_is_float(n->ty)) {
                if (l->prog) l->prog->uses_float = 1;
                emit_ir(l, IR_FNEG, d, s, -1);
            } else {
                emit_ir(l, IR_NEG, d, s, -1);
            }
            return d;
        }

        case ND_BITNOT: {
            int s = lower_expr(l, n->lhs);
            int d = new_vreg(l);
            emit_ir(l, IR_NOT, d, s, -1);
            return d;
        }

        case ND_NOT: {
            int s = lower_expr(l, n->lhs);
            int z = emit_imm(l, 0);
            int d = new_vreg(l);
            emit_ir(l, IR_CMP_EQ, d, s, z);
            return d;
        }

        case ND_CAST: {
            int s = lower_expr(l, n->lhs);
            return coerce_vreg(l, s, n->lhs->ty, n->ty);
        }

        case ND_COMMA:
            lower_expr(l, n->lhs);
            return lower_expr(l, n->rhs);

        case ND_ADD: case ND_SUB: case ND_MUL: case ND_DIV: case ND_MOD:
        case ND_SHL: case ND_SHR: case ND_BITAND: case ND_BITOR: case ND_BITXOR:
        case ND_EQ: case ND_NE: case ND_LT: case ND_LE: case ND_GT: case ND_GE: {
            int s1 = lower_expr(l, n->lhs);
            int s2 = lower_expr(l, n->rhs);
            int l_ptr = (n->lhs->ty && (n->lhs->ty->kind == TY_PTR || n->lhs->ty->kind == TY_ARRAY));
            int r_ptr = (n->rhs->ty && (n->rhs->ty->kind == TY_PTR || n->rhs->ty->kind == TY_ARRAY));

            if (n->kind == ND_ADD && l_ptr && !r_ptr) {
                int sz = n->lhs->ty->base->size;
                if (sz > 1) {
                    int sv = emit_imm(l, sz);
                    int sc = new_vreg(l);
                    emit_ir(l, IR_MUL, sc, s2, sv);
                    s2 = sc;
                }
            } else if (n->kind == ND_SUB && l_ptr && !r_ptr) {
                int sz = n->lhs->ty->base->size;
                if (sz > 1) {
                    int sv = emit_imm(l, sz);
                    int sc = new_vreg(l);
                    emit_ir(l, IR_MUL, sc, s2, sv);
                    s2 = sc;
                }
            } else if (n->kind == ND_SUB && l_ptr && r_ptr) {
                int sz = n->lhs->ty->base->size;
                int diff = new_vreg(l);
                emit_ir(l, IR_SUB, diff, s1, s2);
                if (sz > 1) {
                    int sv = emit_imm(l, sz);
                    int q = new_vreg(l);
                    emit_ir(l, IR_DIV, q, diff, sv);
                    return q;
                }
                return diff;
            }

            int d = new_vreg(l);
            int is_f = ty_is_float(n->lhs->ty) || ty_is_float(n->rhs->ty);
            if (is_f && (n->kind == ND_ADD || n->kind == ND_SUB || n->kind == ND_MUL || n->kind == ND_DIV ||
                         n->kind == ND_EQ || n->kind == ND_NE || n->kind == ND_LT ||
                         n->kind == ND_LE || n->kind == ND_GT || n->kind == ND_GE)) {
                if (l->prog) l->prog->uses_float = 1;
                s1 = coerce_vreg(l, s1, n->lhs->ty, ty_float());
                s2 = coerce_vreg(l, s2, n->rhs->ty, ty_float());
                ir_op_t fop = IR_FADD;
                if (n->kind == ND_ADD) fop = IR_FADD;
                else if (n->kind == ND_SUB) fop = IR_FSUB;
                else if (n->kind == ND_MUL) fop = IR_FMUL;
                else if (n->kind == ND_DIV) fop = IR_FDIV;
                else if (n->kind == ND_EQ)  fop = IR_FCMP_EQ;
                else if (n->kind == ND_NE)  fop = IR_FCMP_NE;
                else if (n->kind == ND_LT)  fop = IR_FCMP_LT;
                else if (n->kind == ND_LE)  fop = IR_FCMP_LE;
                else if (n->kind == ND_GT)  { int tmp = s1; s1 = s2; s2 = tmp; fop = IR_FCMP_LT; }
                else if (n->kind == ND_GE)  { int tmp = s1; s1 = s2; s2 = tmp; fop = IR_FCMP_LE; }
                emit_ir(l, fop, d, s1, s2);
                return d;
            }
            int is_u = (n->kind == ND_LT || n->kind == ND_LE || n->kind == ND_GT || n->kind == ND_GE)
                       ? (n->lhs->ty && n->lhs->ty->is_unsigned)
                       : (n->ty && n->ty->is_unsigned);
            ir_op_t op;
            if (n->kind == ND_GT) {
                int tmp = s1; s1 = s2; s2 = tmp;
                op = is_u ? IR_CMP_ULT : IR_CMP_LT;
            } else if (n->kind == ND_GE) {
                int tmp = s1; s1 = s2; s2 = tmp;
                op = is_u ? IR_CMP_ULE : IR_CMP_LE;
            } else {
                op = binop_to_ir(n->kind, is_u);
            }
            emit_ir(l, op, d, s1, s2);
            return d;
        }

        case ND_LAND: {
            ir_bb_t *rhs_bb = new_bb(l);
            ir_bb_t *false_bb = new_bb(l);
            ir_bb_t *join_bb = new_bb(l);
            int res = new_vreg(l);
            lower_cond(l, n->lhs, rhs_bb, false_bb);

            l->cur_bb = rhs_bb;
            int c2 = lower_expr(l, n->rhs);
            if (is_bool_expr(n->rhs)) {
                emit_ir(l, IR_MOV, res, c2, -1);
            } else {
                int z = emit_imm(l, 0);
                emit_ir(l, IR_CMP_NE, res, c2, z);
            }
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = join_bb;

            l->cur_bb = false_bb;
            emit_ir(l, IR_IMM, res, -1, -1)->imm = 0;
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = join_bb;

            l->cur_bb = join_bb;
            return res;
        }

        case ND_LOR: {
            ir_bb_t *rhs_bb = new_bb(l);
            ir_bb_t *true_bb = new_bb(l);
            ir_bb_t *join_bb = new_bb(l);
            int res = new_vreg(l);
            lower_cond(l, n->lhs, true_bb, rhs_bb);

            l->cur_bb = true_bb;
            emit_ir(l, IR_IMM, res, -1, -1)->imm = 1;
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = join_bb;

            l->cur_bb = rhs_bb;
            int c2 = lower_expr(l, n->rhs);
            if (is_bool_expr(n->rhs)) {
                emit_ir(l, IR_MOV, res, c2, -1);
            } else {
                int z = emit_imm(l, 0);
                emit_ir(l, IR_CMP_NE, res, c2, z);
            }
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = join_bb;

            l->cur_bb = join_bb;
            return res;
        }

        case ND_COND: {
            ir_bb_t *t_bb = new_bb(l);
            ir_bb_t *f_bb = new_bb(l);
            ir_bb_t *j_bb = new_bb(l);
            int res = new_vreg(l);
            lower_cond(l, n->cond, t_bb, f_bb);

            l->cur_bb = t_bb;
            int tv = lower_expr(l, n->then_b);
            if (tv >= 0) emit_ir(l, IR_MOV, res, tv, -1);
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = j_bb;

            l->cur_bb = f_bb;
            int fv = lower_expr(l, n->else_b);
            if (fv >= 0) emit_ir(l, IR_MOV, res, fv, -1);
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = j_bb;

            l->cur_bb = j_bb;
            return res;
        }

        case ND_CALL: {
            int nargs = 0;
            for (node_t *a = n->args; a; a = a->next) nargs++;
            int *args = nargs ? arena_alloc(l->arena, (size_t)nargs * sizeof(int)) : NULL;
            int idx = 0;
            for (node_t *a = n->args; a; a = a->next) {
                args[idx++] = lower_expr(l, a);
            }
            int d = (n->ty && n->ty->kind != TY_VOID) ? new_vreg(l) : -1;
            int is_var = 0;
            if (n->lhs->ty && n->lhs->ty->kind == TY_FUNC) {
                is_var = n->lhs->ty->is_variadic;
            } else if (n->lhs->ty && n->lhs->ty->kind == TY_PTR &&
                       n->lhs->ty->base && n->lhs->ty->base->kind == TY_FUNC) {
                is_var = n->lhs->ty->base->is_variadic;
            }
            int fn_vreg = -1;
            const char *fn_lbl = NULL;
            if (n->lhs->kind == ND_VAR && n->lhs->sym->kind == SYM_FUNC) {
                fn_lbl = n->lhs->sym->name;
            } else {
                fn_vreg = lower_expr(l, n->lhs);
            }
            ir_inst_t *call = emit_ir(l, IR_CALL, d, fn_vreg, -1);
            call->label = fn_lbl;
            call->args = args;
            call->nargs = nargs;
            call->is_variadic = is_var;
            return d;
        }

        case ND_PRE_INC: case ND_PRE_DEC:
        case ND_POST_INC: case ND_POST_DEC: {
            int is_inc = (n->kind == ND_PRE_INC || n->kind == ND_POST_INC);
            int is_post = (n->kind == ND_POST_INC || n->kind == ND_POST_DEC);
            int step = (n->lhs->ty && n->lhs->ty->kind == TY_PTR && n->lhs->ty->base)
                       ? n->lhs->ty->base->size : 1;

            if (n->lhs->kind == ND_VAR && !n->lhs->sym->is_global && !n->lhs->sym->is_pinned &&
                n->lhs->sym->id < l->max_syms && l->sym_vreg[n->lhs->sym->id] >= 0) {
                int v = l->sym_vreg[n->lhs->sym->id];
                int old = v;
                if (is_post) {
                    old = new_vreg(l);
                    emit_ir(l, IR_MOV, old, v, -1);
                }
                int sv = emit_imm(l, step);
                int nxt = new_vreg(l);
                emit_ir(l, is_inc ? IR_ADD : IR_SUB, nxt, v, sv);
                emit_ir(l, IR_MOV, v, nxt, -1);
                return is_post ? old : nxt;
            }
            int addr = lower_addr(l, n->lhs);
            int cur = new_vreg(l);
            emit_ir(l, IR_LOAD, cur, addr, -1);
            int sv = emit_imm(l, step);
            int nxt = new_vreg(l);
            emit_ir(l, is_inc ? IR_ADD : IR_SUB, nxt, cur, sv);
            emit_ir(l, IR_STORE, -1, addr, nxt);
            return is_post ? cur : nxt;
        }

        default:
            return -1;
    }
}

static void lower_stmt(lower_t *l, node_t *n) {
    if (!n) return;
    switch (n->kind) {
        case ND_EXPR_STMT:
            if (n->lhs) lower_expr(l, n->lhs);
            break;

        case ND_BLOCK:
            for (node_t *st = n->body; st; st = st->next) lower_stmt(l, st);
            break;

        case ND_RETURN: {
            int v = n->lhs ? lower_expr(l, n->lhs) : -1;
            if (n->lhs && l->ret_ty) v = coerce_vreg(l, v, n->lhs->ty, l->ret_ty);
            emit_ir(l, IR_RET, -1, v, -1);
            l->cur_bb = new_bb(l);
            break;
        }

        case ND_IF: {
            ir_bb_t *t_bb = new_bb(l);
            ir_bb_t *f_bb = n->else_b ? new_bb(l) : NULL;
            ir_bb_t *j_bb = new_bb(l);
            lower_cond(l, n->cond, t_bb, f_bb ? f_bb : j_bb);

            l->cur_bb = t_bb;
            lower_stmt(l, n->then_b);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = j_bb;

            if (f_bb) {
                l->cur_bb = f_bb;
                lower_stmt(l, n->else_b);
                if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = j_bb;
            }
            l->cur_bb = j_bb;
            break;
        }

        case ND_WHILE: {
            ir_bb_t *cond_bb = new_bb(l);
            ir_bb_t *body_bb = new_bb(l);
            ir_bb_t *exit_bb = new_bb(l);
            ir_bb_t *old_brk = l->break_bb, *old_cont = l->continue_bb;
            l->break_bb = exit_bb;
            l->continue_bb = cond_bb;

            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cond_bb;
            l->cur_bb = cond_bb;
            lower_cond(l, n->cond, body_bb, exit_bb);

            l->cur_bb = body_bb;
            lower_stmt(l, n->body);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cond_bb;

            l->break_bb = old_brk;
            l->continue_bb = old_cont;
            l->cur_bb = exit_bb;
            break;
        }

        case ND_DO: {
            ir_bb_t *body_bb = new_bb(l);
            ir_bb_t *cond_bb = new_bb(l);
            ir_bb_t *exit_bb = new_bb(l);
            ir_bb_t *old_brk = l->break_bb, *old_cont = l->continue_bb;
            l->break_bb = exit_bb;
            l->continue_bb = cond_bb;

            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = body_bb;
            l->cur_bb = body_bb;
            lower_stmt(l, n->body);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cond_bb;

            l->cur_bb = cond_bb;
            lower_cond(l, n->cond, body_bb, exit_bb);

            l->break_bb = old_brk;
            l->continue_bb = old_cont;
            l->cur_bb = exit_bb;
            break;
        }

        case ND_FOR: {
            if (n->init) lower_stmt(l, n->init);
            ir_bb_t *cond_bb = new_bb(l);
            ir_bb_t *body_bb = new_bb(l);
            ir_bb_t *inc_bb = new_bb(l);
            ir_bb_t *exit_bb = new_bb(l);
            ir_bb_t *old_brk = l->break_bb, *old_cont = l->continue_bb;
            l->break_bb = exit_bb;
            l->continue_bb = inc_bb;

            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cond_bb;
            l->cur_bb = cond_bb;
            if (n->cond) {
                lower_cond(l, n->cond, body_bb, exit_bb);
            } else {
                emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = body_bb;
            }

            l->cur_bb = body_bb;
            lower_stmt(l, n->body);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = inc_bb;

            l->cur_bb = inc_bb;
            if (n->inc) lower_expr(l, n->inc);
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cond_bb;

            l->break_bb = old_brk;
            l->continue_bb = old_cont;
            l->cur_bb = exit_bb;
            break;
        }

        case ND_SWITCH: {
            int val = lower_expr(l, n->cond);
            ir_bb_t *dispatch_bb = new_bb(l);
            ir_bb_t *body_start = new_bb(l);
            ir_bb_t *exit_bb = new_bb(l);

            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = dispatch_bb;

            switch_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.prev = l->cur_switch;
            l->cur_switch = &ctx;

            ir_bb_t *old_brk = l->break_bb;
            l->break_bb = exit_bb;

            l->cur_bb = body_start;
            lower_stmt(l, n->body);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = exit_bb;

            /* Build dispatch chain */
            l->cur_bb = dispatch_bb;
            for (case_entry_t *ce = ctx.cases; ce; ce = ce->next) {
                if (ce->is_default) continue;
                int cv = emit_imm(l, ce->val);
                int eq = new_vreg(l);
                emit_ir(l, IR_CMP_EQ, eq, val, cv);
                ir_bb_t *next_chk = new_bb(l);
                ir_inst_t *br = emit_ir(l, IR_BR, -1, eq, -1);
                br->bb1 = ce->bb;
                br->bb2 = next_chk;
                l->cur_bb = next_chk;
            }
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = ctx.def_bb ? ctx.def_bb : exit_bb;

            l->break_bb = old_brk;
            l->cur_switch = ctx.prev;
            l->cur_bb = exit_bb;
            break;
        }

        case ND_CASE:
        case ND_DEFAULT: {
            ir_bb_t *cbb = new_bb(l);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = cbb;
            if (l->cur_switch) {
                case_entry_t *ce = arena_alloc(l->arena, sizeof(case_entry_t));
                ce->is_default = (n->kind == ND_DEFAULT);
                ce->val = n->case_val;
                ce->bb = cbb;
                if (l->cur_switch->tail) l->cur_switch->tail->next = ce;
                else l->cur_switch->cases = ce;
                l->cur_switch->tail = ce;
                if (ce->is_default) l->cur_switch->def_bb = cbb;
            }
            l->cur_bb = cbb;
            if (n->body) lower_stmt(l, n->body);
            break;
        }

        case ND_BREAK:
            if (l->break_bb) {
                emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = l->break_bb;
                l->cur_bb = new_bb(l);
            }
            break;

        case ND_CONTINUE:
            if (l->continue_bb) {
                emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = l->continue_bb;
                l->cur_bb = new_bb(l);
            }
            break;

        case ND_GOTO: {
            ir_bb_t *target = get_label_bb(l, n->label);
            emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = target;
            l->cur_bb = new_bb(l);
            break;
        }

        case ND_LABEL: {
            ir_bb_t *lbb = get_label_bb(l, n->label);
            if (!bb_terminated(l->cur_bb)) emit_ir(l, IR_JMP, -1, -1, -1)->bb1 = lbb;
            l->cur_bb = lbb;
            if (n->body) lower_stmt(l, n->body);
            break;
        }

        case ND_ASM: {
            emit_ir(l, IR_ASM, -1, -1, -1)->label = n->sval;
            break;
        }

        default:
            break;
    }
}

ir_prog_t *ir_lower_program(mcc_arena_t *arena, prog_t *prog) {
    ir_prog_t *ip = arena_alloc(arena, sizeof(ir_prog_t));
    ip->globals = prog->globals;
    ip->strings = prog->strings;
    ir_func_t *f_tail = NULL;

    for (func_t *fn = prog->funcs; fn; fn = fn->next) {
        ir_func_t *ifn = arena_alloc(arena, sizeof(ir_func_t));
        ifn->name = fn->name;
        ifn->is_static = fn->is_static;
        ifn->is_inline = fn->is_inline;
        ifn->is_variadic = fn->ty ? fn->ty->is_variadic : 0;

        /* Pre-pass: mark address-taken locals */
        mark_addr_taken(fn->body);

        lower_t l;
        memset(&l, 0, sizeof(l));
        l.arena = arena;
        l.prog = ip;
        l.fn = ifn;
        l.ret_ty = (fn->ty && fn->ty->ret_ty) ? fn->ty->ret_ty : ty_int(0);

        int max_id = 0;
        for (sym_t *s = fn->locals; s; s = s->next) {
            if (s->id >= max_id) max_id = s->id + 1;
        }
        for (sym_t *ps = fn->params; ps; ps = ps->next) {
            if (ps->id >= max_id) max_id = ps->id + 1;
        }
        l.max_syms = max_id + 1;
        l.sym_vreg = arena_alloc(arena, (size_t)l.max_syms * sizeof(int));
        for (int i = 0; i < l.max_syms; i++) l.sym_vreg[i] = -1;

        /* Allocate pinned locals at fixed FP-relative offsets (-1, -2, ...) */
        int pinned = 0;
        for (sym_t *s = fn->locals; s; s = s->next) {
            if (s->is_addr_taken || ty_is_aggregate(s->ty) || (s->ty && s->ty->is_volatile)) {
                int sz = (s->ty && s->ty->size > 0) ? s->ty->size : 1;
                pinned += sz;
                s->is_pinned = 1;
                s->fp_offset = -pinned;
            } else {
                s->is_pinned = 0;
                l.sym_vreg[s->id] = new_vreg(&l);
            }
        }
        ifn->pinned_words = pinned;

        /* Count params and assign ABI FP offsets */
        int np = 0;
        for (sym_t *ps = fn->params; ps; ps = ps->next) np++;
        ifn->nparams = np;
        ifn->param_vregs = np ? arena_alloc(arena, (size_t)np * sizeof(int)) : NULL;
        ifn->param_fp_off = np ? arena_alloc(arena, (size_t)np * sizeof(int)) : NULL;

        ifn->entry = new_bb(&l);
        l.cur_bb = ifn->entry;

        int pi = 0;
        for (sym_t *ps = fn->params; ps; ps = ps->next) {
            int fp_off = ifn->is_variadic ? (2 + pi) : (2 + (np - 1 - pi));
            ifn->param_fp_off[pi] = fp_off;
            if (ifn->is_variadic || ps->is_addr_taken || ty_is_aggregate(ps->ty)) {
                ps->is_pinned = 1;
                ps->fp_offset = fp_off;
                ifn->param_vregs[pi] = -1;
            } else {
                int pv = new_vreg(&l);
                l.sym_vreg[ps->id] = pv;
                ifn->param_vregs[pi] = pv;
                emit_ir(&l, IR_PARAM, pv, -1, -1)->imm = fp_off;
            }
            pi++;
        }

        lower_stmt(&l, fn->body);
        if (!bb_terminated(l.cur_bb)) {
            emit_ir(&l, IR_RET, -1, -1, -1);
        }

        if (f_tail) f_tail->next = ifn;
        else ip->funcs = ifn;
        f_tail = ifn;
    }
    return ip;
}
