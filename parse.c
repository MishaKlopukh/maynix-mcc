/*
 * parse.c — Recursive-descent C Parser for mcc (word-addressable MAYN32/MAYN64)
 */
#include "ast.h"

/* -------------------------------------------------------------------------- */
/* Primitive Types (MAYN is word-addressable: every scalar & ptr is 1 word)   */
/* -------------------------------------------------------------------------- */
static type_t t_void   = { .kind = TY_VOID,  .size = 0, .align = 1 };
static type_t t_bool   = { .kind = TY_BOOL,  .size = 1, .align = 1, .is_unsigned = 1 };
static type_t t_schar  = { .kind = TY_CHAR,  .size = 1, .align = 1, .is_unsigned = 0 };
static type_t t_uchar  = { .kind = TY_CHAR,  .size = 1, .align = 1, .is_unsigned = 1 };
static type_t t_sshort = { .kind = TY_SHORT, .size = 1, .align = 1, .is_unsigned = 0 };
static type_t t_ushort = { .kind = TY_SHORT, .size = 1, .align = 1, .is_unsigned = 1 };
static type_t t_sint   = { .kind = TY_INT,   .size = 1, .align = 1, .is_unsigned = 0 };
static type_t t_uint   = { .kind = TY_INT,   .size = 1, .align = 1, .is_unsigned = 1 };
static type_t t_slong  = { .kind = TY_LONG,  .size = 1, .align = 1, .is_unsigned = 0 };
static type_t t_ulong  = { .kind = TY_LONG,  .size = 1, .align = 1, .is_unsigned = 1 };
static type_t t_float  = { .kind = TY_FLOAT, .size = 1, .align = 1, .is_unsigned = 0 };

type_t *ty_void(void) { return &t_void; }
type_t *ty_bool(void) { return &t_bool; }
type_t *ty_char(int u) { return u ? &t_uchar : &t_schar; }
type_t *ty_short(int u) { return u ? &t_ushort : &t_sshort; }
type_t *ty_int(int u) { return u ? &t_uint : &t_sint; }
type_t *ty_long(int u) { return u ? &t_ulong : &t_slong; }
type_t *ty_float(void) { return &t_float; }

type_t *ty_ptr(mcc_arena_t *a, type_t *base) {
    type_t *t = arena_alloc(a, sizeof(type_t));
    t->kind = TY_PTR;
    t->size = 1;
    t->align = 1;
    t->base = base;
    t->is_unsigned = 1;
    return t;
}

type_t *ty_array(mcc_arena_t *a, type_t *base, int len) {
    type_t *t = arena_alloc(a, sizeof(type_t));
    t->kind = TY_ARRAY;
    t->size = base->size * len;
    t->align = 1;
    t->base = base;
    t->array_len = len;
    return t;
}

int ty_is_int(type_t *t) {
    if (!t) return 0;
    return t->kind == TY_BOOL || t->kind == TY_CHAR || t->kind == TY_SHORT ||
           t->kind == TY_INT  || t->kind == TY_LONG || t->kind == TY_ENUM;
}

int ty_is_float(type_t *t) {
    return t && t->kind == TY_FLOAT;
}

int ty_is_scalar(type_t *t) {
    if (!t) return 0;
    return ty_is_int(t) || ty_is_float(t) || t->kind == TY_PTR;
}

int ty_is_aggregate(type_t *t) {
    if (!t) return 0;
    return t->kind == TY_ARRAY || t->kind == TY_STRUCT || t->kind == TY_UNION;
}

/* -------------------------------------------------------------------------- */
/* Parser State & Scopes                                                      */
/* -------------------------------------------------------------------------- */
typedef struct scope_sym {
    sym_t *sym;
    struct scope_sym *next;
} scope_sym_t;

typedef struct scope_tag {
    const char *name;
    type_t *ty;
    struct scope_tag *next;
} scope_tag_t;

typedef struct scope {
    scope_sym_t *syms;
    scope_tag_t *tags;
    struct scope *parent;
} scope_t;

typedef struct {
    mcc_arena_t *arena;
    token_t *tok;
    scope_t *scope;
    func_t *cur_func;
    global_var_t *globals;
    global_var_t *g_tail;
    int next_sym_id;
    int next_str_id;
    int next_static_id;
    str_lit_t *strings;
    str_lit_t *strings_tail;
} parser_t;

static void enter_scope(parser_t *p) {
    scope_t *s = arena_alloc(p->arena, sizeof(scope_t));
    s->parent = p->scope;
    p->scope = s;
}

static void leave_scope(parser_t *p) {
    p->scope = p->scope->parent;
}

static sym_t *find_sym(parser_t *p, const char *name) {
    if (!name) return NULL;
    for (scope_t *s = p->scope; s; s = s->parent) {
        for (scope_sym_t *ss = s->syms; ss; ss = ss->next) {
            if (ss->sym->name && strcmp(ss->sym->name, name) == 0) return ss->sym;
        }
    }
    return NULL;
}

static sym_t *find_sym_cur_scope(parser_t *p, const char *name) {
    if (!name || !p->scope) return NULL;
    for (scope_sym_t *ss = p->scope->syms; ss; ss = ss->next) {
        if (ss->sym->name && strcmp(ss->sym->name, name) == 0) return ss->sym;
    }
    return NULL;
}

static type_t *find_tag(parser_t *p, const char *name) {
    for (scope_t *s = p->scope; s; s = s->parent) {
        for (scope_tag_t *st = s->tags; st; st = st->next) {
            if (strcmp(st->name, name) == 0) return st->ty;
        }
    }
    return NULL;
}

static type_t *find_tag_cur_scope(parser_t *p, const char *name) {
    for (scope_tag_t *st = p->scope->tags; st; st = st->next) {
        if (strcmp(st->name, name) == 0) return st->ty;
    }
    return NULL;
}

static void push_sym(parser_t *p, sym_t *sym) {
    scope_sym_t *ss = arena_alloc(p->arena, sizeof(scope_sym_t));
    ss->sym = sym;
    ss->next = p->scope->syms;
    p->scope->syms = ss;
}

static void push_tag(parser_t *p, const char *name, type_t *ty) {
    scope_tag_t *st = arena_alloc(p->arena, sizeof(scope_tag_t));
    st->name = name;
    st->ty = ty;
    st->next = p->scope->tags;
    p->scope->tags = st;
}

static void add_global_var(parser_t *p, global_var_t *gv) {
    if (p->g_tail) p->g_tail->next = gv;
    else p->globals = gv;
    p->g_tail = gv;
}

static int at(parser_t *p, tok_kind_t k) { return p->tok->kind == k; }

