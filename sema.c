/*
 * sema.c — Type Checking, Semantic Analysis & Diagnostics for mcc
 *
 * NOTE: check_node NEVER recurses on n->next; sequence containers (ND_BLOCK,
 * ND_CALL args, ND_INIT_LIST items) iterate explicitly to stay O(N).
 */
#include "ast.h"

typedef struct {
    func_t *cur_func;
    int loop_depth;
    int switch_depth;
    int used_fn_cap;
    int used_fn_cnt;
    const char **used_fns;
    int asm_str_cap;
    int asm_str_cnt;
    const char **asm_strs;
} sema_ctx_t;

static void sema_add_used_fn(sema_ctx_t *ctx, const char *name) {
    if (!name) return;
    for (int i = 0; i < ctx->used_fn_cnt; i++) {
        if (strcmp(ctx->used_fns[i], name) == 0) return;
    }
    if (ctx->used_fn_cnt >= ctx->used_fn_cap) {
        size_t old_sz = (size_t)ctx->used_fn_cap * sizeof(const char *);
        int ncap = ctx->used_fn_cap ? ctx->used_fn_cap * 2 : 64;
        ctx->used_fns = mcc_realloc(ctx->used_fns, old_sz, (size_t)ncap * sizeof(const char *));
        ctx->used_fn_cap = ncap;
    }
    ctx->used_fns[ctx->used_fn_cnt++] = name;
}

static void sema_add_asm_str(sema_ctx_t *ctx, const char *s) {
    if (!s || !s[0]) return;
    if (ctx->asm_str_cnt >= ctx->asm_str_cap) {
        size_t old_sz = (size_t)ctx->asm_str_cap * sizeof(const char *);
        int ncap = ctx->asm_str_cap ? ctx->asm_str_cap * 2 : 32;
        ctx->asm_strs = mcc_realloc(ctx->asm_strs, old_sz, (size_t)ncap * sizeof(const char *));
        ctx->asm_str_cap = ncap;
    }
    ctx->asm_strs[ctx->asm_str_cnt++] = s;
}

static int sema_str_contains(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    size_t hl = (size_t)strlen(hay);
    size_t nl = (size_t)strlen(needle);
    if (nl == 0 || nl > hl) return 0;
    for (size_t i = 0; i <= hl - nl; i++) {
        if (memcmp(hay + i, needle, nl) == 0) return 1;
    }
    return 0;
}

static int is_null_ptr_const(node_t *n) {
    while (n && n->kind == ND_CAST && n->lhs) {
        if (n->ty && n->ty->kind == TY_PTR && n->ty->base && n->ty->base->kind == TY_VOID) {
            return 1;
        }
        n = n->lhs;
    }
    return n && n->kind == ND_NUM && n->ival == 0;
}

static type_t *decay_type(type_t *t) {
    if (!t) return NULL;
    if (t->kind == TY_ARRAY) return t;
    return t;
}

static int ptr_bases_compat(type_t *a, type_t *b) {
    if (!a || !b) return 1;
    if (a->kind == TY_VOID || b->kind == TY_VOID) return 1;
    if (a->kind == TY_FUNC && b->kind == TY_FUNC) return 1;
    if (a->kind != b->kind) return 0;
    if (a->kind == TY_PTR || a->kind == TY_ARRAY) {
        return ptr_bases_compat(a->base, b->base);
    }
    if (a->kind == TY_STRUCT || a->kind == TY_UNION) {
        if (a == b) return 1;
        if (a->tag && b->tag && strcmp(a->tag, b->tag) == 0) return 1;
        if (a->size > 0 && b->size > 0 && a->size == b->size) return 1;
        return 0;
    }
    return 1;
}

static void check_compat(type_t *dst, node_t *rhs, const char *file, int line, int col, const char *ctx_msg) {
    if (!dst || !rhs || !rhs->ty) return;
    type_t *src = decay_type(rhs->ty);
    int dst_is_ptr = (dst->kind == TY_PTR);
    int src_is_ptr = (src->kind == TY_PTR || src->kind == TY_ARRAY);
    if (dst_is_ptr && ty_is_int(src)) {
        if (!is_null_ptr_const(rhs)) {
            mcc_warn_at(W_INT_CONVERSION, file, line, col,
                        "incompatible integer to pointer conversion %s", ctx_msg);
        }
    } else if (ty_is_int(dst) && src_is_ptr) {
        mcc_warn_at(W_INT_CONVERSION, file, line, col,
                    "incompatible pointer to integer conversion %s", ctx_msg);
    } else if (dst_is_ptr && src_is_ptr) {
        if (!ptr_bases_compat(dst->base, src->base)) {
            mcc_warn_at(W_INT_CONVERSION, file, line, col,
                        "incompatible pointer types %s", ctx_msg);
        }
    }
}

