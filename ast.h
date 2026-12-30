/*
 * ast.h — Type system, Symbols, and AST definitions for mcc
 */
#ifndef MCC_AST_H
#define MCC_AST_H

#include "lex.h"

typedef struct type type_t;
typedef struct member member_t;
typedef struct sym sym_t;
typedef struct node node_t;

typedef enum {
    TY_VOID,
    TY_BOOL,
    TY_CHAR,
    TY_SHORT,
    TY_INT,
    TY_LONG,
    TY_FLOAT,
    TY_PTR,
    TY_ARRAY,
    TY_STRUCT,
    TY_UNION,
    TY_ENUM,
    TY_FUNC
} type_kind_t;

struct member {
    const char *name;
    type_t *ty;
    int offset;
    int bit_offset;
    int bit_width; /* 0 if not a bitfield */
    member_t *next;
};

struct type {
    type_kind_t kind;
    int size;       /* size in MAYN words */
    int align;      /* alignment in MAYN words (always 1 on MAYN) */
    int is_unsigned;
    int is_const;
    int is_volatile;

    /* Pointer / Array */
    type_t *base;
    int array_len;

    /* Struct / Union */
    const char *tag;
    member_t *members;

    /* Function */
    type_t *ret_ty;
    sym_t *params;
    int is_variadic;
    int has_proto;
};

typedef enum {
    SYM_VAR,
    SYM_FUNC,
    SYM_TYPEDEF,
    SYM_ENUM_CONST
} sym_kind_t;

struct sym {
    sym_kind_t kind;
    const char *name;
    const char *link_name; /* mangled name for local statics, else NULL (use name) */
    type_t *ty;
    int is_static;
    int is_extern;
    int is_global;
    int is_param;
    int is_addr_taken;
    int fp_offset;         /* pinned FP-relative word offset (when is_pinned) */
    int is_pinned;         /* 1 if stored at fixed fp_offset instead of vreg */
    mcc_word_t enum_val;
    int id;                /* unique local id within function */
    const char *file;
    int line;
    int col;
    int is_used;
    int is_written;
    sym_t *next;
};

typedef enum {
    ND_NUM,
    ND_FLOAT,
    ND_STR,
    ND_VAR,
    ND_ADD, ND_SUB, ND_MUL, ND_DIV, ND_MOD,
    ND_SHL, ND_SHR,
    ND_BITAND, ND_BITOR, ND_BITXOR,
    ND_LAND, ND_LOR,
    ND_EQ, ND_NE, ND_LT, ND_LE, ND_GT, ND_GE,
    ND_NEG, ND_NOT, ND_BITNOT,
    ND_ADDR, ND_DEREF,
    ND_CAST,
    ND_ASSIGN,
    ND_COMPOUND_ASSIGN,
    ND_COND,
    ND_COMMA,
    ND_MEMBER,
    ND_CALL,
    ND_PRE_INC, ND_PRE_DEC,
    ND_POST_INC, ND_POST_DEC,
    ND_INIT_LIST,

    /* Statements */
    ND_EXPR_STMT,
    ND_BLOCK,
    ND_RETURN,
    ND_IF,
    ND_WHILE,
    ND_DO,
    ND_FOR,
    ND_SWITCH,
    ND_CASE,
    ND_DEFAULT,
    ND_BREAK,
    ND_CONTINUE,
    ND_GOTO,
    ND_LABEL,
    ND_ASM
} node_kind_t;

struct node {
    node_kind_t kind;
    node_kind_t assign_op; /* for ND_COMPOUND_ASSIGN */
    type_t *ty;
    const char *file;
    int line;
    int col;
    int is_paren;
    int is_decl_init;

    node_t *lhs;
    node_t *rhs;
    node_t *cond;
    node_t *then_b;
    node_t *else_b;
    node_t *init;
    node_t *inc;
    node_t *body;
    node_t *next;

    /* ND_NUM / ND_FLOAT */
    mcc_uword_t ival;
    unsigned int fval;

    /* ND_STR / ND_ASM */
    const char *sval;
    size_t slen;
    int str_id;

    /* ND_VAR */
    sym_t *sym;

    /* ND_MEMBER */
    member_t *member;

    /* ND_CALL */
    node_t *args;

    /* ND_GOTO / ND_LABEL */
    const char *label;

    /* ND_CASE */
    mcc_word_t case_val;

    /* ND_INIT_LIST: flattened list of (init_offset, expr) */
    int init_offset;
    node_t *init_items;
};

typedef struct func {
    const char *name;
    type_t *ty;
    sym_t *params;
    sym_t *locals;
    node_t *body;
    int is_static;
    int is_inline;
    int has_asm;
    const char *file;
    int line;
    int col;
    struct func *next;
} func_t;

typedef struct global_var {
    sym_t *sym;
    node_t *init_expr; /* NULL if zero-initialized */
    struct global_var *next;
} global_var_t;

typedef struct str_lit {
    int id;
    const char *data;
    size_t len;
    struct str_lit *next;
} str_lit_t;

typedef struct {
    func_t *funcs;
    global_var_t *globals;
    str_lit_t *strings;
} prog_t;

/* Type helpers */
type_t *ty_void(void);
type_t *ty_bool(void);
type_t *ty_char(int is_unsigned);
type_t *ty_short(int is_unsigned);
type_t *ty_int(int is_unsigned);
type_t *ty_long(int is_unsigned);
type_t *ty_float(void);
type_t *ty_ptr(mcc_arena_t *a, type_t *base);
type_t *ty_array(mcc_arena_t *a, type_t *base, int len);
int ty_is_int(type_t *t);
int ty_is_float(type_t *t);
int ty_is_scalar(type_t *t);
int ty_is_aggregate(type_t *t);

/* Parser & Sema */
prog_t *parse_program(mcc_arena_t *arena, token_t *toks);
void sema_check(mcc_arena_t *arena, prog_t *prog);

#endif /* MCC_AST_H */