static int consume(parser_t *p, tok_kind_t k) {
    if (p->tok->kind == k) {
        p->tok = p->tok->next;
        return 1;
    }
    return 0;
}

static token_t *expect(parser_t *p, tok_kind_t k, const char *msg) {
    if (p->tok->kind != k) {
        mcc_error_at(p->tok->file, p->tok->line, p->tok->col, "expected %s before '%s'", msg, p->tok->text);
        mcc_diag_finish();
    }
    token_t *t = p->tok;
    p->tok = p->tok->next;
    return t;
}

static node_t *new_node(parser_t *p, node_kind_t k, token_t *t) {
    node_t *n = arena_alloc(p->arena, sizeof(node_t));
    n->kind = k;
    n->file = t ? t->file : p->tok->file;
    n->line = t ? t->line : p->tok->line;
    n->col = t ? t->col : p->tok->col;
    return n;
}

static str_lit_t *add_str_lit(parser_t *p, const char *data, size_t len) {
    str_lit_t *sl = arena_alloc(p->arena, sizeof(str_lit_t));
    sl->id = p->next_str_id++;
    sl->data = data;
    sl->len = len;
    if (p->strings_tail) p->strings_tail->next = sl;
    else p->strings = sl;
    p->strings_tail = sl;
    return sl;
}

/* Forward declarations */
static type_t *parse_declspec(parser_t *p, int *is_static, int *is_extern, int *is_typedef, int *is_inline);
static type_t *parse_declarator(parser_t *p, type_t *base, const char **name_out);
static type_t *parse_typename(parser_t *p);
static node_t *parse_expr(parser_t *p);
static node_t *parse_assign(parser_t *p);
static node_t *parse_cond(parser_t *p);
static node_t *parse_stmt(parser_t *p);
static node_t *parse_compound_stmt(parser_t *p);
static node_t *parse_initializer(parser_t *p, type_t *ty);

static int is_typename(parser_t *p) {
    switch (p->tok->kind) {
        case TOK_VOID: case TOK_CHAR: case TOK_SHORT: case TOK_INT:
        case TOK_LONG: case TOK_FLOAT: case TOK_DOUBLE:
        case TOK_SIGNED: case TOK_UNSIGNED: case TOK_BOOL:
        case TOK_CONST: case TOK_VOLATILE: case TOK_STATIC: case TOK_EXTERN:
        case TOK_INLINE: case TOK_REGISTER: case TOK_STRUCT: case TOK_UNION:
        case TOK_ENUM: case TOK_TYPEDEF:
            return 1;
        case TOK_IDENT: {
            sym_t *s = find_sym(p, p->tok->text);
            return s && s->kind == SYM_TYPEDEF;
        }
        default:
            return 0;
    }
}

/* -------------------------------------------------------------------------- */
/* Constant Expression Evaluator (for array sizes, enum values, case labels)  */
/* -------------------------------------------------------------------------- */
static mcc_word_t eval_const_expr(node_t *n) {
    if (!n) return 0;
    switch (n->kind) {
        case ND_NUM: return (mcc_word_t)n->ival;
        case ND_NEG: return -eval_const_expr(n->lhs);
        case ND_NOT: return !eval_const_expr(n->lhs);
        case ND_BITNOT: return ~eval_const_expr(n->lhs);
        case ND_ADD: return eval_const_expr(n->lhs) + eval_const_expr(n->rhs);
        case ND_SUB: return eval_const_expr(n->lhs) - eval_const_expr(n->rhs);
        case ND_MUL: return eval_const_expr(n->lhs) * eval_const_expr(n->rhs);
        case ND_DIV: {
            mcc_word_t r = eval_const_expr(n->rhs);
#ifdef __MAYN__
            return r ? (mcc_word_t)u_sdiv((int)eval_const_expr(n->lhs), (int)r) : 0;
#else
            return r ? eval_const_expr(n->lhs) / r : 0;
#endif
        }
        case ND_MOD: {
            mcc_word_t r = eval_const_expr(n->rhs);
#ifdef __MAYN__
            return r ? (mcc_word_t)u_smod((int)eval_const_expr(n->lhs), (int)r) : 0;
#else
            return r ? eval_const_expr(n->lhs) % r : 0;
#endif
        }
        case ND_SHL: return eval_const_expr(n->lhs) << eval_const_expr(n->rhs);
        case ND_SHR: return eval_const_expr(n->lhs) >> eval_const_expr(n->rhs);
        case ND_BITAND: return eval_const_expr(n->lhs) & eval_const_expr(n->rhs);
        case ND_BITOR: return eval_const_expr(n->lhs) | eval_const_expr(n->rhs);
        case ND_BITXOR: return eval_const_expr(n->lhs) ^ eval_const_expr(n->rhs);
        case ND_EQ: return eval_const_expr(n->lhs) == eval_const_expr(n->rhs);
        case ND_NE: return eval_const_expr(n->lhs) != eval_const_expr(n->rhs);
        case ND_LT: return eval_const_expr(n->lhs) < eval_const_expr(n->rhs);
        case ND_LE: return eval_const_expr(n->lhs) <= eval_const_expr(n->rhs);
        case ND_GT: return eval_const_expr(n->lhs) > eval_const_expr(n->rhs);
        case ND_GE: return eval_const_expr(n->lhs) >= eval_const_expr(n->rhs);
        case ND_LAND: return (eval_const_expr(n->lhs) && eval_const_expr(n->rhs)) ? 1 : 0;
        case ND_LOR: return (eval_const_expr(n->lhs) || eval_const_expr(n->rhs)) ? 1 : 0;
        case ND_COND: return eval_const_expr(n->cond) ? eval_const_expr(n->then_b) : eval_const_expr(n->else_b);
        case ND_CAST: return eval_const_expr(n->lhs);
        default:
            mcc_die(n->file, n->line, "not a compile-time constant expression");
            return 0;
    }
}