static void check_paren_cond(node_t *cond) {
    if (cond && cond->kind == ND_ASSIGN && !cond->is_paren) {
        mcc_warn_at(W_PARENTHESES, cond->file, cond->line, cond->col,
                    "using the result of an assignment as a condition without parentheses");
    }
}

static void mark_lvalue_base_written(node_t *lhs) {
    if (!lhs) return;
    if (lhs->kind == ND_VAR && lhs->sym) {
        lhs->sym->is_written = 1;
        lhs->sym->is_used = 1;
    } else if (lhs->kind == ND_MEMBER && lhs->lhs && lhs->lhs->kind == ND_VAR && lhs->lhs->sym) {
        lhs->lhs->sym->is_written = 1;
        lhs->lhs->sym->is_used = 1;
    }
}

static type_t *usual_arith_conv(type_t *a, type_t *b) {
    if (!a) return b ? b : ty_int(0);
    if (!b) return a;
    if (ty_is_float(a) || ty_is_float(b)) return ty_float();
    if (a->kind == TY_LONG || b->kind == TY_LONG) {
        int u = (a->kind == TY_LONG && a->is_unsigned) || (b->kind == TY_LONG && b->is_unsigned);
        return ty_long(u);
    }
    int u = a->is_unsigned || b->is_unsigned;
    return ty_int(u);
}

static int stmt_terminates(node_t *n) {
    if (!n) return 0;
    return n->kind == ND_RETURN || n->kind == ND_BREAK ||
           n->kind == ND_CONTINUE || n->kind == ND_GOTO;
}

static int has_break_at_switch_level(node_t *n) {
    if (!n) return 0;
    if (n->kind == ND_BREAK) return 1;
    /* Do not descend into nested loops or switches that bind their own break */
    if (n->kind == ND_WHILE || n->kind == ND_DO || n->kind == ND_FOR || n->kind == ND_SWITCH) {
        return 0;
    }
    if (n->kind == ND_BLOCK) {
        for (node_t *st = n->body; st; st = st->next) {
            if (has_break_at_switch_level(st)) return 1;
        }
        return 0;
    }
    if (n->kind == ND_IF) {
        return has_break_at_switch_level(n->then_b) || has_break_at_switch_level(n->else_b);
    }
    if (n->kind == ND_CASE || n->kind == ND_DEFAULT || n->kind == ND_LABEL) {
        return has_break_at_switch_level(n->body);
    }
    return 0;
}

static int switch_has_default(node_t *n) {
    if (!n) return 0;
    if (n->kind == ND_DEFAULT) return 1;
    if (n->kind == ND_SWITCH) return 0;
    if (n->kind == ND_BLOCK) {
        for (node_t *st = n->body; st; st = st->next) {
            if (switch_has_default(st)) return 1;
        }
        return 0;
    }
    if (n->kind == ND_IF) return switch_has_default(n->then_b) || switch_has_default(n->else_b);
    if (n->kind == ND_CASE || n->kind == ND_LABEL) return switch_has_default(n->body);
    return 0;
}

static int stmt_always_returns(node_t *n) {
    if (!n) return 0;
    switch (n->kind) {
        case ND_RETURN:
            return 1;
        case ND_BLOCK: {
            int ret = 0;
            for (node_t *st = n->body; st; st = st->next) {
                if (st->kind == ND_CASE || st->kind == ND_DEFAULT || st->kind == ND_LABEL) {
                    ret = stmt_always_returns(st);
                } else {
                    if (stmt_always_returns(st)) ret = 1;
                }
            }
            return ret;
        }
        case ND_IF:
            return n->else_b && stmt_always_returns(n->then_b) && stmt_always_returns(n->else_b);
        case ND_SWITCH:
            return n->body && switch_has_default(n->body) &&
                   !has_break_at_switch_level(n->body) &&
                   stmt_always_returns(n->body);
        case ND_FOR:
            return !n->cond && !has_break_at_switch_level(n->body);
        case ND_WHILE:
            return n->cond && n->cond->kind == ND_NUM && n->cond->ival != 0 &&
                   !has_break_at_switch_level(n->body);
        case ND_CASE:
        case ND_DEFAULT:
        case ND_LABEL:
            return stmt_always_returns(n->body);
        default:
            return 0;
    }
}

