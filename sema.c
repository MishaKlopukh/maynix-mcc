/*
 * sema.c — Type Checking & Semantic Analysis for mcc
 *
 * NOTE: check_node NEVER recurses on n->next; sequence containers (ND_BLOCK,
 * ND_CALL args, ND_INIT_LIST items) iterate explicitly to stay O(N).
 */
#include "ast.h"

static type_t *usual_arith_conv(type_t *a, type_t *b) {
    if (!a) return b ? b : ty_int(0);
    if (!b) return a;
    if (a->kind == TY_LONG || b->kind == TY_LONG) {
        int u = (a->kind == TY_LONG && a->is_unsigned) || (b->kind == TY_LONG && b->is_unsigned);
        return ty_long(u);
    }
    int u = a->is_unsigned || b->is_unsigned;
    return ty_int(u);
}

static void check_node(mcc_arena_t *a, node_t *n) {
    if (!n) return;

    switch (n->kind) {
        case ND_NUM:
            if (n->lhs) {
                check_node(a, n->lhs);
                n->ival = (mcc_uword_t)(n->lhs->ty ? n->lhs->ty->size : 1);
                n->lhs = NULL;
            }
            if (!n->ty) n->ty = ty_int(0);
            break;

        case ND_STR:
        case ND_VAR:
        case ND_BREAK:
        case ND_CONTINUE:
        case ND_GOTO:
        case ND_ASM:
            break;

        case ND_INIT_LIST:
            for (node_t *it = n->init_items; it; it = it->next) {
                check_node(a, it);
            }
            break;

        case ND_BLOCK:
            for (node_t *st = n->body; st; st = st->next) {
                check_node(a, st);
            }
            break;

        case ND_EXPR_STMT:
        case ND_RETURN:
            check_node(a, n->lhs);
            break;

        case ND_IF:
            check_node(a, n->cond);
            check_node(a, n->then_b);
            check_node(a, n->else_b);
            break;

        case ND_WHILE:
        case ND_DO:
            check_node(a, n->cond);
            check_node(a, n->body);
            break;

        case ND_FOR:
            check_node(a, n->init);
            check_node(a, n->cond);
            check_node(a, n->inc);
            check_node(a, n->body);
            break;

        case ND_SWITCH:
            check_node(a, n->cond);
            check_node(a, n->body);
            break;

        case ND_CASE:
        case ND_DEFAULT:
        case ND_LABEL:
            check_node(a, n->body);
            break;

        case ND_NEG:
        case ND_BITNOT:
            check_node(a, n->lhs);
            n->ty = n->lhs->ty ? n->lhs->ty : ty_int(0);
            break;

        case ND_NOT:
            check_node(a, n->lhs);
            n->ty = ty_int(0);
            break;

        case ND_CAST:
            check_node(a, n->lhs);
            break;

        case ND_ADDR:
            check_node(a, n->lhs);
            n->ty = ty_ptr(a, n->lhs->ty);
            break;

        case ND_DEREF:
            check_node(a, n->lhs);
            if (!n->lhs->ty || (n->lhs->ty->kind != TY_PTR && n->lhs->ty->kind != TY_ARRAY)) {
                mcc_die(n->file, n->line, "invalid pointer dereference");
            }
            n->ty = n->lhs->ty->base;
            break;

        case ND_MEMBER: {
            check_node(a, n->lhs);
            type_t *st = n->lhs->ty;
            if (!st || (st->kind != TY_STRUCT && st->kind != TY_UNION)) {
                mcc_die(n->file, n->line, "member access on non-struct/union");
            }
            member_t *m = st->members;
            while (m && (!m->name || strcmp(m->name, n->label) != 0)) m = m->next;
            if (!m) mcc_die(n->file, n->line, "no member named '%s'", n->label);
            n->member = m;
            n->ty = m->ty;
            break;
        }

        case ND_ADD:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            if (n->lhs->ty->kind == TY_PTR || n->lhs->ty->kind == TY_ARRAY) {
                n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
            } else if (n->rhs->ty->kind == TY_PTR || n->rhs->ty->kind == TY_ARRAY) {
                node_t *tmp = n->lhs; n->lhs = n->rhs; n->rhs = tmp;
                n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
            } else {
                n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            }
            break;

        case ND_SUB:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            if (n->lhs->ty->kind == TY_PTR || n->lhs->ty->kind == TY_ARRAY) {
                if (n->rhs->ty->kind == TY_PTR || n->rhs->ty->kind == TY_ARRAY) {
                    n->ty = ty_long(0);
                } else {
                    n->ty = (n->lhs->ty->kind == TY_ARRAY) ? ty_ptr(a, n->lhs->ty->base) : n->lhs->ty;
                }
            } else {
                n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            }
            break;

        case ND_MUL: case ND_DIV: case ND_MOD:
        case ND_SHL: case ND_SHR:
        case ND_BITAND: case ND_BITOR: case ND_BITXOR:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            n->ty = usual_arith_conv(n->lhs->ty, n->rhs->ty);
            break;

        case ND_EQ: case ND_NE: case ND_LT: case ND_LE: case ND_GT: case ND_GE:
        case ND_LAND: case ND_LOR:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            n->ty = ty_int(0);
            break;

        case ND_ASSIGN:
        case ND_COMPOUND_ASSIGN:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            n->ty = n->lhs->ty;
            break;

        case ND_PRE_INC: case ND_PRE_DEC:
        case ND_POST_INC: case ND_POST_DEC:
            check_node(a, n->lhs);
            n->ty = n->lhs->ty;
            break;

        case ND_COND:
            check_node(a, n->cond);
            check_node(a, n->then_b);
            check_node(a, n->else_b);
            n->ty = n->then_b->ty ? n->then_b->ty : n->else_b->ty;
            break;

        case ND_COMMA:
            check_node(a, n->lhs);
            check_node(a, n->rhs);
            n->ty = n->rhs->ty;
            break;

        case ND_CALL:
            check_node(a, n->lhs);
            for (node_t *arg = n->args; arg; arg = arg->next) {
                check_node(a, arg);
            }
            if (n->lhs->ty && n->lhs->ty->kind == TY_FUNC) {
                n->ty = n->lhs->ty->ret_ty;
            } else if (n->lhs->ty && n->lhs->ty->kind == TY_PTR &&
                       n->lhs->ty->base && n->lhs->ty->base->kind == TY_FUNC) {
                n->ty = n->lhs->ty->base->ret_ty;
            } else {
                n->ty = ty_int(0);
            }
            break;
    }
}

void sema_check(mcc_arena_t *arena, prog_t *prog) {
    if (!prog) return;
    for (global_var_t *gv = prog->globals; gv; gv = gv->next) {
        if (gv->init_expr) check_node(arena, gv->init_expr);
    }
    for (func_t *fn = prog->funcs; fn; fn = fn->next) {
        check_node(arena, fn->body);
    }
}