/* -------------------------------------------------------------------------- */
/* Struct / Union / Enum Parsing                                              */
/* -------------------------------------------------------------------------- */
static type_t *parse_struct_union(parser_t *p, int is_union) {
    const char *tag = NULL;
    if (at(p, TOK_IDENT)) {
        tag = p->tok->text;
        p->tok = p->tok->next;
    }

    if (tag && !at(p, TOK_LBRACE)) {
        type_t *t = find_tag(p, tag);
        if (!t) {
            t = arena_alloc(p->arena, sizeof(type_t));
            t->kind = is_union ? TY_UNION : TY_STRUCT;
            t->tag = tag;
            t->align = 1;
            push_tag(p, tag, t);
        }
        return t;
    }

    type_t *t = tag ? find_tag_cur_scope(p, tag) : NULL;
    if (!t) {
        t = arena_alloc(p->arena, sizeof(type_t));
        t->kind = is_union ? TY_UNION : TY_STRUCT;
        t->tag = tag;
        t->align = 1;
        if (tag) push_tag(p, tag, t);
    }

    expect(p, TOK_LBRACE, "'{'");
    member_t head;
    memset(&head, 0, sizeof(head));
    member_t *cur = &head;
    int offset = 0;
    int max_size = 0;

    while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF)) {
        type_t *base = parse_declspec(p, NULL, NULL, NULL, NULL);
        int first = 1;
        while (!consume(p, TOK_SEMI)) {
            if (!first) expect(p, TOK_COMMA, "','");
            first = 0;
            const char *mname = NULL;
            type_t *mty = parse_declarator(p, base, &mname);
            int bit_width = 0;
            if (consume(p, TOK_COLON)) {
                bit_width = (int)eval_const_expr(parse_cond(p));
            }
            member_t *m = arena_alloc(p->arena, sizeof(member_t));
            m->name = mname;
            m->ty = mty;
            m->bit_width = bit_width;
            if (is_union) {
                m->offset = 0;
                if (mty->size > max_size) max_size = mty->size;
            } else {
                m->offset = offset;
                offset += mty->size;
            }
            cur = cur->next = m;
        }
    }
    expect(p, TOK_RBRACE, "'}'");
    t->members = head.next;
    t->align = 1;
    t->size = is_union ? max_size : offset;
    return t;
}

static type_t *parse_enum(parser_t *p) {
    const char *tag = NULL;
    if (at(p, TOK_IDENT)) {
        tag = p->tok->text;
        p->tok = p->tok->next;
    }
    if (tag && !at(p, TOK_LBRACE)) {
        return ty_int(0);
    }
    expect(p, TOK_LBRACE, "'{'");
    mcc_word_t val = 0;
    while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF)) {
        token_t *id = expect(p, TOK_IDENT, "enum identifier");
        if (consume(p, TOK_ASSIGN)) {
            val = eval_const_expr(parse_cond(p));
        }
        sym_t *s = arena_alloc(p->arena, sizeof(sym_t));
        s->kind = SYM_ENUM_CONST;
        s->name = id->text;
        s->ty = ty_int(0);
        s->enum_val = val++;
        push_sym(p, s);
        if (!consume(p, TOK_COMMA)) break;
    }
    expect(p, TOK_RBRACE, "'}'");
    return ty_int(0);
}

/* -------------------------------------------------------------------------- */
/* Type Specifiers & Declarators                                              */
/* -------------------------------------------------------------------------- */
static type_t *parse_declspec(parser_t *p, int *is_static, int *is_extern, int *is_typedef, int *is_inline) {
    int c_void = 0, c_bool = 0, c_char = 0, c_short = 0, c_int = 0, c_long = 0;
    int c_float = 0, c_signed = 0, c_unsigned = 0, c_other = 0;
    int is_const = 0, is_vol = 0;
    type_t *ty = ty_int(0);

    while (is_typename(p)) {
        if (consume(p, TOK_STATIC))   { if (is_static) *is_static = 1; continue; }
        if (consume(p, TOK_EXTERN))   { if (is_extern) *is_extern = 1; continue; }
        if (consume(p, TOK_TYPEDEF))  { if (is_typedef) *is_typedef = 1; continue; }
        if (consume(p, TOK_INLINE))   { if (is_inline) *is_inline = 1; continue; }
        if (consume(p, TOK_CONST))    { is_const = 1; continue; }
        if (consume(p, TOK_VOLATILE)) { is_vol = 1; continue; }
        if (consume(p, TOK_REGISTER)) { continue; }

        if (at(p, TOK_STRUCT) || at(p, TOK_UNION)) {
            if (c_other) break;
            int is_u = at(p, TOK_UNION);
            p->tok = p->tok->next;
            ty = parse_struct_union(p, is_u);
            c_other = 1;
            continue;
        }
        if (at(p, TOK_ENUM)) {
            if (c_other) break;
            p->tok = p->tok->next;
            ty = parse_enum(p);
            c_other = 1;
            continue;
        }
        if (at(p, TOK_IDENT)) {
            if (c_void || c_bool || c_char || c_short || c_int || c_long || c_signed || c_unsigned || c_other) break;
            sym_t *s = find_sym(p, p->tok->text);
            if (!s || s->kind != SYM_TYPEDEF) break;
            ty = s->ty;
            p->tok = p->tok->next;
            c_other = 1;
            continue;
        }

        if (consume(p, TOK_VOID)) c_void++;
        else if (consume(p, TOK_BOOL)) c_bool++;
        else if (consume(p, TOK_CHAR)) c_char++;
        else if (consume(p, TOK_SHORT)) c_short++;
        else if (consume(p, TOK_INT)) c_int++;
        else if (consume(p, TOK_LONG)) c_long++;
        else if (consume(p, TOK_FLOAT) || consume(p, TOK_DOUBLE)) c_float++;
        else if (consume(p, TOK_SIGNED)) c_signed++;
        else if (consume(p, TOK_UNSIGNED)) c_unsigned++;
        else break;

        int u = (c_unsigned > 0);
        if (c_void) ty = ty_void();
        else if (c_bool) ty = ty_bool();
        else if (c_float) ty = ty_float();
        else if (c_char) ty = ty_char(u);
        else if (c_short) ty = ty_short(u);
        else if (c_long) ty = ty_long(u);
        else ty = ty_int(u);
    }
    (void)is_const;
    if (is_vol) {
        type_t *vty = arena_alloc(p->arena, sizeof(type_t));
        *vty = *ty;
        vty->is_volatile = 1;
        return vty;
    }
    return ty;
}