static int has_goto_in_stmt(node_t *n) {
    if (!n) return 0;
    if (n->kind == ND_GOTO) return 1;
    if (n->kind == ND_BLOCK) {
        for (node_t *st = n->body; st; st = st->next) {
            if (has_goto_in_stmt(st)) return 1;
        }
        return 0;
    }
    if (n->kind == ND_IF) return has_goto_in_stmt(n->then_b) || has_goto_in_stmt(n->else_b);
    if (n->kind == ND_WHILE || n->kind == ND_DO || n->kind == ND_FOR ||
        n->kind == ND_SWITCH || n->kind == ND_CASE || n->kind == ND_DEFAULT ||
        n->kind == ND_LABEL) {
        return has_goto_in_stmt(n->body);
    }
    return 0;
}

static void check_node(mcc_arena_t *a, sema_ctx_t *ctx, node_t *n, int is_rvalue) {
    if (!n) return;

    switch (n->kind) {
        case ND_NUM:
            if (n->lhs) {
                check_node(a, ctx, n->lhs, 0);
                n->ival = (mcc_uword_t)(n->lhs->ty ? n->lhs->ty->size : 1);
                n->lhs = NULL;
            }
            if (!n->ty) n->ty = ty_int(0);
            break;

        case ND_FLOAT:
            n->ty = ty_float();
            break;

        case ND_STR:
            break;

        case ND_VAR:
            if (n->sym) {
                n->sym->is_used = 1;
                if (n->sym->kind == SYM_FUNC) {
                    sema_add_used_fn(ctx, n->sym->name);
                } else if (is_rvalue && n->sym->kind == SYM_VAR &&
                           !n->sym->is_global && !n->sym->is_static &&
                           !n->sym->is_extern && !n->sym->is_param &&
                           !n->sym->is_addr_taken && !n->sym->is_written &&
                           n->sym->ty && ty_is_scalar(n->sym->ty)) {
                    mcc_warn_at(W_UNINITIALIZED, n->file, n->line, n->col,
                                "variable '%s' is uninitialized when used here", n->sym->name);
                    n->sym->is_written = 1; /* warn once */
                }
            }
            break;

        case ND_BREAK:
            if (ctx->loop_depth <= 0 && ctx->switch_depth <= 0) {
                mcc_error_at(n->file, n->line, n->col, "break statement not within loop or switch");
            }
            break;

        case ND_CONTINUE:
            if (ctx->loop_depth <= 0) {
                mcc_error_at(n->file, n->line, n->col, "continue statement not within a loop");
            }
            break;

        case ND_GOTO:
            break;

        case ND_ASM:
            sema_add_asm_str(ctx, n->sval);
            break;

        case ND_INIT_LIST:
            for (node_t *it = n->init_items; it; it = it->next) {
                check_node(a, ctx, it, 1);
            }
            break;

        case ND_BLOCK: {
            int terminated = 0;
            int warned_unreach = 0;
            for (node_t *st = n->body; st; st = st->next) {
                if (st->kind == ND_LABEL || st->kind == ND_CASE || st->kind == ND_DEFAULT) {
                    terminated = 0;
                    warned_unreach = 0;
                } else if (terminated && !warned_unreach && st->kind != ND_ASM) {
                    if (!(st->kind == ND_EXPR_STMT && !st->lhs)) {
                        mcc_warn_at(W_UNREACHABLE, st->file, st->line, st->col,
                                    "code will never be executed");
                        warned_unreach = 1;
                    }
                }
                check_node(a, ctx, st, 1);
                if (stmt_terminates(st)) terminated = 1;
            }
            break;
        }

        case ND_EXPR_STMT:
            check_node(a, ctx, n->lhs, 1);
            break;

        case ND_RETURN:
            if (n->lhs) {
                check_node(a, ctx, n->lhs, 1);
                if (ctx->cur_func && ctx->cur_func->ty && ctx->cur_func->ty->ret_ty) {
                    type_t *rt = ctx->cur_func->ty->ret_ty;
                    if (rt->kind == TY_VOID) {
                        mcc_warn_at(W_RETURN_TYPE, n->file, n->line, n->col,
                                    "void function '%s' should not return a value",
                                    ctx->cur_func->name);
                    } else {
                        check_compat(rt, n->lhs, n->file, n->line, n->col,
                                     "returning from function");
                    }
                }
            } else {
                if (ctx->cur_func && ctx->cur_func->ty && ctx->cur_func->ty->ret_ty &&
                    ctx->cur_func->ty->ret_ty->kind != TY_VOID) {
                    mcc_warn_at(W_RETURN_TYPE, n->file, n->line, n->col,
                                "non-void function '%s' should return a value",
                                ctx->cur_func->name);
                }
            }
            break;

        case ND_IF:
            check_node(a, ctx, n->cond, 1);
            check_paren_cond(n->cond);
            check_node(a, ctx, n->then_b, 1);
            check_node(a, ctx, n->else_b, 1);
            break;

        case ND_WHILE:
        case ND_DO:
            check_node(a, ctx, n->cond, 1);
            check_paren_cond(n->cond);
            ctx->loop_depth++;
            check_node(a, ctx, n->body, 1);
            ctx->loop_depth--;
            break;

        case ND_FOR:
            check_node(a, ctx, n->init, 1);
            check_node(a, ctx, n->cond, 1);
            check_paren_cond(n->cond);
            check_node(a, ctx, n->inc, 1);
            ctx->loop_depth++;
            check_node(a, ctx, n->body, 1);
            ctx->loop_depth--;
            break;

        case ND_SWITCH:
            check_node(a, ctx, n->cond, 1);
            ctx->switch_depth++;
            check_node(a, ctx, n->body, 1);
            ctx->switch_depth--;
            break;

        case ND_CASE:
        case ND_DEFAULT:
        case ND_LABEL:
            check_node(a, ctx, n->body, 1);
            break;

        case ND_NEG:
        case ND_BITNOT:
            check_node(a, ctx, n->lhs, 1);
            n->ty = (n->lhs && n->lhs->ty) ? n->lhs->ty : ty_int(0);
            break;

        case ND_NOT:
            check_node(a, ctx, n->lhs, 1);
            n->ty = ty_int(0);
            break;

        case ND_CAST:
            check_node(a, ctx, n->lhs, 1);
            break;

        case ND_ADDR:
            if (n->lhs && n->lhs->kind == ND_VAR && n->lhs->sym) {
                n->lhs->sym->is_used = 1;
                n->lhs->sym->is_written = 1;
                n->lhs->sym->is_addr_taken = 1;
                if (n->lhs->sym->kind == SYM_FUNC) sema_add_used_fn(ctx, n->lhs->sym->name);
            } else {
                check_node(a, ctx, n->lhs, 1);
            }
            n->ty = ty_ptr(a, n->lhs ? n->lhs->ty : ty_int(0));
            break;

        case ND_DEREF:
            check_node(a, ctx, n->lhs, 1);
            if (!n->lhs || !n->lhs->ty || (n->lhs->ty->kind != TY_PTR && n->lhs->ty->kind != TY_ARRAY)) {
                mcc_error_at(n->file, n->line, n->col, "indirection requires pointer operand");
                n->ty = ty_int(0);
            } else {
                n->ty = n->lhs->ty->base ? n->lhs->ty->base : ty_int(0);
            }
            break;

        case ND_MEMBER: {
            check_node(a, ctx, n->lhs, is_rvalue);
            type_t *st = n->lhs ? n->lhs->ty : NULL;
            if (!st || (st->kind != TY_STRUCT && st->kind != TY_UNION)) {
                mcc_error_at(n->file, n->line, n->col, "member access on non-struct/union");
                n->ty = ty_int(0);
                break;
            }
            member_t *m = st->members;
            while (m && (!m->name || strcmp(m->name, n->label) != 0)) m = m->next;
            if (!m) {
                mcc_error_at(n->file, n->line, n->col, "no member named '%s'", n->label);
                n->ty = ty_int(0);
                break;
            }
            n->member = m;
            n->ty = m->ty;
            break;
        }

        case ND_ADD:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            if (n->lhs->ty && (n->lhs->ty->kind == TY_PTR || n->lhs->ty->kind == TY_ARRAY)) {
                n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
            } else if (n->rhs->ty && (n->rhs->ty->kind == TY_PTR || n->rhs->ty->kind == TY_ARRAY)) {
                node_t *tmp = n->lhs; n->lhs = n->rhs; n->rhs = tmp;
                n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
            } else {
                n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            }
            break;

        case ND_SUB:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            if (n->lhs->ty && (n->lhs->ty->kind == TY_PTR || n->lhs->ty->kind == TY_ARRAY)) {
                if (n->rhs->ty && (n->rhs->ty->kind == TY_PTR || n->rhs->ty->kind == TY_ARRAY)) {
                    n->ty = ty_long(0);
                } else {
                    n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
                }
            } else {
                n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            }
            break;

        case ND_DIV:
        case ND_MOD:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            if (n->rhs && n->rhs->kind == ND_NUM && n->rhs->ival == 0) {
                mcc_warn_at(W_DIV_ZERO, n->rhs->file, n->rhs->line, n->rhs->col,
                            n->kind == ND_DIV ? "division by zero" : "remainder by zero");
            }
            n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            break;

        case ND_SHL:
        case ND_SHR: {
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            int width = (mcc_target.arch == ARCH_MAYN32) ? 32 : 64;
            if (n->rhs && n->rhs->kind == ND_NUM) {
                mcc_word_t sh = (mcc_word_t)n->rhs->ival;
                if (sh < 0) {
                    mcc_warn_at(W_SHIFT_COUNT, n->rhs->file, n->rhs->line, n->rhs->col,
                                "shift count is negative");
                } else if (sh >= width) {
                    mcc_warn_at(W_SHIFT_COUNT, n->rhs->file, n->rhs->line, n->rhs->col,
                                "shift count >= width of type (%d)", width);
                }
            }
            n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            break;
        }

        case ND_MUL:
        case ND_BITAND: case ND_BITOR: case ND_BITXOR:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            break;

        case ND_EQ: case ND_NE: case ND_LT: case ND_LE: case ND_GT: case ND_GE:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            if (n->lhs && n->rhs && n->lhs->ty && n->rhs->ty &&
                ty_is_int(n->lhs->ty) && ty_is_int(n->rhs->ty) &&
                n->lhs->ty->is_unsigned != n->rhs->ty->is_unsigned) {
                int l_pos_const = (n->lhs->kind == ND_NUM && (mcc_word_t)n->lhs->ival >= 0);
                int r_pos_const = (n->rhs->kind == ND_NUM && (mcc_word_t)n->rhs->ival >= 0);
                if (!l_pos_const && !r_pos_const) {
                    mcc_warn_at(W_SIGN_COMPARE, n->file, n->line, n->col,
                                "comparison of integer expressions of different signedness");
                }
            }
            n->ty = ty_int(0);
            break;

        case ND_LAND: case ND_LOR:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            n->ty = ty_int(0);
            break;

        case ND_ASSIGN:
            if (n->is_decl_init && n->lhs && n->lhs->kind == ND_VAR && n->lhs->sym) {
                n->lhs->sym->is_written = 1;
            } else {
                mark_lvalue_base_written(n->lhs);
                if (!(n->lhs && n->lhs->kind == ND_VAR)) {
                    check_node(a, ctx, n->lhs, 0);
                }
            }
            check_node(a, ctx, n->rhs, 1);
            check_compat(n->lhs ? n->lhs->ty : NULL, n->rhs, n->file, n->line, n->col,
                         n->is_decl_init ? "initializing variable" : "in assignment");
            n->ty = n->lhs ? n->lhs->ty : ty_int(0);
            break;

        case ND_COMPOUND_ASSIGN:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            n->ty = n->lhs ? n->lhs->ty : ty_int(0);
            break;

        case ND_PRE_INC: case ND_PRE_DEC:
        case ND_POST_INC: case ND_POST_DEC:
            check_node(a, ctx, n->lhs, 1);
            n->ty = n->lhs ? n->lhs->ty : ty_int(0);
            break;

        case ND_COND:
            check_node(a, ctx, n->cond, 1);
            check_node(a, ctx, n->then_b, 1);
            check_node(a, ctx, n->else_b, 1);
            n->ty = (n->then_b && n->then_b->ty) ? n->then_b->ty : (n->else_b ? n->else_b->ty : ty_int(0));
            break;

        case ND_COMMA:
            check_node(a, ctx, n->lhs, 1);
            check_node(a, ctx, n->rhs, 1);
            n->ty = n->rhs ? n->rhs->ty : ty_int(0);
            break;

        case ND_CALL: {
            check_node(a, ctx, n->lhs, 1);
            type_t *fty = NULL;
            if (n->lhs && n->lhs->ty && n->lhs->ty->kind == TY_FUNC) {
                fty = n->lhs->ty;
            } else if (n->lhs && n->lhs->ty && n->lhs->ty->kind == TY_PTR &&
                       n->lhs->ty->base && n->lhs->ty->base->kind == TY_FUNC) {
                fty = n->lhs->ty->base;
            }

            int nargs = 0;
            sym_t *ps = (fty && fty->has_proto) ? fty->params : NULL;
            for (node_t *arg = n->args; arg; arg = arg->next) {
                check_node(a, ctx, arg, 1);
                if (ps) {
                    check_compat(ps->ty, arg, arg->file, arg->line, arg->col,
                                 "passing argument to function");
                    ps = ps->next;
                }
                nargs++;
            }

            if (fty && fty->has_proto) {
                int nparams = 0;
                for (sym_t *p = fty->params; p; p = p->next) nparams++;
                if (nargs < nparams) {
                    mcc_error_at(n->file, n->line, n->col,
                                 "too few arguments to function call (expected %d, got %d)",
                                 nparams, nargs);
                } else if (!fty->is_variadic && nargs > nparams) {
                    mcc_error_at(n->file, n->line, n->col,
                                 "too many arguments to function call (expected %d, got %d)",
                                 nparams, nargs);
                }
            }

            n->ty = (fty && fty->ret_ty) ? fty->ret_ty : ty_int(0);
            break;
        }
    }
}

