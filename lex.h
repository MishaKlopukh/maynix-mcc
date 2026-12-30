/*
 * lex.h — Preprocessor and Lexer interfaces for mcc
 */
#ifndef MCC_LEX_H
#define MCC_LEX_H

#include "mcc.h"

typedef enum {
    TOK_EOF = 0,
    TOK_IDENT,
    TOK_NUM,
    TOK_FLOAT_LIT,
    TOK_STR,

    /* Keywords */
    TOK_VOID, TOK_CHAR, TOK_SHORT, TOK_INT, TOK_LONG,
    TOK_SIGNED, TOK_UNSIGNED, TOK_FLOAT, TOK_DOUBLE, TOK_BOOL,
    TOK_CONST, TOK_VOLATILE, TOK_STATIC, TOK_EXTERN, TOK_INLINE, TOK_REGISTER,
    TOK_STRUCT, TOK_UNION, TOK_ENUM, TOK_TYPEDEF, TOK_SIZEOF,
    TOK_IF, TOK_ELSE, TOK_WHILE, TOK_DO, TOK_FOR,
    TOK_SWITCH, TOK_CASE, TOK_DEFAULT,
    TOK_BREAK, TOK_CONTINUE, TOK_RETURN, TOK_GOTO, TOK_ASM,

    /* Punctuators & Operators */
    TOK_LPAREN, TOK_RPAREN,
    TOK_LBRACE, TOK_RBRACE,
    TOK_LBRACK, TOK_RBRACK,
    TOK_SEMI, TOK_COMMA, TOK_DOT, TOK_ARROW, TOK_ELLIPSIS,
    TOK_QMARK, TOK_COLON,

    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_SLASH, TOK_PERCENT,
    TOK_AMP, TOK_PIPE, TOK_CARET, TOK_TILDE, TOK_BANG,
    TOK_LSHIFT, TOK_RSHIFT,
    TOK_LAND, TOK_LOR,
    TOK_EQ, TOK_NE, TOK_LT, TOK_LE, TOK_GT, TOK_GE,
    TOK_INC, TOK_DEC,

    TOK_ASSIGN,
    TOK_ADD_ASSIGN, TOK_SUB_ASSIGN, TOK_MUL_ASSIGN, TOK_DIV_ASSIGN, TOK_MOD_ASSIGN,
    TOK_LSH_ASSIGN, TOK_RSH_ASSIGN, TOK_AND_ASSIGN, TOK_OR_ASSIGN, TOK_XOR_ASSIGN
} tok_kind_t;

typedef struct token {
    tok_kind_t kind;
    const char *text;
    size_t len;
    mcc_uword_t ival;
    unsigned int fval; /* IEEE-754 binary32 bit pattern for TOK_FLOAT_LIT */
    int is_unsigned;
    int is_long;
    const char *file;
    int line;
    int col;
    struct token *next;
} token_t;

/* Preprocessor */
void  pp_add_include_path(const char *dir);
void  pp_define(const char *name, const char *val);
void  pp_undef(const char *name);
char *pp_preprocess_file(const char *path);

/* Lexer */
token_t *lex_tokenize(mcc_arena_t *arena, const char *src, const char *filename);

#endif /* MCC_LEX_H */