static type_t *parse_type_suffix(parser_t *p, type_t *ty) {
    if (consume(p, TOK_LPAREN)) {
        sym_t head;
        memset(&head, 0, sizeof(head));
        sym_t *cur = &head;
        int is_var = 0;
        int has_proto = 0;
        if (!at(p, TOK_RPAREN)) {
            has_proto = 1;
            if (at(p, TOK_VOID) && p->tok->next->kind == TOK_RPAREN) {
                p->tok = p->tok->next;
            } else {
                for (;;) {
                    if (consume(p, TOK_ELLIPSIS)) {
                        is_var = 1;
                        break;
                    }
                    type_t *pty = parse_declspec(p, NULL, NULL, NULL, NULL);
                    token_t *ptok = p->tok;
                    const char *pname = NULL;
                    pty = parse_declarator(p, pty, &pname);
                    if (pty->kind == TY_ARRAY) pty = ty_ptr(p->arena, pty->base);
                    sym_t *ps = arena_alloc(p->arena, sizeof(sym_t));
                    ps->kind = SYM_VAR;
                    ps->name = pname;
                    ps->ty = pty;
                    ps->is_param = 1;
                    ps->file = ptok->file;
                    ps->line = ptok->line;
                    ps->col = ptok->col;
                    cur = cur->next = ps;
                    if (!consume(p, TOK_COMMA)) break;
                }
            }
        }
        expect(p, TOK_RPAREN, "')'");
        type_t *fty = arena_alloc(p->arena, sizeof(type_t));
        fty->kind = TY_FUNC;
        fty->ret_ty = ty;
        fty->params = head.next;
        fty->is_variadic = is_var;
        fty->has_proto = has_proto;
        fty->size = 1;
        fty->align = 1;
        return fty;
    }
    if (consume(p, TOK_LBRACK)) {
        int len = 0;
        if (!at(p, TOK_RBRACK)) {
            len = (int)eval_const_expr(parse_cond(p));
        }
        expect(p, TOK_RBRACK, "']'");
        type_t *elem = parse_type_suffix(p, ty);
        return ty_array(p->arena, elem, len);
    }
    return ty;
}

static type_t *parse_declarator(parser_t *p, type_t *base, const char **name_out) {
    while (consume(p, TOK_STAR)) {
        while (consume(p, TOK_CONST) || consume(p, TOK_VOLATILE)) {}
        base = ty_ptr(p->arena, base);
    }

    if (at(p, TOK_LPAREN)) {
        token_t *saved = p->tok;
        token_t *next = p->tok->next;
        if (next->kind == TOK_STAR || next->kind == TOK_LPAREN) {
            p->tok = next;
            const char *dummy = NULL;
            type_t placeholder;
            memset(&placeholder, 0, sizeof(placeholder));
            type_t *inner = parse_declarator(p, &placeholder, &dummy);
            if (at(p, TOK_RPAREN)) {
                p->tok = p->tok->next;
                type_t *outer = parse_type_suffix(p, base);
                if (inner == &placeholder) {
                    if (name_out) *name_out = dummy;
                    return outer;
                }
                type_t *cur = inner;
                while (cur) {
                    if (cur->kind == TY_PTR || cur->kind == TY_ARRAY) {
                        if (cur->base == &placeholder) { cur->base = outer; break; }
                        cur = cur->base;
                    } else if (cur->kind == TY_FUNC) {
                        if (cur->ret_ty == &placeholder) { cur->ret_ty = outer; break; }
                        cur = cur->ret_ty;
                    } else {
                        break;
                    }
                }
                if (name_out) *name_out = dummy;
                return inner;
            }
            p->tok = saved;
        }
    }

    if (at(p, TOK_IDENT)) {
        if (name_out) *name_out = p->tok->text;
        p->tok = p->tok->next;
    }
    return parse_type_suffix(p, base);
}

static type_t *parse_typename(parser_t *p) {
    type_t *ty = parse_declspec(p, NULL, NULL, NULL, NULL);
    return parse_declarator(p, ty, NULL);
}

/* -------------------------------------------------------------------------- */
/* Initializer Lists ({ ... }, designated .field = val, nested, string)       */
/* -------------------------------------------------------------------------- */
static void append_init_item(node_t *list, node_t **tail, node_t *item) {
    item->next = NULL;
    if (*tail) (*tail)->next = item;
    else list->init_items = item;
    *tail = item;
}

static void parse_init_into(parser_t *p, type_t *ty, int base_off, node_t *list, node_t **tail, int *max_elems_out) {
    token_t *t = p->tok;
    if (ty->kind == TY_ARRAY && at(p, TOK_STR) && ty->base->kind == TY_CHAR) {
        token_t *st = p->tok;
        p->tok = p->tok->next;
        int n = (int)st->len + 1;
        for (int i = 0; i < n; i++) {
            if (ty->array_len > 0 && i >= ty->array_len) break;
            node_t *item = new_node(p, ND_NUM, st);
            item->ival = (i < (int)st->len) ? (unsigned char)st->text[i] : 0;
            item->ty = ty_char(0);
            item->init_offset = base_off + i;
            append_init_item(list, tail, item);
        }
        if (max_elems_out && n > *max_elems_out) *max_elems_out = n;
        return;
    }

    if (consume(p, TOK_LBRACE)) {
        if (ty->kind == TY_ARRAY) {
            int idx = 0;
            int max_idx = 0;
            while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF)) {
                if (consume(p, TOK_LBRACK)) {
                    idx = (int)eval_const_expr(parse_cond(p));
                    expect(p, TOK_RBRACK, "']'");
                    expect(p, TOK_ASSIGN, "'='");
                }
                int off = base_off + idx * ty->base->size;
                parse_init_into(p, ty->base, off, list, tail, NULL);
                idx++;
                if (idx > max_idx) max_idx = idx;
                if (!consume(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RBRACE, "'}'");
            if (max_elems_out && max_idx > *max_elems_out) *max_elems_out = max_idx;
            return;
        }
        if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
            member_t *m = ty->members;
            while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF)) {
                if (consume(p, TOK_DOT)) {
                    token_t *id = expect(p, TOK_IDENT, "member name");
                    expect(p, TOK_ASSIGN, "'='");
                    member_t *found = ty->members;
                    while (found && (!found->name || strcmp(found->name, id->text) != 0)) {
                        found = found->next;
                    }
                    if (!found) mcc_die(id->file, id->line, "no member named '%s'", id->text);
                    m = found;
                }
                if (m) {
                    parse_init_into(p, m->ty, base_off + m->offset, list, tail, NULL);
                    m = m->next;
                } else {
                    parse_assign(p);
                }
                if (!consume(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RBRACE, "'}'");
            return;
        }
        /* Scalar inside braces: { expr } */
        if (!at(p, TOK_RBRACE)) {
            node_t *expr = parse_assign(p);
            expr->init_offset = base_off;
            append_init_item(list, tail, expr);
            consume(p, TOK_COMMA);
        }
        expect(p, TOK_RBRACE, "'}'");
        return;
    }

    node_t *expr = parse_assign(p);
    expr->init_offset = base_off;
    append_init_item(list, tail, expr);
    (void)t;
}

static node_t *parse_initializer(parser_t *p, type_t *ty) {
    if (at(p, TOK_LBRACE) || (ty->kind == TY_ARRAY && at(p, TOK_STR) && ty->base->kind == TY_CHAR)) {
        token_t *t = p->tok;
        node_t *list = new_node(p, ND_INIT_LIST, t);
        node_t *tail = NULL;
        int max_elems = 0;
        parse_init_into(p, ty, 0, list, &tail, &max_elems);
        if (ty->kind == TY_ARRAY && ty->array_len == 0) {
            ty->array_len = max_elems > 0 ? max_elems : 1;
            ty->size = ty->array_len * ty->base->size;
        }
        list->ty = ty;
        return list;
    }
    return parse_assign(p);
}

