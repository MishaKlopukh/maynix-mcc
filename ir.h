/*
 * ir.h — 3-Address IR & CFG definitions for mcc
 */
#ifndef MCC_IR_H
#define MCC_IR_H

#include "ast.h"

typedef enum {
    IR_NOP = 0,
    IR_IMM,
    IR_MOV,
    IR_PARAM,       /* dst = load [FP + imm] */
    IR_ADDR_LOCAL,  /* dst = FP + imm (signed word offset) */
    IR_ADDR_GLOBAL, /* dst = &_g_<label> */
    IR_ADDR_FUNC,   /* dst = &fn_<label> */
    IR_ADDR_STR,    /* dst = &.L_str<imm> */
    IR_LOAD,        /* dst = *(src1 + imm) */
    IR_STORE,       /* *(src1 + imm) = src2 */
    IR_LOAD_FP,     /* dst = *(FP + imm) */
    IR_STORE_FP,    /* *(FP + imm) = src2 */

    IR_ADD, IR_SUB, IR_MUL, IR_DIV, IR_UDIV, IR_MOD, IR_UMOD,
    IR_FADD, IR_FSUB, IR_FMUL, IR_FDIV, IR_FNEG,
    IR_ITOF, IR_FTOI,
    IR_FCMP_EQ, IR_FCMP_NE, IR_FCMP_LT, IR_FCMP_LE,
    IR_SHL, IR_SHR, IR_SAR,
    IR_AND, IR_OR, IR_XOR,
    IR_NEG, IR_NOT,

    IR_CMP_EQ, IR_CMP_NE,
    IR_CMP_LT, IR_CMP_LE,
    IR_CMP_ULT, IR_CMP_ULE,

    IR_JMP,
    IR_BR,
    IR_CALL,
    IR_RET,
    IR_ASM
} ir_op_t;

typedef struct ir_bb ir_bb_t;

typedef struct ir_inst {
    ir_op_t op;
    int dst;           /* virtual register (-1 if none) */
    int src1;          /* virtual register (-1 if none) */
    int src2;          /* virtual register (-1 if none) */
    mcc_word_t imm;    /* immediate / fp_offset / str_id */
    const char *label; /* global/func name or asm template */
    ir_bb_t *bb1;      /* JMP / BR true */
    ir_bb_t *bb2;      /* BR false */
    int *args;         /* call arg vregs */
    int nargs;
    int is_variadic;   /* for IR_CALL */
    int is_volatile;   /* for IR_LOAD / IR_STORE / IR_LOAD_FP / IR_STORE_FP */
    struct ir_inst *prev;
    struct ir_inst *next;
} ir_inst_t;

struct ir_bb {
    int id;
    ir_inst_t *head;
    ir_inst_t *tail;
    int visited;
    struct ir_bb *next;
};

typedef struct ir_func {
    const char *name;
    int is_static;
    int is_inline;
    int is_variadic;
    ir_bb_t *entry;
    ir_bb_t *bbs;
    int nbbs;
    int nvregs;
    int pinned_words;      /* fixed FP-relative words for addr-taken/aggregates */
    int *vreg_slot;        /* positive offset d meaning [FP - d], or 0 if unused/folded */
    int *vreg_reg;         /* non-zero core reg (1=RP,4=RA,5=RB,6=RC) if reg-allocated */
    int *vreg_is_imm;      /* 1 if single-use immediate folded into consumer */
    int *vreg_uses;        /* use count per vreg after optimization */
    int *vreg_param_off;   /* positive FP+off if read-only param kept at [FP + off] */
    int *vreg_single_local;/* 1 if single-def, single-use local in one BB */
    mcc_word_t *vreg_imm_val;
    int frame_size;        /* total frame words below FP */
    int use_fp;            /* 1 if FP frame is used, 0 if SP-relative */
    int save_rp;           /* 1 if RP is saved on stack */
    int *param_vregs;
    int *param_fp_off;
    int nparams;
    struct ir_func *next;
} ir_func_t;

typedef struct {
    ir_func_t *funcs;
    global_var_t *globals;
    str_lit_t *strings;
    int uses_float;
} ir_prog_t;

ir_prog_t *ir_lower_program(mcc_arena_t *arena, prog_t *prog);
void ir_inline_program(mcc_arena_t *arena, ir_prog_t *prog);
void ir_optimize_func(mcc_arena_t *arena, ir_func_t *fn);
void slot_alloc_func(mcc_arena_t *arena, ir_func_t *fn);
void codegen_mayn(ir_prog_t *prog, int out_fd);

#endif /* MCC_IR_H */