void sema_check(mcc_arena_t *arena, prog_t *prog) {
    if (!prog) return;
    sema_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    for (global_var_t *gv = prog->globals; gv; gv = gv->next) {
        if (gv->init_expr) check_node(arena, &ctx, gv->init_expr, 1);
    }

    for (func_t *fn = prog->funcs; fn; fn = fn->next) {
        ctx.cur_func = fn;
        ctx.loop_depth = 0;
        ctx.switch_depth = 0;
        check_node(arena, &ctx, fn->body, 1);

        if (fn->ty && fn->ty->ret_ty && fn->ty->ret_ty->kind != TY_VOID &&
            strcmp(fn->name, "main") != 0 && !fn->has_asm &&
            !has_goto_in_stmt(fn->body) && !stmt_always_returns(fn->body)) {
            mcc_warn_at(W_RETURN_TYPE, fn->file, fn->line, fn->col,
                        "control reaches end of non-void function '%s'", fn->name);
        }

        if (!fn->has_asm) {
            for (sym_t *s = fn->locals; s; s = s->next) {
                if (s->kind == SYM_VAR && s->name && !s->is_used) {
                    mcc_warn_at(W_UNUSED_VAR, s->file, s->line, s->col,
                                "unused variable '%s'", s->name);
                }
            }
            for (sym_t *ps = fn->params; ps; ps = ps->next) {
                if (ps->name && !ps->is_used) {
                    mcc_warn_at(W_UNUSED_PARAM, ps->file, ps->line, ps->col,
                                "unused parameter '%s'", ps->name);
                }
            }
        }
    }

    /* Check for unused static functions defined in the main translation unit */
    for (func_t *fn = prog->funcs; fn; fn = fn->next) {
        if (!fn->is_static || fn->is_inline || strcmp(fn->name, "main") == 0) continue;
        if (!mcc_diag.main_file || !fn->file || strcmp(fn->file, mcc_diag.main_file) != 0) continue;
        int used = 0;
        for (int i = 0; i < ctx.used_fn_cnt; i++) {
            if (strcmp(ctx.used_fns[i], fn->name) == 0) { used = 1; break; }
        }
        if (!used) {
            for (int i = 0; i < ctx.asm_str_cnt; i++) {
                if (sema_str_contains(ctx.asm_strs[i], fn->name)) { used = 1; break; }
            }
        }
        if (!used) {
            mcc_warn_at(W_UNUSED_FUNC, fn->file, fn->line, fn->col,
                        "unused static function '%s'", fn->name);
        }
    }

    if (ctx.used_fns) free(ctx.used_fns);
    if (ctx.asm_strs) free(ctx.asm_strs);
}