/* -------------------------------------------------------------------------- */
/* Expressions                                                                */
/* -------------------------------------------------------------------------- */
static node_t *parse_primary(parser_t *p) {
    token_t *t = p->tok;
    if (consume(p, TOK_LPAREN)) {
        node_t *n = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        if (n) n->is_paren = 1;
        return n;
    }
    if (at(p, TOK_NUM)) {
        p->tok = p->tok->next;
        node_t *n = new_node(p, ND_NUM, t);
        n->ival = t->ival;
        n->ty = t->is_long ? ty_long(t->is_unsigned) : ty_int(t->is_unsigned);
        return n;
    }
    if (at(p, TOK_FLOAT_LIT)) {
        p->tok = p->tok->next;
        node_t *n = new_node(p, ND_FLOAT, t);
        n->fval = t->fval;
        n->ival = (mcc_uword_t)t->fval;
        n->ty = ty_float();
        return n;
    }
    if (at(p, TOK_STR)) {
        p->tok = p->tok->next;
        str_lit_t *sl = add_str_lit(p, t->text, t->len);
        node_t *n = new_node(p, ND_STR, t);
        n->sval = t->text;
        n->slen = t->len;
        n->str_id = sl->id;
        n->ty = ty_ptr(p->arena, ty_char(0));
        return n;
    }
    if (at(p, TOK_IDENT)) {
        p->tok = p->tok->next;
        sym_t *s = find_sym(p, t->text);
        if (!s) {
            mcc_error_at(t->file, t->line, t->col, "use of undeclared identifier '%s'", t->text);
            node_t *err = new_node(p, ND_NUM, t);
            err->ival = 0;
            err->ty = ty_int(0);
            return err;
        }
        if (s->kind == SYM_ENUM_CONST) {
            node_t *n = new_node(p, ND_NUM, t);
            n->ival = (mcc_uword_t)s->enum_val;
            n->ty = ty_int(0);
            return n;
        }
        node_t *n = new_node(p, ND_VAR, t);
        n->sym = s;
        n->ty = s->ty;
        return n;
    }
    mcc_die(t->file, t->line, "unexpected token '%s' in expression", t->text);
    return NULL;
}

static node_t *parse_postfix(parser_t *p) {
    node_t *n = parse_primary(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_LPAREN)) {
            node_t head;
            memset(&head, 0, sizeof(head));
            node_t *cur = &head;
            while (!at(p, TOK_RPAREN) && !at(p, TOK_EOF)) {
                cur = cur->next = parse_assign(p);
                if (!consume(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RPAREN, "')'");
            node_t *c = new_node(p, ND_CALL, t);
            c->lhs = n;
            c->args = head.next;
            n = c;
            continue;
        }
        if (consume(p, TOK_LBRACK)) {
            node_t *idx = parse_expr(p);
            expect(p, TOK_RBRACK, "']'");
            node_t *add = new_node(p, ND_ADD, t);
            add->lhs = n;
            add->rhs = idx;
            node_t *deref = new_node(p, ND_DEREF, t);
            deref->lhs = add;
            n = deref;
            continue;
        }
        if (consume(p, TOK_DOT)) {
            token_t *id = expect(p, TOK_IDENT, "member name");
            node_t *m = new_node(p, ND_MEMBER, id);
            m->lhs = n;
            m->label = id->text;
            n = m;
            continue;
        }
        if (consume(p, TOK_ARROW)) {
            token_t *id = expect(p, TOK_IDENT, "member name");
            node_t *deref = new_node(p, ND_DEREF, t);
            deref->lhs = n;
            node_t *m = new_node(p, ND_MEMBER, id);
            m->lhs = deref;
            m->label = id->text;
            n = m;
            continue;
        }
        if (consume(p, TOK_INC)) {
            node_t *inc = new_node(p, ND_POST_INC, t);
            inc->lhs = n;
            n = inc;
            continue;
        }
        if (consume(p, TOK_DEC)) {
            node_t *dec = new_node(p, ND_POST_DEC, t);
            dec->lhs = n;
            n = dec;
            continue;
        }
        break;
    }
    return n;
}

static node_t *parse_unary(parser_t *p) {
    token_t *t = p->tok;
    if (consume(p, TOK_PLUS)) return parse_unary(p);
    if (consume(p, TOK_MINUS)) {
        node_t *n = new_node(p, ND_NEG, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_BANG)) {
        node_t *n = new_node(p, ND_NOT, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_TILDE)) {
        node_t *n = new_node(p, ND_BITNOT, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_AMP)) {
        node_t *n = new_node(p, ND_ADDR, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_STAR)) {
        node_t *n = new_node(p, ND_DEREF, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_INC)) {
        node_t *n = new_node(p, ND_PRE_INC, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_DEC)) {
        node_t *n = new_node(p, ND_PRE_DEC, t);
        n->lhs = parse_unary(p);
        return n;
    }
    if (consume(p, TOK_SIZEOF)) {
        if (at(p, TOK_LPAREN)) {
            token_t *saved = p->tok;
            p->tok = p->tok->next;
            if (is_typename(p)) {
                type_t *ty = parse_typename(p);
                expect(p, TOK_RPAREN, "')'");
                node_t *n = new_node(p, ND_NUM, t);
                n->ival = (mcc_uword_t)ty->size;
                n->ty = ty_long(1);
                return n;
            }
            p->tok = saved;
        }
        node_t *expr = parse_unary(p);
        node_t *n = new_node(p, ND_NUM, t);
        n->lhs = expr;
        n->ty = ty_long(1);
        return n;
    }
    if (at(p, TOK_LPAREN)) {
        token_t *saved = p->tok;
        p->tok = p->tok->next;
        if (is_typename(p)) {
            type_t *ty = parse_typename(p);
            expect(p, TOK_RPAREN, "')'");
            if (at(p, TOK_LBRACE)) {
                /* Compound literal (type){ ... } */
                return parse_initializer(p, ty);
            }
            node_t *n = new_node(p, ND_CAST, t);
            n->ty = ty;
            n->lhs = parse_unary(p);
            return n;
        }
        p->tok = saved;
    }
    return parse_postfix(p);
}

static node_t *make_binop(parser_t *p, node_kind_t k, token_t *t, node_t *l, node_t *r) {
    node_t *n = new_node(p, k, t);
    n->lhs = l;
    n->rhs = r;
    return n;
}

static node_t *parse_mul(parser_t *p) {
    node_t *n = parse_unary(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_STAR)) n = make_binop(p, ND_MUL, t, n, parse_unary(p));
        else if (consume(p, TOK_SLASH)) n = make_binop(p, ND_DIV, t, n, parse_unary(p));
        else if (consume(p, TOK_PERCENT)) n = make_binop(p, ND_MOD, t, n, parse_unary(p));
        else break;
    }
    return n;
}

static node_t *parse_add(parser_t *p) {
    node_t *n = parse_mul(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_PLUS)) n = make_binop(p, ND_ADD, t, n, parse_mul(p));
        else if (consume(p, TOK_MINUS)) n = make_binop(p, ND_SUB, t, n, parse_mul(p));
        else break;
    }
    return n;
}

static node_t *parse_shift(parser_t *p) {
    node_t *n = parse_add(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_LSHIFT)) n = make_binop(p, ND_SHL, t, n, parse_add(p));
        else if (consume(p, TOK_RSHIFT)) n = make_binop(p, ND_SHR, t, n, parse_add(p));
        else break;
    }
    return n;
}

static node_t *parse_rel(parser_t *p) {
    node_t *n = parse_shift(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_LT)) n = make_binop(p, ND_LT, t, n, parse_shift(p));
        else if (consume(p, TOK_LE)) n = make_binop(p, ND_LE, t, n, parse_shift(p));
        else if (consume(p, TOK_GT)) n = make_binop(p, ND_GT, t, n, parse_shift(p));
        else if (consume(p, TOK_GE)) n = make_binop(p, ND_GE, t, n, parse_shift(p));
        else break;
    }
    return n;
}

static node_t *parse_eq(parser_t *p) {
    node_t *n = parse_rel(p);
    for (;;) {
        token_t *t = p->tok;
        if (consume(p, TOK_EQ)) n = make_binop(p, ND_EQ, t, n, parse_rel(p));
        else if (consume(p, TOK_NE)) n = make_binop(p, ND_NE, t, n, parse_rel(p));
        else break;
    }
    return n;
}

static node_t *parse_bitand(parser_t *p) {
    node_t *n = parse_eq(p);
    while (at(p, TOK_AMP)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_BITAND, t, n, parse_eq(p));
    }
    return n;
}

static node_t *parse_bitxor(parser_t *p) {
    node_t *n = parse_bitand(p);
    while (at(p, TOK_CARET)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_BITXOR, t, n, parse_bitand(p));
    }
    return n;
}

static node_t *parse_bitor(parser_t *p) {
    node_t *n = parse_bitxor(p);
    while (at(p, TOK_PIPE)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_BITOR, t, n, parse_bitxor(p));
    }
    return n;
}

static node_t *parse_land(parser_t *p) {
    node_t *n = parse_bitor(p);
    while (at(p, TOK_LAND)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_LAND, t, n, parse_bitor(p));
    }
    return n;
}

static node_t *parse_lor(parser_t *p) {
    node_t *n = parse_land(p);
    while (at(p, TOK_LOR)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_LOR, t, n, parse_land(p));
    }
    return n;
}

static node_t *parse_cond(parser_t *p) {
    node_t *n = parse_lor(p);
    if (at(p, TOK_QMARK)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        node_t *c = new_node(p, ND_COND, t);
        c->cond = n;
        c->then_b = parse_expr(p);
        expect(p, TOK_COLON, "':'");
        c->else_b = parse_cond(p);
        return c;
    }
    return n;
}

static node_t *parse_assign(parser_t *p) {
    node_t *n = parse_cond(p);
    token_t *t = p->tok;
    if (consume(p, TOK_ASSIGN)) return make_binop(p, ND_ASSIGN, t, n, parse_assign(p));
    node_kind_t op = ND_NUM;
    if (consume(p, TOK_ADD_ASSIGN)) op = ND_ADD;
    else if (consume(p, TOK_SUB_ASSIGN)) op = ND_SUB;
    else if (consume(p, TOK_MUL_ASSIGN)) op = ND_MUL;
    else if (consume(p, TOK_DIV_ASSIGN)) op = ND_DIV;
    else if (consume(p, TOK_MOD_ASSIGN)) op = ND_MOD;
    else if (consume(p, TOK_LSH_ASSIGN)) op = ND_SHL;
    else if (consume(p, TOK_RSH_ASSIGN)) op = ND_SHR;
    else if (consume(p, TOK_AND_ASSIGN)) op = ND_BITAND;
    else if (consume(p, TOK_OR_ASSIGN)) op = ND_BITOR;
    else if (consume(p, TOK_XOR_ASSIGN)) op = ND_BITXOR;
    if (op != ND_NUM) {
        node_t *ca = make_binop(p, ND_COMPOUND_ASSIGN, t, n, parse_assign(p));
        ca->assign_op = op;
        return ca;
    }
    return n;
}

static node_t *parse_expr(parser_t *p) {
    node_t *n = parse_assign(p);
    while (at(p, TOK_COMMA)) {
        token_t *t = p->tok; p->tok = p->tok->next;
        n = make_binop(p, ND_COMMA, t, n, parse_assign(p));
    }
    return n;
}

/* -------------------------------------------------------------------------- */
/* Declarations & Statements                                                  */
/* -------------------------------------------------------------------------- */
static node_t *parse_local_decl(parser_t *p, node_t **tail_out) {
    int is_st = 0, is_ex = 0, is_td = 0;
    type_t *base = parse_declspec(p, &is_st, &is_ex, &is_td, NULL);
    node_t head;
    memset(&head, 0, sizeof(head));
    node_t *cur = &head;
    int first = 1;

    while (!consume(p, TOK_SEMI)) {
        if (!first) expect(p, TOK_COMMA, "','");
        first = 0;
        token_t *dtok = p->tok;
        const char *name = NULL;
        type_t *ty = parse_declarator(p, base, &name);
        if (!name) continue;

        sym_t *s = arena_alloc(p->arena, sizeof(sym_t));
        s->name = name;
        s->ty = ty;
        s->is_static = is_st;
        s->is_extern = is_ex;
        s->file = dtok->file;
        s->line = dtok->line;
        s->col = dtok->col;

        if (is_td) {
            s->kind = SYM_TYPEDEF;
            push_sym(p, s);
        } else if (is_ex) {
            s->kind = (ty->kind == TY_FUNC) ? SYM_FUNC : SYM_VAR;
            s->is_global = 1;
            push_sym(p, s);
        } else if (is_st) {
            /* Hoist local static variable to file-local global */
            char mname[128];
            mcc_fmt(mname, 128, "_ls_%s_%s_%d",
                    p->cur_func ? p->cur_func->name : "top",
                    name, p->next_static_id++);
            s->kind = SYM_VAR;
            s->is_global = 1;
            s->link_name = arena_strdup(p->arena, mname);
            push_sym(p, s);

            global_var_t *gv = arena_alloc(p->arena, sizeof(global_var_t));
            gv->sym = s;
            if (consume(p, TOK_ASSIGN)) {
                gv->init_expr = parse_initializer(p, s->ty);
            }
            add_global_var(p, gv);
        } else {
            /* Shadowing check against enclosing scopes within the same function */
            if (p->cur_func && p->scope && p->scope->parent) {
                sym_t *prev = NULL;
                for (scope_t *sc = p->scope->parent; sc && sc->parent; sc = sc->parent) {
                    for (scope_sym_t *ss = sc->syms; ss; ss = ss->next) {
                        if (ss->sym->kind == SYM_VAR && ss->sym->name &&
                            strcmp(ss->sym->name, name) == 0) {
                            prev = ss->sym;
                            break;
                        }
                    }
                    if (prev) break;
                }
                if (prev) {
                    mcc_warn_at(W_SHADOW, s->file, s->line, s->col,
                                "declaration of '%s' shadows a previous local", name);
                    if (prev->file && prev->line > 0) {
                        mcc_note_at(prev->file, prev->line, prev->col,
                                    "previous declaration of '%s' is here", name);
                    }
                }
            }
            s->kind = SYM_VAR;
            s->id = p->next_sym_id++;
            push_sym(p, s);
            if (p->cur_func) {
                s->next = p->cur_func->locals;
                p->cur_func->locals = s;
            }
            if (consume(p, TOK_ASSIGN)) {
                node_t *var = new_node(p, ND_VAR, dtok);
                var->sym = s;
                var->ty = s->ty;
                node_t *init = parse_initializer(p, s->ty);
                var->ty = s->ty;
                node_t *asgn = make_binop(p, ND_ASSIGN, dtok, var, init);
                asgn->is_decl_init = 1;
                node_t *st = new_node(p, ND_EXPR_STMT, dtok);
                st->lhs = asgn;
                cur = cur->next = st;
            }
        }
    }
    if (tail_out) *tail_out = cur;
    return head.next;
}

static node_t *parse_compound_stmt(parser_t *p) {
    token_t *t = expect(p, TOK_LBRACE, "'{'");
    enter_scope(p);
    node_t head;
    memset(&head, 0, sizeof(head));
    node_t *cur = &head;

    while (!at(p, TOK_RBRACE) && !at(p, TOK_EOF)) {
        if (is_typename(p)) {
            node_t *tail = NULL;
            node_t *decls = parse_local_decl(p, &tail);
            if (decls) {
                cur->next = decls;
                cur = tail;
            }
        } else {
            cur = cur->next = parse_stmt(p);
        }
    }
    expect(p, TOK_RBRACE, "'}'");
    leave_scope(p);
    node_t *blk = new_node(p, ND_BLOCK, t);
    blk->body = head.next;
    return blk;
}

static node_t *parse_stmt(parser_t *p) {
    token_t *t = p->tok;
    if (at(p, TOK_LBRACE)) return parse_compound_stmt(p);
    if (consume(p, TOK_RETURN)) {
        node_t *n = new_node(p, ND_RETURN, t);
        if (!at(p, TOK_SEMI)) n->lhs = parse_expr(p);
        expect(p, TOK_SEMI, "';'");
        return n;
    }
    if (consume(p, TOK_IF)) {
        node_t *n = new_node(p, ND_IF, t);
        expect(p, TOK_LPAREN, "'('");
        n->cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        n->then_b = parse_stmt(p);
        if (consume(p, TOK_ELSE)) n->else_b = parse_stmt(p);
        return n;
    }
    if (consume(p, TOK_WHILE)) {
        node_t *n = new_node(p, ND_WHILE, t);
        expect(p, TOK_LPAREN, "'('");
        n->cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        n->body = parse_stmt(p);
        return n;
    }
    if (consume(p, TOK_DO)) {
        node_t *n = new_node(p, ND_DO, t);
        n->body = parse_stmt(p);
        expect(p, TOK_WHILE, "'while'");
        expect(p, TOK_LPAREN, "'('");
        n->cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        expect(p, TOK_SEMI, "';'");
        return n;
    }
    if (consume(p, TOK_FOR)) {
        node_t *n = new_node(p, ND_FOR, t);
        expect(p, TOK_LPAREN, "'('");
        enter_scope(p);
        if (!consume(p, TOK_SEMI)) {
            if (is_typename(p)) {
                node_t *decls = parse_local_decl(p, NULL);
                if (decls) {
                    node_t *blk = new_node(p, ND_BLOCK, t);
                    blk->body = decls;
                    n->init = blk;
                }
            } else {
                node_t *es = new_node(p, ND_EXPR_STMT, t);
                es->lhs = parse_expr(p);
                n->init = es;
                expect(p, TOK_SEMI, "';'");
            }
        }
        if (!consume(p, TOK_SEMI)) {
            n->cond = parse_expr(p);
            expect(p, TOK_SEMI, "';'");
        }
        if (!consume(p, TOK_RPAREN)) {
            n->inc = parse_expr(p);
            expect(p, TOK_RPAREN, "')'");
        }
        n->body = parse_stmt(p);
        leave_scope(p);
        return n;
    }
    if (consume(p, TOK_SWITCH)) {
        node_t *n = new_node(p, ND_SWITCH, t);
        expect(p, TOK_LPAREN, "'('");
        n->cond = parse_expr(p);
        expect(p, TOK_RPAREN, "')'");
        n->body = parse_stmt(p);
        return n;
    }
    if (consume(p, TOK_CASE)) {
        node_t *n = new_node(p, ND_CASE, t);
        n->case_val = eval_const_expr(parse_cond(p));
        expect(p, TOK_COLON, "':'");
        if (!at(p, TOK_RBRACE) && !at(p, TOK_CASE) && !at(p, TOK_DEFAULT)) {
            n->body = parse_stmt(p);
        }
        return n;
    }
    if (consume(p, TOK_DEFAULT)) {
        node_t *n = new_node(p, ND_DEFAULT, t);
        expect(p, TOK_COLON, "':'");
        if (!at(p, TOK_RBRACE) && !at(p, TOK_CASE) && !at(p, TOK_DEFAULT)) {
            n->body = parse_stmt(p);
        }
        return n;
    }
    if (consume(p, TOK_BREAK)) { expect(p, TOK_SEMI, "';'"); return new_node(p, ND_BREAK, t); }
    if (consume(p, TOK_CONTINUE)) { expect(p, TOK_SEMI, "';'"); return new_node(p, ND_CONTINUE, t); }
    if (consume(p, TOK_GOTO)) {
        token_t *id = expect(p, TOK_IDENT, "label");
        expect(p, TOK_SEMI, "';'");
        node_t *n = new_node(p, ND_GOTO, t);
        n->label = id->text;
        return n;
    }
    if (consume(p, TOK_ASM)) {
        consume(p, TOK_VOLATILE);
        expect(p, TOK_LPAREN, "'('");
        token_t *tmpl = expect(p, TOK_STR, "asm template string");
        node_t *n = new_node(p, ND_ASM, t);
        n->sval = tmpl->text;
        n->slen = tmpl->len;
        if (p->cur_func) p->cur_func->has_asm = 1;
        int depth = 1;
        while (!at(p, TOK_EOF) && depth > 0) {
            if (at(p, TOK_LPAREN)) depth++;
            else if (at(p, TOK_RPAREN)) {
                depth--;
                if (depth == 0) break;
            }
            p->tok = p->tok->next;
        }
        expect(p, TOK_RPAREN, "')'");
        expect(p, TOK_SEMI, "';'");
        return n;
    }
    if (at(p, TOK_IDENT) && p->tok->next->kind == TOK_COLON) {
        token_t *id = p->tok;
        p->tok = p->tok->next->next;
        node_t *n = new_node(p, ND_LABEL, id);
        n->label = id->text;
        if (!at(p, TOK_RBRACE)) {
            n->body = parse_stmt(p);
        }
        return n;
    }
    if (consume(p, TOK_SEMI)) {
        return new_node(p, ND_EXPR_STMT, t);
    }
    node_t *n = new_node(p, ND_EXPR_STMT, t);
    n->lhs = parse_expr(p);
    expect(p, TOK_SEMI, "';'");
    return n;
}

static global_var_t *find_global_var(global_var_t *head, sym_t *sym) {
    for (global_var_t *gv = head; gv; gv = gv->next) {
        if (gv->sym == sym) return gv;
    }
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Top-level Program Parsing                                                  */
/* -------------------------------------------------------------------------- */
prog_t *parse_program(mcc_arena_t *arena, token_t *toks) {
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.arena = arena;
    p.tok = toks;
    enter_scope(&p);

    prog_t *prog = arena_alloc(arena, sizeof(prog_t));
    func_t *f_tail = NULL;

    while (!at(&p, TOK_EOF)) {
        int is_st = 0, is_ex = 0, is_td = 0, is_in = 0;
        type_t *base = parse_declspec(&p, &is_st, &is_ex, &is_td, &is_in);
        if (consume(&p, TOK_SEMI)) continue;

        token_t *decl_tok = p.tok;
        const char *name = NULL;
        type_t *ty = parse_declarator(&p, base, &name);

        if (is_td) {
            if (name) {
                sym_t *s = arena_alloc(arena, sizeof(sym_t));
                s->kind = SYM_TYPEDEF;
                s->name = name;
                s->ty = ty;
                push_sym(&p, s);
            }
            while (consume(&p, TOK_COMMA)) {
                const char *n2 = NULL;
                type_t *t2 = parse_declarator(&p, base, &n2);
                if (n2) {
                    sym_t *s2 = arena_alloc(arena, sizeof(sym_t));
                    s2->kind = SYM_TYPEDEF;
                    s2->name = n2;
                    s2->ty = t2;
                    push_sym(&p, s2);
                }
            }
            expect(&p, TOK_SEMI, "';'");
            continue;
        }

        if (ty->kind == TY_FUNC) {
            sym_t *fsym = find_sym_cur_scope(&p, name);
            if (!fsym) {
                fsym = arena_alloc(arena, sizeof(sym_t));
                fsym->kind = SYM_FUNC;
                fsym->name = name;
                fsym->ty = ty;
                fsym->is_static = is_st;
                fsym->is_extern = is_ex;
                fsym->is_global = 1;
                push_sym(&p, fsym);
            } else {
                fsym->ty = ty;
            }
            if (consume(&p, TOK_SEMI)) continue;

            func_t *fn = arena_alloc(arena, sizeof(func_t));
            fn->name = name;
            fn->ty = ty;
            fn->params = ty->params;
            fn->is_static = is_st;
            fn->is_inline = is_in;
            fn->file = decl_tok->file;
            fn->line = decl_tok->line;
            fn->col = decl_tok->col;
            p.cur_func = fn;
            p.next_sym_id = 0;

            enter_scope(&p);
            for (sym_t *ps = fn->params; ps; ps = ps->next) {
                ps->id = p.next_sym_id++;
                ps->is_param = 1;
                if (ps->name) push_sym(&p, ps);
            }
            fn->body = parse_compound_stmt(&p);
            leave_scope(&p);
            p.cur_func = NULL;

            if (f_tail) f_tail->next = fn;
            else prog->funcs = fn;
            f_tail = fn;
            continue;
        }

        /* Global variable(s) */
        for (;;) {
            sym_t *existing = find_sym_cur_scope(&p, name);
            sym_t *gs = existing;
            if (!gs) {
                gs = arena_alloc(arena, sizeof(sym_t));
                gs->kind = SYM_VAR;
                gs->name = name;
                gs->ty = ty;
                gs->is_static = is_st;
                gs->is_extern = is_ex;
                gs->is_global = 1;
                gs->file = decl_tok->file;
                gs->line = decl_tok->line;
                gs->col = decl_tok->col;
                push_sym(&p, gs);
            } else {
                if (ty->size > 0 || !gs->ty || gs->ty->size == 0) gs->ty = ty;
                if (!is_ex) gs->is_extern = 0;
            }

            if (consume(&p, TOK_ASSIGN)) {
                global_var_t *gv = find_global_var(p.globals, gs);
                if (!gv) {
                    gv = arena_alloc(arena, sizeof(global_var_t));
                    gv->sym = gs;
                    add_global_var(&p, gv);
                }
                gv->init_expr = parse_initializer(&p, gs->ty);
            } else if (!is_ex && !find_global_var(p.globals, gs)) {
                global_var_t *gv = arena_alloc(arena, sizeof(global_var_t));
                gv->sym = gs;
                add_global_var(&p, gv);
            }
            if (!consume(&p, TOK_COMMA)) break;
            name = NULL;
            ty = parse_declarator(&p, base, &name);
        }
        expect(&p, TOK_SEMI, "';'");
    }

    prog->globals = p.globals;
    prog->strings = p.strings;
    return prog;
}
