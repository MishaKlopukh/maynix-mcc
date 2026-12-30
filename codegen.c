/*
 * codegen.c — Real MAYN64 / MAYN32 Machine Codegen & MOBJ v2 (.mo) Emitter
 *
 * Emits exact MAYN transport-triggered instructions (SWI & DWI with 2-pass
 * IP-relative relaxation), inline asm(...) instructions, SoC-aware divide
 * lowering (soft / syscall / Portal 5 TILE_DIV), and MOBJ v2 relocatable
 * object files directly compatible with maynix_ld.
 */
#include "ir.h"

/* MOBJ v2 constants (matching include/maynix/mobj.h) */
#define MOBJ_MAGIC      0x4D4F424A
#define RELOC_ABS_WORD  1
#define RELOC_DWI_DST   2

/* MAYN Core Registers (memory-mapped 0..7) */
#define REG_IP 0
#define REG_RP 1
#define REG_SP 2
#define REG_FP 3
#define REG_RA 4
#define REG_RB 5
#define REG_RC 6
#define REG_SW 7

/* Base Register Selectors (~reg & 7) */
#define RS_NONE 0
#define RS_RC   1
#define RS_RB   2
#define RS_RA   3
#define RS_FP   4
#define RS_SP   5
#define RS_RP   6
#define RS_IP   7

/* Local Zero-Hop ALU MMIO (0x0010..0x001F) */
#define ALU_A      0x0010
#define ALU_B      0x0011
#define ALU_ADD    0x0014
#define ALU_SUB    0x0015
#define ALU_MUL    0x0016
#define ALU_AND    0x0017
#define ALU_OR     0x0018
#define ALU_XOR    0x0019
#define ALU_SHL    0x001A
#define ALU_SHR    0x001B
#define ALU_ASR    0x001C
#define ALU_EQ     0x001D
#define ALU_LT     0x001E
#define ALU_LTU    0x001F

/* Hardware Portal MMIO (Portal 5 = TILE_DIV 0x600, Portal 6 = TILE_FPU 0x700) */
#define MMIO_PORTAL_IDX  0x000E
#define MMIO_PORTAL_CFG  0x000F
#define PORTAL_DIV       5
#define TILE_DIV         0x0600
#define DIV_PORTAL_BASE  (0x0E00 + PORTAL_DIV * 32)
#define PORTAL_FPU       6
#define TILE_FPU         0x0700
#define FPU_PORTAL_BASE  (0x0E00 + PORTAL_FPU * 32)
#define FPU_OP_A         0x00
#define FPU_OP_B         0x01
#define FPU_OP_FADD      0x04
#define FPU_OP_FSUB      0x05
#define FPU_OP_FMUL      0x06
#define FPU_OP_FDIV      0x07
#define FPU_OP_ITOF      0x08
#define FPU_OP_FTOI      0x09
#define FPU_OP_FEQ       0x0A
#define FPU_OP_FLT       0x0B

/* Timer & UART MMIO */
#define TIMER_CYCLES 0x0020
#define UART_TX      0x0030
#define UART_RX      0x0031
#define UART_STATUS  0x0032
#define MUX_IDX      0x0008
#define MUX_TILE     0x0009
#define MUX_OFFSET   0x000A
#define MUX_CTRL     0x000B

/* -------------------------------------------------------------------------- */
/* Machine IR & Relaxation State                                              */
/* -------------------------------------------------------------------------- */
typedef enum {
    M_LABEL = 0,
    M_MOVE,
    M_WORD,
    M_SPACE
} m_kind_t;

typedef struct {
    m_kind_t    kind;
    int         swi;        /* 1 = single word, 0 = double word */
    int         auto_size;  /* 1 = relax may widen or IP-rel optimize */
    int         ip_rel;     /* 1 = src converted to IP-relative delta */
    int         drs;
    int         srs;
    int         lit;
    mcc_word_t  dst;
    mcc_word_t  src;
    char       *dst_ref;    /* symbol/label name for dst, or NULL */
    char       *src_ref;    /* symbol/label name for src, or NULL */
    char       *label;      /* for M_LABEL */
    int         is_global;  /* for M_LABEL: exported symbol in MOBJ */
    mcc_word_t  addr;       /* word address resolved by relax */
    int         temp_valid; /* 1 if single-use temp def eligible for forwarding */
    int         temp_drs;
    mcc_word_t  temp_dst;
    int         is_volatile;/* 1 if volatile memory access */
} m_inst_t;

typedef struct {
    char       name[64];
    mcc_word_t addr;
    int        is_global;
    int        hash_next;
} m_sym_t;

typedef struct {
    char       name[64];
    mcc_word_t patch_idx;
    int        type;
    mcc_word_t addend;
} m_reloc_t;

typedef struct {
    m_inst_t   *insts;
    int         ninsts;
    int         capinsts;

    m_sym_t    *syms;
    int         nsyms;
    int         capsyms;
    int         sym_buckets[256];

    int         used_div;
    int         used_fpu;
    int         asm_lbl_seq;
} cg_t;

static void cg_push(cg_t *cg, const m_inst_t *it) {
    if (cg->ninsts >= cg->capinsts) {
        size_t old_sz = (size_t)cg->capinsts * sizeof(m_inst_t);
        int ncap = cg->capinsts ? cg->capinsts * 2 : 512;
        size_t new_sz = (size_t)ncap * sizeof(m_inst_t);
        cg->insts = mcc_realloc(cg->insts, old_sz, new_sz);
        cg->capinsts = ncap;
    }
    cg->insts[cg->ninsts++] = *it;
}

static void emit_label(cg_t *cg, const char *name, int is_global) {
    m_inst_t it;
    memset(&it, 0, sizeof(it));
    it.kind = M_LABEL;
    it.label = mcc_strdup(name);
    it.is_global = is_global;
    cg_push(cg, &it);
}

static void emit_move_ex(cg_t *cg, int drs, mcc_word_t dst, const char *dst_ref,
                         int srs, int lit, mcc_word_t src, const char *src_ref,
                         int force_dwi) {
    m_inst_t it;
    memset(&it, 0, sizeof(it));
    it.kind = M_MOVE;
    it.swi = force_dwi ? 0 : 1;
    it.auto_size = force_dwi ? 0 : 1;
    it.drs = drs;
    it.srs = srs;
    it.lit = lit;
    it.dst = dst;
    it.src = src;
    it.dst_ref = dst_ref ? mcc_strdup(dst_ref) : NULL;
    it.src_ref = src_ref ? mcc_strdup(src_ref) : NULL;
    cg_push(cg, &it);
}

static void emit_move(cg_t *cg, int drs, mcc_word_t dst, int srs, int lit, mcc_word_t src) {
    emit_move_ex(cg, drs, dst, NULL, srs, lit, src, NULL, 0);
}

static void emit_word(cg_t *cg, mcc_word_t val, const char *ref) {
    m_inst_t it;
    memset(&it, 0, sizeof(it));
    it.kind = M_WORD;
    it.src = val;
    it.src_ref = ref ? mcc_strdup(ref) : NULL;
    cg_push(cg, &it);
}

static void emit_space(cg_t *cg, int count) {
    if (count <= 0) return;
    m_inst_t it;
    memset(&it, 0, sizeof(it));
    it.kind = M_SPACE;
    it.src = count;
    cg_push(cg, &it);
}

/* Common instruction helpers */
static void emit_push(cg_t *cg, int srs, int lit, mcc_word_t src) {
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -1);
    emit_move(cg, RS_SP, 0, srs, lit, src);
}

static void emit_push_ref(cg_t *cg, const char *ref) {
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -1);
    emit_move_ex(cg, RS_SP, 0, NULL, RS_NONE, 0, 0, ref, 0);
}

static void emit_pop(cg_t *cg, int drs, mcc_word_t dst) {
    emit_move(cg, drs, dst, RS_SP, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 1);
}

static void emit_call(cg_t *cg, const char *target) {
    emit_move_ex(cg, RS_NONE, REG_IP, NULL, RS_NONE, 0, 0, target, 0);
}

static void emit_jmp(cg_t *cg, const char *target) {
    emit_move_ex(cg, RS_NONE, REG_IP, NULL, RS_NONE, 0, 0, target, 0);
}

static void emit_ret(cg_t *cg) {
    emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_RP);
}

static void emit_halt(cg_t *cg) {
    emit_move(cg, RS_NONE, REG_IP, RS_NONE, 0, 0);
}

static void emit_alu(cg_t *cg, int alu_op, int s1_srs, int s1_lit, mcc_word_t s1,
                     int s2_srs, int s2_lit, mcc_word_t s2,
                     int drs, mcc_word_t dst) {
    emit_move(cg, RS_NONE, ALU_A, s1_srs, s1_lit, s1);
    emit_move(cg, RS_NONE, ALU_B, s2_srs, s2_lit, s2);
    emit_move(cg, drs, dst, RS_NONE, 1, alu_op);
}

/* Helper to translate FP-relative offset to FP or SP offset */
static mcc_word_t frame_off(int use_fp, int frame_size, int save_rp, mcc_word_t d) {
    if (use_fp) return d;
    if (d < 0) return (mcc_word_t)frame_size + d;
    return (mcc_word_t)frame_size + (mcc_word_t)save_rp + (d - 2);
}

/* Helper to load a vreg source (handles folded immediates and read-only params!) */
static void vreg_src(ir_func_t *fn, int v, int use_fp, int save_rp,
                     int *srs_out, int *lit_out, mcc_word_t *val_out) {
    int base_rs = use_fp ? RS_FP : RS_SP;
    if (fn->vreg_is_imm && v >= 0 && v < fn->nvregs && fn->vreg_is_imm[v]) {
        *srs_out = RS_NONE;
        *lit_out = 0;
        *val_out = fn->vreg_imm_val[v];
        return;
    }
    if (fn->vreg_param_off && v >= 0 && v < fn->nvregs && fn->vreg_param_off[v] > 0) {
        *srs_out = base_rs;
        *lit_out = 1;
        *val_out = frame_off(use_fp, fn->frame_size, save_rp, fn->vreg_param_off[v]);
        return;
    }
    if (fn->vreg_reg && v >= 0 && v < fn->nvregs && fn->vreg_reg[v] > 0) {
        *srs_out = RS_NONE;
        *lit_out = 1;
        *val_out = fn->vreg_reg[v];
        return;
    }
    int slot = (v >= 0 && v < fn->nvregs) ? fn->vreg_slot[v] : 0;
    *srs_out = base_rs;
    *lit_out = 1;
    *val_out = frame_off(use_fp, fn->frame_size, save_rp, -slot);
}

static int reg_to_rs(mcc_word_t reg) {
    if (reg == REG_RC) return RS_RC;
    if (reg == REG_RB) return RS_RB;
    if (reg == REG_RA) return RS_RA;
    if (reg == REG_FP) return RS_FP;
    if (reg == REG_SP) return RS_SP;
    if (reg == REG_RP) return RS_RP;
    if (reg == REG_IP) return RS_IP;
    return -1;
}

static void tag_last_temp(cg_t *cg, ir_func_t *fn, int dst_vreg, int d_rs, mcc_word_t d_off) {
    if (mcc_target.opt_level < 1 || dst_vreg < 0 || dst_vreg >= fn->nvregs ||
        !fn->vreg_single_local || !fn->vreg_single_local[dst_vreg] || cg->ninsts <= 0) {
        return;
    }
    int is_gp = (d_rs == RS_NONE &&
                 (d_off == REG_RA || d_off == REG_RB || d_off == REG_RC || d_off == REG_RP));
    int is_slot = (d_rs == RS_FP || d_rs == RS_SP);
    if (!is_gp && !is_slot) return;
    m_inst_t *last = &cg->insts[cg->ninsts - 1];
    if (last->kind == M_MOVE && last->auto_size && !last->is_volatile &&
        last->drs == d_rs && last->dst == d_off && !last->dst_ref) {
        last->temp_valid = 1;
        last->temp_drs = d_rs;
        last->temp_dst = d_off;
    }
}

static void vreg_dst(ir_func_t *fn, int v, int use_fp, int save_rp,
                     int *drs_out, mcc_word_t *val_out) {
    if (fn->vreg_reg && v >= 0 && v < fn->nvregs && fn->vreg_reg[v] > 0) {
        *drs_out = RS_NONE;
        *val_out = fn->vreg_reg[v];
        return;
    }
    int slot = (v >= 0 && v < fn->nvregs) ? fn->vreg_slot[v] : 0;
    *drs_out = use_fp ? RS_FP : RS_SP;
    *val_out = frame_off(use_fp, fn->frame_size, save_rp, -slot);
}

static int is_folded(ir_func_t *fn, int v) {
    return fn->vreg_is_imm && v >= 0 && v < fn->nvregs && fn->vreg_is_imm[v];
}

/* -------------------------------------------------------------------------- */
/* Inline asm(...) Parser (MAYN syntax: src ~> dst, macros PUSH/POP/CALL/RET) */
/* -------------------------------------------------------------------------- */
static const char *asm_skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    return s;
}

static int asm_ident_eq(const char *s, size_t len, const char *kw) {
    return (size_t)strlen(kw) == len && memcmp(s, kw, len) == 0;
}

static int asm_lookup_reg(const char *s, size_t len, int *reg_out, int *rs_out) {
    if (asm_ident_eq(s, len, "IP") || asm_ident_eq(s, len, "ip")) { *reg_out = REG_IP; *rs_out = RS_IP; return 1; }
    if (asm_ident_eq(s, len, "RP") || asm_ident_eq(s, len, "rp")) { *reg_out = REG_RP; *rs_out = RS_RP; return 1; }
    if (asm_ident_eq(s, len, "SP") || asm_ident_eq(s, len, "sp")) { *reg_out = REG_SP; *rs_out = RS_SP; return 1; }
    if (asm_ident_eq(s, len, "FP") || asm_ident_eq(s, len, "fp")) { *reg_out = REG_FP; *rs_out = RS_FP; return 1; }
    if (asm_ident_eq(s, len, "RA") || asm_ident_eq(s, len, "ra")) { *reg_out = REG_RA; *rs_out = RS_RA; return 1; }
    if (asm_ident_eq(s, len, "RB") || asm_ident_eq(s, len, "rb")) { *reg_out = REG_RB; *rs_out = RS_RB; return 1; }
    if (asm_ident_eq(s, len, "RC") || asm_ident_eq(s, len, "rc")) { *reg_out = REG_RC; *rs_out = RS_RC; return 1; }
    if (asm_ident_eq(s, len, "SW") || asm_ident_eq(s, len, "sw")) { *reg_out = REG_SW; *rs_out = -1; return 1; }
    return 0;
}

static int asm_lookup_const(const char *s, size_t len, mcc_word_t *val_out) {
    if (asm_ident_eq(s, len, "MUX_IDX"))      { *val_out = MUX_IDX; return 1; }
    if (asm_ident_eq(s, len, "MUX_TILE"))     { *val_out = MUX_TILE; return 1; }
    if (asm_ident_eq(s, len, "MUX_OFFSET"))   { *val_out = MUX_OFFSET; return 1; }
    if (asm_ident_eq(s, len, "MUX_CTRL"))     { *val_out = MUX_CTRL; return 1; }
    if (asm_ident_eq(s, len, "PORTAL_IDX"))   { *val_out = MMIO_PORTAL_IDX; return 1; }
    if (asm_ident_eq(s, len, "PORTAL_CFG"))   { *val_out = MMIO_PORTAL_CFG; return 1; }
    if (asm_ident_eq(s, len, "ALU_A"))        { *val_out = ALU_A; return 1; }
    if (asm_ident_eq(s, len, "ALU_B"))        { *val_out = ALU_B; return 1; }
    if (asm_ident_eq(s, len, "ALU_ADD"))      { *val_out = ALU_ADD; return 1; }
    if (asm_ident_eq(s, len, "ALU_SUB"))      { *val_out = ALU_SUB; return 1; }
    if (asm_ident_eq(s, len, "ALU_MUL"))      { *val_out = ALU_MUL; return 1; }
    if (asm_ident_eq(s, len, "ALU_AND"))      { *val_out = ALU_AND; return 1; }
    if (asm_ident_eq(s, len, "ALU_OR"))       { *val_out = ALU_OR; return 1; }
    if (asm_ident_eq(s, len, "ALU_XOR"))      { *val_out = ALU_XOR; return 1; }
    if (asm_ident_eq(s, len, "ALU_SHL"))      { *val_out = ALU_SHL; return 1; }
    if (asm_ident_eq(s, len, "ALU_SHR"))      { *val_out = ALU_SHR; return 1; }
    if (asm_ident_eq(s, len, "ALU_ASR"))      { *val_out = ALU_ASR; return 1; }
    if (asm_ident_eq(s, len, "ALU_EQ"))       { *val_out = ALU_EQ; return 1; }
    if (asm_ident_eq(s, len, "ALU_LT"))       { *val_out = ALU_LT; return 1; }
    if (asm_ident_eq(s, len, "ALU_LTU"))      { *val_out = ALU_LTU; return 1; }
    if (asm_ident_eq(s, len, "TIMER_CYCLES")) { *val_out = TIMER_CYCLES; return 1; }
    if (asm_ident_eq(s, len, "UART_TX"))      { *val_out = UART_TX; return 1; }
    if (asm_ident_eq(s, len, "UART_RX"))      { *val_out = UART_RX; return 1; }
    if (asm_ident_eq(s, len, "UART_STATUS"))  { *val_out = UART_STATUS; return 1; }
    return 0;
}

static void asm_parse_operand(const char **pp, int *rs_out, int *lit_out,
                              mcc_word_t *val_out, char *ref_out, int ref_cap) {
    const char *p = asm_skip_ws(*pp);
    *rs_out = RS_NONE;
    *lit_out = 0;
    *val_out = 0;
    ref_out[0] = '\0';

    if (*p == '#') { *lit_out = 1; p = asm_skip_ws(p + 1); }
    else if (*p == '@') { *lit_out = 0; p = asm_skip_ws(p + 1); }

    if (*p == '-' || *p == '+' || isdigit((unsigned char)*p)) {
        const char *end = NULL;
        *val_out = mcc_parse_int(p, &end);
        *pp = end;
        return;
    }

    if (isalpha((unsigned char)*p) || *p == '_' || *p == '.') {
        const char *start = p;
        while (isalnum((unsigned char)*p) || *p == '_' || *p == '.') p++;
        size_t len = (size_t)(p - start);
        int reg = 0, rs = 0;
        mcc_word_t cval = 0;
        if (asm_lookup_reg(start, len, &reg, &rs)) {
            const char *q = asm_skip_ws(p);
            if ((*q == '+' || *q == '-') && rs >= 0) {
                int sign = (*q == '-') ? -1 : 1;
                q = asm_skip_ws(q + 1);
                const char *end = NULL;
                mcc_word_t off = mcc_parse_int(q, &end);
                *rs_out = rs;
                *val_out = sign * off;
                *pp = end;
                return;
            }
            *rs_out = RS_NONE;
            *val_out = reg;
            *pp = p;
            return;
        }
        if (asm_lookup_const(start, len, &cval)) {
            *rs_out = RS_NONE;
            *val_out = cval;
            *pp = p;
            return;
        }
        if ((int)len >= ref_cap) len = (size_t)(ref_cap - 1);
        memcpy(ref_out, start, len);
        ref_out[len] = '\0';
        const char *q = asm_skip_ws(p);
        if (*q == '+' || *q == '-') {
            int sign = (*q == '-') ? -1 : 1;
            q = asm_skip_ws(q + 1);
            if (isdigit((unsigned char)*q)) {
                const char *end = NULL;
                mcc_word_t off = mcc_parse_int(q, &end);
                *val_out = sign * off;
                *pp = end;
                return;
            }
        }
        *pp = p;
        return;
    }
    *pp = p;
}

static void emit_inline_asm(cg_t *cg, const char *tmpl) {
    if (!tmpl) return;
    const char *p = tmpl;
    while (*p) {
        p = asm_skip_ws(p);
        if (!*p) break;
        if (*p == ';' || *p == ',') { p++; continue; }
        /* Comment */
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            continue;
        }
        /* Read single line/statement up to '\n' or ';' */
        char line[256];
        char ref1[64];
        char ref2[64];
        int li = 0;
        while (*p && *p != '\n' && *p != ';' && li < 254) {
            line[li++] = *p++;
        }
        line[li] = '\0';
        if (*p == '\n' || *p == ';') p++;

        const char *s = asm_skip_ws(line);
        if (!*s) continue;

        /* Label definition? */
        const char *id = s;
        while (isalnum((unsigned char)*id) || *id == '_' || *id == '.') id++;
        size_t idlen = (size_t)(id - s);
        const char *after = asm_skip_ws(id);
        if (idlen > 0 && *after == ':') {
            if (idlen >= 64) idlen = 63;
            memcpy(ref1, s, idlen);
            ref1[idlen] = '\0';
            emit_label(cg, ref1, 0);
            continue;
        }

        /* Macro keywords */
        if (asm_ident_eq(s, idlen, "RET"))  { emit_ret(cg); continue; }
        if (asm_ident_eq(s, idlen, "HALT")) { emit_halt(cg); continue; }
        if (asm_ident_eq(s, idlen, "NOP"))  { emit_move(cg, RS_NONE, REG_RA, RS_NONE, 1, REG_RA); continue; }
        if (asm_ident_eq(s, idlen, "PUSH")) {
            int srs = 0, slit = 0; mcc_word_t sval = 0;
            asm_parse_operand(&after, &srs, &slit, &sval, ref1, 64);
            if (ref1[0]) emit_push_ref(cg, ref1);
            else emit_push(cg, srs, slit, sval);
            continue;
        }
        if (asm_ident_eq(s, idlen, "POP")) {
            int drs = 0, dlit = 0; mcc_word_t dval = 0;
            asm_parse_operand(&after, &drs, &dlit, &dval, ref1, 64);
            emit_pop(cg, drs, dval);
            continue;
        }
        if (asm_ident_eq(s, idlen, "CALL") || asm_ident_eq(s, idlen, "JMP")) {
            int srs = 0, slit = 0; mcc_word_t sval = 0;
            asm_parse_operand(&after, &srs, &slit, &sval, ref1, 64);
            emit_move_ex(cg, RS_NONE, REG_IP, NULL, srs, slit, sval, ref1[0] ? ref1 : NULL, 0);
            continue;
        }
        if (asm_ident_eq(s, idlen, "JMP_IF")) {
            int csrs = 0, clit = 0; mcc_word_t cval = 0;
            asm_parse_operand(&after, &csrs, &clit, &cval, ref1, 64);
            after = asm_skip_ws(after);
            if (*after == ',') after++;
            int tsrs = 0, tlit = 0; mcc_word_t tval = 0;
            asm_parse_operand(&after, &tsrs, &tlit, &tval, ref2, 64);
            char done_lbl[64];
            mcc_fmt(done_lbl, 64, ".L_asm_jif_%d", cg->asm_lbl_seq++);
            emit_move_ex(cg, RS_NONE, REG_RC, NULL, csrs, clit, cval, ref1[0] ? ref1 : NULL, 0);
            emit_move_ex(cg, RS_NONE, REG_RA, NULL, tsrs, tlit, tval, ref2[0] ? ref2 : NULL, 0);
            emit_move_ex(cg, RS_NONE, REG_RB, NULL, RS_NONE, 0, 0, done_lbl, 0);
            emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_SW);
            emit_label(cg, done_lbl, 0);
            continue;
        }

        /* Move instruction: lhs (op) rhs */
        int rs1 = 0, lit1 = 0; mcc_word_t val1 = 0;
        const char *q = s;
        asm_parse_operand(&q, &rs1, &lit1, &val1, ref1, 64);
        q = asm_skip_ws(q);

        int is_rev = 0;
        int force_dwi = 0;
        if (q[0] == '~' && q[1] == '>') { q += 2; }
        else if (q[0] == '-' && q[1] == '>') { q += 2; }
        else if (q[0] == '=' && q[1] == '>') { q += 2; force_dwi = 1; }
        else if (q[0] == '<' && q[1] == '~') { q += 2; is_rev = 1; }
        else if (q[0] == '<' && q[1] == '-') { q += 2; is_rev = 1; }
        else if (q[0] == '<' && q[1] == '=') { q += 2; is_rev = 1; force_dwi = 1; }
        else continue;

        int rs2 = 0, lit2 = 0; mcc_word_t val2 = 0;
        asm_parse_operand(&q, &rs2, &lit2, &val2, ref2, 64);

        if (is_rev) {
            emit_move_ex(cg, rs1, val1, ref1[0] ? ref1 : NULL,
                         rs2, lit2, val2, ref2[0] ? ref2 : NULL, force_dwi);
        } else {
            emit_move_ex(cg, rs2, val2, ref2[0] ? ref2 : NULL,
                         rs1, lit1, val1, ref1[0] ? ref1 : NULL, force_dwi);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Hardware-Aware Division Lowering                                           */
/* -------------------------------------------------------------------------- */
static int cg_is_pow2(mcc_uword_t x, int *sh_out) {
    if (x == 0 || (x & (x - 1)) != 0) return 0;
    int sh = 0;
    while ((x & 1) == 0) { x >>= 1; sh++; }
    if (sh_out) *sh_out = sh;
    return 1;
}

static void emit_div_op(cg_t *cg, ir_func_t *fn, ir_inst_t *in, int is_mod,
                        int use_fp, int save_rp) {
    int base_rs = use_fp ? RS_FP : RS_SP;
    int s1_srs = 0, s1_lit = 0; mcc_word_t s1_val = 0;
    int s2_srs = 0, s2_lit = 0; mcc_word_t s2_val = 0;
    vreg_src(fn, in->src1, use_fp, save_rp, &s1_srs, &s1_lit, &s1_val);
    vreg_src(fn, in->src2, use_fp, save_rp, &s2_srs, &s2_lit, &s2_val);
    int d_rs = base_rs;
    mcc_word_t d_off = 0;
    vreg_dst(fn, in->dst, use_fp, save_rp, &d_rs, &d_off);

    if (mcc_target.opt_level >= 2 && s2_srs == RS_NONE && s2_lit == 0) {
        int sh = 0;
        if (in->op == IR_UDIV && s2_val >= 1 && cg_is_pow2((mcc_uword_t)s2_val, &sh)) {
            if (sh == 0) emit_move(cg, d_rs, d_off, s1_srs, s1_lit, s1_val);
            else emit_alu(cg, ALU_SHR, s1_srs, s1_lit, s1_val, RS_NONE, 0, sh, d_rs, d_off);
            tag_last_temp(cg, fn, in->dst, d_rs, d_off);
            return;
        }
        if (in->op == IR_UMOD && s2_val >= 1 && cg_is_pow2((mcc_uword_t)s2_val, &sh)) {
            if (sh == 0) emit_move(cg, d_rs, d_off, RS_NONE, 0, 0);
            else emit_alu(cg, ALU_AND, s1_srs, s1_lit, s1_val, RS_NONE, 0, s2_val - 1, d_rs, d_off);
            tag_last_temp(cg, fn, in->dst, d_rs, d_off);
            return;
        }
        if (in->op == IR_DIV && s2_val == 1) {
            emit_move(cg, d_rs, d_off, s1_srs, s1_lit, s1_val);
            tag_last_temp(cg, fn, in->dst, d_rs, d_off);
            return;
        }
        if (in->op == IR_MOD && s2_val == 1) {
            emit_move(cg, d_rs, d_off, RS_NONE, 0, 0);
            tag_last_temp(cg, fn, in->dst, d_rs, d_off);
            return;
        }
    }

    if (mcc_target.div_mode == DIV_PORTAL) {
        /* Inline Portal 5 hardware divider (TILE_DIV = 0x600) */
        mcc_word_t pcfg = ((mcc_word_t)1 << 31) | ((mcc_word_t)TILE_DIV << 16);
        emit_move(cg, RS_NONE, MMIO_PORTAL_IDX, RS_NONE, 0, PORTAL_DIV);
        emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, pcfg);
        emit_move(cg, RS_NONE, DIV_PORTAL_BASE + 0, s1_srs, s1_lit, s1_val);
        emit_move(cg, RS_NONE, DIV_PORTAL_BASE + 1, s2_srs, s2_lit, s2_val);
        emit_move(cg, d_rs, d_off, RS_NONE, 1, DIV_PORTAL_BASE + (is_mod ? 7 : 6));
        emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, 0);
        return;
    }

    cg->used_div = 1;
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    if (!use_fp && s1_srs == RS_SP) s1_val += 2;
    if (!use_fp && s2_srs == RS_SP) s2_val += 2;
    emit_move(cg, RS_SP, 1, s1_srs, s1_lit, s1_val);
    emit_move(cg, RS_SP, 0, s2_srs, s2_lit, s2_val);
    emit_call(cg, is_mod ? "__rt_smod" : "__rt_sdiv");
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 2);
    emit_move(cg, d_rs, d_off, RS_NONE, 1, REG_RA);
    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
}

static void emit_fpu_op(cg_t *cg, ir_func_t *fn, ir_inst_t *in, int use_fp, int save_rp) {
    int base_rs = use_fp ? RS_FP : RS_SP;
    int s1_srs = 0, s1_lit = 0; mcc_word_t s1_val = 0;
    int s2_srs = 0, s2_lit = 0; mcc_word_t s2_val = 0;
    int has_s2 = (in->op != IR_FNEG && in->op != IR_ITOF && in->op != IR_FTOI);
    vreg_src(fn, in->src1, use_fp, save_rp, &s1_srs, &s1_lit, &s1_val);
    if (has_s2) vreg_src(fn, in->src2, use_fp, save_rp, &s2_srs, &s2_lit, &s2_val);
    int d_rs = base_rs;
    mcc_word_t d_off = 0;
    vreg_dst(fn, in->dst, use_fp, save_rp, &d_rs, &d_off);

    if (in->op == IR_FNEG) {
        emit_alu(cg, ALU_XOR, s1_srs, s1_lit, s1_val, RS_NONE, 0, (mcc_word_t)0x80000000U, d_rs, d_off);
        tag_last_temp(cg, fn, in->dst, d_rs, d_off);
        return;
    }

    int reg_off = FPU_OP_FADD;
    const char *rt_fn = "__rt_fadd";
    switch (in->op) {
        case IR_FADD:    reg_off = FPU_OP_FADD; rt_fn = "__rt_fadd"; break;
        case IR_FSUB:    reg_off = FPU_OP_FSUB; rt_fn = "__rt_fsub"; break;
        case IR_FMUL:    reg_off = FPU_OP_FMUL; rt_fn = "__rt_fmul"; break;
        case IR_FDIV:    reg_off = FPU_OP_FDIV; rt_fn = "__rt_fdiv"; break;
        case IR_ITOF:    reg_off = FPU_OP_ITOF; rt_fn = "__rt_itof"; break;
        case IR_FTOI:    reg_off = FPU_OP_FTOI; rt_fn = "__rt_ftoi"; break;
        case IR_FCMP_EQ: reg_off = FPU_OP_FEQ;  rt_fn = "__rt_feq";  break;
        case IR_FCMP_NE: reg_off = FPU_OP_FEQ;  rt_fn = "__rt_feq";  break;
        case IR_FCMP_LT: reg_off = FPU_OP_FLT;  rt_fn = "__rt_flt";  break;
        case IR_FCMP_LE: reg_off = FPU_OP_FLT;  rt_fn = "__rt_fle";  break;
        default: break;
    }

    cg->used_fpu = 1;

    if (mcc_target.fpu_mode == FPU_PORTAL) {
        mcc_word_t pcfg = ((mcc_word_t)1 << 31) | ((mcc_word_t)TILE_FPU << 16);
        emit_move(cg, RS_NONE, MMIO_PORTAL_IDX, RS_NONE, 0, PORTAL_FPU);
        emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, pcfg);
        emit_move(cg, RS_NONE, FPU_PORTAL_BASE + FPU_OP_A, s1_srs, s1_lit, s1_val);
        if (has_s2) emit_move(cg, RS_NONE, FPU_PORTAL_BASE + FPU_OP_B, s2_srs, s2_lit, s2_val);
        if (in->op == IR_FCMP_NE) {
            emit_move(cg, RS_NONE, REG_RA, RS_NONE, 1, FPU_PORTAL_BASE + FPU_OP_FEQ);
            emit_alu(cg, ALU_EQ, RS_NONE, 1, REG_RA, RS_NONE, 0, 0, d_rs, d_off);
        } else if (in->op == IR_FCMP_LE) {
            emit_move(cg, RS_NONE, REG_RA, RS_NONE, 1, FPU_PORTAL_BASE + FPU_OP_FLT);
            emit_move(cg, RS_NONE, REG_RB, RS_NONE, 1, FPU_PORTAL_BASE + FPU_OP_FEQ);
            emit_alu(cg, ALU_OR, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, d_rs, d_off);
        } else {
            emit_move(cg, d_rs, d_off, RS_NONE, 1, FPU_PORTAL_BASE + reg_off);
        }
        emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, 0);
        tag_last_temp(cg, fn, in->dst, d_rs, d_off);
        return;
    }

    /* FPU_AUTO / FPU_SOFT / FPU_SYSCALL: call runtime helper */
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    if (!use_fp && s1_srs == RS_SP) s1_val += 2;
    if (!use_fp && s2_srs == RS_SP) s2_val += 2;
    emit_move(cg, RS_SP, 1, s1_srs, s1_lit, s1_val);
    emit_move(cg, RS_SP, 0, has_s2 ? s2_srs : RS_NONE, has_s2 ? s2_lit : 0, has_s2 ? s2_val : 0);
    emit_call(cg, rt_fn);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 2);
    if (in->op == IR_FCMP_NE) {
        emit_alu(cg, ALU_EQ, RS_NONE, 1, REG_RA, RS_NONE, 0, 0, d_rs, d_off);
    } else {
        emit_move(cg, d_rs, d_off, RS_NONE, 1, REG_RA);
    }
    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
}

/* -------------------------------------------------------------------------- */
/* Function IR Lowering to MAYN Machine Instructions                          */
/* -------------------------------------------------------------------------- */
static int is_emitted_inst(ir_func_t *fn, ir_inst_t *in) {
    if (in->op == IR_NOP) return 0;
    if (in->op == IR_IMM && is_folded(fn, in->dst)) return 0;
    return 1;
}

static int has_later_inst(ir_func_t *fn, ir_bb_t *bb, ir_inst_t *in) {
    for (ir_inst_t *p = in->next; p; p = p->next) {
        if (is_emitted_inst(fn, p)) return 1;
    }
    for (ir_bb_t *b = bb->next; b; b = b->next) {
        for (ir_inst_t *p = b->head; p; p = p->next) {
            if (is_emitted_inst(fn, p)) return 1;
        }
    }
    return 0;
}

static int fits_unsigned(mcc_word_t v, int bits);
static int fits_signed(mcc_word_t v, int bits);
static void peephole_range(cg_t *cg, int start, int pinned_words, int is_variadic, int use_fp);

static void emit_func(cg_t *cg, ir_func_t *fn) {
    char s1[96];
    char s2[96];
    char epi_lbl[96];
    int is32 = (mcc_target.arch == ARCH_MAYN32);
    int dst_bits = is32 ? 12 : 24;
    int src_bits = is32 ? 12 : 32;
    int func_start = cg->ninsts;

    int use_fp = fn->use_fp;
    int save_rp = fn->save_rp;
    int base_rs = use_fp ? RS_FP : RS_SP;
    int total_sp = fn->frame_size + save_rp;

    mcc_fmt(s1, 96, "fn_%s", fn->name);
    mcc_fmt(epi_lbl, 96, ".L_%s_epi", fn->name);

    emit_label(cg, s1, !fn->is_static);

    if (use_fp) {
        /* Compact FP prologue: SP-2 -> SP; #RP -> SP+1; #FP -> SP+0; #SP -> FP; SP-frame -> SP */
        emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
        emit_move(cg, RS_SP, 1, RS_NONE, 1, REG_RP);
        emit_move(cg, RS_SP, 0, RS_NONE, 1, REG_FP);
        emit_move(cg, RS_NONE, REG_FP, RS_NONE, 1, REG_SP);
        if (fn->frame_size > 0) {
            emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -fn->frame_size);
        }
    } else {
        if (total_sp > 0) {
            emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -total_sp);
        }
        if (save_rp) {
            emit_move(cg, RS_SP, fn->frame_size, RS_NONE, 1, REG_RP);
        }
    }

    for (ir_bb_t *bb = fn->bbs; bb; bb = bb->next) {
        mcc_fmt(s1, 96, ".L_%s_bb%d", fn->name, bb->id);
        emit_label(cg, s1, 0);

        for (ir_inst_t *in = bb->head; in; in = in->next) {
            if (in->op == IR_NOP) continue;

            /* Skip folded single-use immediates (emitted directly at use site) */
            if (in->op == IR_IMM && is_folded(fn, in->dst)) continue;

            int s1_srs = 0, s1_lit = 0; mcc_word_t s1_val = 0;
            int s2_srs = 0, s2_lit = 0; mcc_word_t s2_val = 0;
            if (in->src1 >= 0) vreg_src(fn, in->src1, use_fp, save_rp, &s1_srs, &s1_lit, &s1_val);
            if (in->src2 >= 0) vreg_src(fn, in->src2, use_fp, save_rp, &s2_srs, &s2_lit, &s2_val);
            int d_rs = base_rs;
            mcc_word_t d_off = 0;
            if (in->dst >= 0) vreg_dst(fn, in->dst, use_fp, save_rp, &d_rs, &d_off);

            switch (in->op) {
                case IR_IMM:
                    emit_move(cg, d_rs, d_off, RS_NONE, 0, in->imm);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_MOV:
                    if (d_rs == RS_NONE && s1_srs == RS_NONE && s1_lit == 1 && d_off == s1_val) {
                        break;
                    }
                    emit_move(cg, d_rs, d_off, s1_srs, s1_lit, s1_val);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_PARAM:
                    emit_move(cg, d_rs, d_off, base_rs, 1, frame_off(use_fp, fn->frame_size, save_rp, in->imm));
                    break;

                case IR_ADDR_LOCAL:
                    emit_move(cg, d_rs, d_off, base_rs, 0, frame_off(use_fp, fn->frame_size, save_rp, in->imm));
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_ADDR_GLOBAL:
                    if (strncmp(in->label, "_ls_", 4) == 0) mcc_fmt(s1, 96, "%s", in->label);
                    else mcc_fmt(s1, 96, "_g_%s", in->label);
                    emit_move_ex(cg, d_rs, d_off, NULL, RS_NONE, 0, 0, s1, 0);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_ADDR_FUNC:
                    mcc_fmt(s1, 96, "fn_%s", in->label);
                    emit_move_ex(cg, d_rs, d_off, NULL, RS_NONE, 0, 0, s1, 0);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_ADDR_STR:
                    mcc_fmt(s1, 96, ".L_str%d", (int)in->imm);
                    emit_move_ex(cg, d_rs, d_off, NULL, RS_NONE, 0, 0, s1, 0);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_LOAD:
                    if (mcc_target.opt_level >= 1 && s1_srs == RS_NONE && s1_lit == 0 &&
                        fits_unsigned(s1_val + in->imm, src_bits)) {
                        emit_move(cg, d_rs, d_off, RS_NONE, 1, s1_val + in->imm);
                    } else {
                        emit_move(cg, RS_NONE, REG_RA, s1_srs, s1_lit, s1_val);
                        emit_move(cg, d_rs, d_off, RS_RA, 1, in->imm);
                    }
                    if (in->is_volatile && cg->ninsts > 0) cg->insts[cg->ninsts - 1].is_volatile = 1;
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_STORE:
                    if (mcc_target.opt_level >= 1 && s1_srs == RS_NONE && s1_lit == 0 &&
                        fits_unsigned(s1_val + in->imm, dst_bits)) {
                        emit_move(cg, RS_NONE, s1_val + in->imm, s2_srs, s2_lit, s2_val);
                    } else {
                        emit_move(cg, RS_NONE, REG_RB, s1_srs, s1_lit, s1_val);
                        emit_move(cg, RS_RB, in->imm, s2_srs, s2_lit, s2_val);
                    }
                    if (in->is_volatile && cg->ninsts > 0) cg->insts[cg->ninsts - 1].is_volatile = 1;
                    break;

                case IR_LOAD_FP:
                    emit_move(cg, d_rs, d_off, base_rs, 1, frame_off(use_fp, fn->frame_size, save_rp, in->imm));
                    if (in->is_volatile && cg->ninsts > 0) cg->insts[cg->ninsts - 1].is_volatile = 1;
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_STORE_FP:
                    emit_move(cg, base_rs, frame_off(use_fp, fn->frame_size, save_rp, in->imm), s2_srs, s2_lit, s2_val);
                    if (in->is_volatile && cg->ninsts > 0) cg->insts[cg->ninsts - 1].is_volatile = 1;
                    break;

                case IR_ADD:
                case IR_SUB: {
                    mcc_word_t delta = (in->op == IR_ADD) ? s2_val : -s2_val;
                    if (mcc_target.opt_level >= 1 && s2_srs == RS_NONE && s2_lit == 0) {
                        emit_move(cg, RS_NONE, REG_RA, s1_srs, s1_lit, s1_val);
                        emit_move(cg, d_rs, d_off, RS_RA, 0, delta);
                    } else {
                        emit_alu(cg, (in->op == IR_ADD) ? ALU_ADD : ALU_SUB,
                                 s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off);
                    }
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;
                }
                case IR_MUL: {
                    int sh = 0;
                    if (mcc_target.opt_level >= 2 && s2_srs == RS_NONE && s2_lit == 0 &&
                        s2_val > 1 && cg_is_pow2((mcc_uword_t)s2_val, &sh)) {
                        emit_alu(cg, ALU_SHL, s1_srs, s1_lit, s1_val, RS_NONE, 0, sh, d_rs, d_off);
                    } else {
                        emit_alu(cg, ALU_MUL, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off);
                    }
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;
                }
                case IR_AND: emit_alu(cg, ALU_AND, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;
                case IR_OR:  emit_alu(cg, ALU_OR,  s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;
                case IR_XOR: emit_alu(cg, ALU_XOR, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;
                case IR_SHL: emit_alu(cg, ALU_SHL, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;
                case IR_SHR: emit_alu(cg, ALU_SHR, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;
                case IR_SAR: emit_alu(cg, ALU_ASR, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off); tag_last_temp(cg, fn, in->dst, d_rs, d_off); break;

                case IR_DIV:
                case IR_UDIV:
                    emit_div_op(cg, fn, in, 0, use_fp, save_rp);
                    break;

                case IR_MOD:
                case IR_UMOD:
                    emit_div_op(cg, fn, in, 1, use_fp, save_rp);
                    break;

                case IR_FADD:
                case IR_FSUB:
                case IR_FMUL:
                case IR_FDIV:
                case IR_FNEG:
                case IR_ITOF:
                case IR_FTOI:
                case IR_FCMP_EQ:
                case IR_FCMP_NE:
                case IR_FCMP_LT:
                case IR_FCMP_LE:
                    emit_fpu_op(cg, fn, in, use_fp, save_rp);
                    break;

                case IR_NEG:
                    emit_alu(cg, ALU_SUB, RS_NONE, 0, 0, s1_srs, s1_lit, s1_val, d_rs, d_off);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_NOT:
                    emit_alu(cg, ALU_XOR, s1_srs, s1_lit, s1_val, RS_NONE, 0, -1, d_rs, d_off);
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_CMP_EQ:
                case IR_CMP_NE:
                case IR_CMP_LT:
                case IR_CMP_LE:
                case IR_CMP_ULT:
                case IR_CMP_ULE:
                    if (mcc_target.opt_level >= 1 && in->dst >= 0 && in->dst < fn->nvregs &&
                        fn->vreg_uses && fn->vreg_uses[in->dst] == 1) {
                        ir_inst_t *nxt = in->next;
                        while (nxt && nxt->op == IR_NOP) nxt = nxt->next;
                        if (nxt && nxt->op == IR_BR && nxt->src1 == in->dst && nxt->bb1 && nxt->bb2) {
                            /* Zero-compare branch elision: x == 0 / x != 0 skips ALU completely */
                            if ((in->op == IR_CMP_EQ || in->op == IR_CMP_NE) &&
                                s2_srs == RS_NONE && s2_lit == 0 && s2_val == 0) {
                                int swap_z = (in->op == IR_CMP_EQ);
                                emit_move(cg, RS_NONE, REG_RC, s1_srs, s1_lit, s1_val);
                                ir_bb_t *tb = swap_z ? nxt->bb2 : nxt->bb1;
                                ir_bb_t *fb = swap_z ? nxt->bb1 : nxt->bb2;
                                mcc_fmt(s1, 96, ".L_%s_bb%d", fn->name, tb->id);
                                mcc_fmt(s2, 96, ".L_%s_bb%d", fn->name, fb->id);
                                emit_move_ex(cg, RS_NONE, REG_RA, NULL, RS_NONE, 0, 0, s1, 0);
                                emit_move_ex(cg, RS_NONE, REG_RB, NULL, RS_NONE, 0, 0, s2, 0);
                                emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_SW);
                                in = nxt;
                                continue;
                            }
                            mcc_word_t alu_op = ALU_EQ;
                            int swap_ops = 0;
                            int swap_tgts = 0;
                            if (in->op == IR_CMP_EQ)       { alu_op = ALU_EQ; }
                            else if (in->op == IR_CMP_NE)  { alu_op = ALU_EQ;  swap_tgts = 1; }
                            else if (in->op == IR_CMP_LT)  { alu_op = ALU_LT; }
                            else if (in->op == IR_CMP_LE)  { alu_op = ALU_LT;  swap_ops = 1; swap_tgts = 1; }
                            else if (in->op == IR_CMP_ULT) { alu_op = ALU_LTU; }
                            else if (in->op == IR_CMP_ULE) { alu_op = ALU_LTU; swap_ops = 1; swap_tgts = 1; }
                            if (swap_ops) {
                                emit_alu(cg, alu_op, s2_srs, s2_lit, s2_val, s1_srs, s1_lit, s1_val, RS_NONE, REG_RC);
                            } else {
                                emit_alu(cg, alu_op, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, RS_NONE, REG_RC);
                            }
                            ir_bb_t *tb = swap_tgts ? nxt->bb2 : nxt->bb1;
                            ir_bb_t *fb = swap_tgts ? nxt->bb1 : nxt->bb2;
                            mcc_fmt(s1, 96, ".L_%s_bb%d", fn->name, tb->id);
                            mcc_fmt(s2, 96, ".L_%s_bb%d", fn->name, fb->id);
                            emit_move_ex(cg, RS_NONE, REG_RA, NULL, RS_NONE, 0, 0, s1, 0);
                            emit_move_ex(cg, RS_NONE, REG_RB, NULL, RS_NONE, 0, 0, s2, 0);
                            emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_SW);
                            in = nxt;
                            continue;
                        }
                    }
                    if (in->op == IR_CMP_EQ) {
                        emit_alu(cg, ALU_EQ, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off);
                    } else if (in->op == IR_CMP_NE) {
                        emit_alu(cg, ALU_EQ, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, RS_NONE, REG_RA);
                        emit_alu(cg, ALU_EQ, RS_NONE, 1, REG_RA, RS_NONE, 0, 0, d_rs, d_off);
                    } else if (in->op == IR_CMP_LT) {
                        emit_alu(cg, ALU_LT, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off);
                    } else if (in->op == IR_CMP_LE) {
                        emit_alu(cg, ALU_LT, s2_srs, s2_lit, s2_val, s1_srs, s1_lit, s1_val, RS_NONE, REG_RA);
                        emit_alu(cg, ALU_EQ, RS_NONE, 1, REG_RA, RS_NONE, 0, 0, d_rs, d_off);
                    } else if (in->op == IR_CMP_ULT) {
                        emit_alu(cg, ALU_LTU, s1_srs, s1_lit, s1_val, s2_srs, s2_lit, s2_val, d_rs, d_off);
                    } else {
                        emit_alu(cg, ALU_LTU, s2_srs, s2_lit, s2_val, s1_srs, s1_lit, s1_val, RS_NONE, REG_RA);
                        emit_alu(cg, ALU_EQ, RS_NONE, 1, REG_RA, RS_NONE, 0, 0, d_rs, d_off);
                    }
                    tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    break;

                case IR_JMP:
                    if (mcc_target.opt_level >= 1 && in->bb1) {
                        int any = 0;
                        for (ir_inst_t *p = in->next; p; p = p->next) {
                            if (is_emitted_inst(fn, p)) { any = 1; break; }
                        }
                        if (!any) {
                            ir_bb_t *cur = bb->next;
                            while (cur && cur != in->bb1) {
                                for (ir_inst_t *p = cur->head; p; p = p->next) {
                                    if (is_emitted_inst(fn, p)) { any = 1; break; }
                                }
                                if (any) break;
                                cur = cur->next;
                            }
                            if (cur == in->bb1 && !any) break;
                        }
                    }
                    mcc_fmt(s1, 96, ".L_%s_bb%d", fn->name, in->bb1->id);
                    emit_jmp(cg, s1);
                    break;

                case IR_BR:
                    mcc_fmt(s1, 96, ".L_%s_bb%d", fn->name, in->bb1->id);
                    mcc_fmt(s2, 96, ".L_%s_bb%d", fn->name, in->bb2->id);
                    emit_move(cg, RS_NONE, REG_RC, s1_srs, s1_lit, s1_val);
                    emit_move_ex(cg, RS_NONE, REG_RA, NULL, RS_NONE, 0, 0, s1, 0);
                    emit_move_ex(cg, RS_NONE, REG_RB, NULL, RS_NONE, 0, 0, s2, 0);
                    emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_SW);
                    break;

                case IR_CALL:
                    if (in->nargs > 0) {
                        emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -in->nargs);
                        for (int i = 0; i < in->nargs; i++) {
                            int as = 0, al = 0; mcc_word_t av = 0;
                            vreg_src(fn, in->args[i], use_fp, save_rp, &as, &al, &av);
                            if (!use_fp && as == RS_SP) av += in->nargs;
                            mcc_word_t off = in->is_variadic ? (mcc_word_t)i : (mcc_word_t)(in->nargs - 1 - i);
                            emit_move(cg, RS_SP, off, as, al, av);
                        }
                    }
                    if (in->label) {
                        mcc_fmt(s1, 96, "fn_%s", in->label);
                        emit_call(cg, s1);
                    } else {
                        if (!use_fp && in->nargs > 0 && s1_srs == RS_SP) s1_val += in->nargs;
                        emit_move(cg, RS_NONE, REG_RA, s1_srs, s1_lit, s1_val);
                        emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_RA);
                    }
                    if (in->nargs > 0) {
                        emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, in->nargs);
                    }
                    if (in->dst >= 0) {
                        emit_move(cg, d_rs, d_off, RS_NONE, 1, REG_RA);
                        tag_last_temp(cg, fn, in->dst, d_rs, d_off);
                    }
                    break;

                case IR_RET:
                    if (in->src1 >= 0 && !(s1_srs == RS_NONE && s1_lit == 1 && s1_val == REG_RA)) {
                        emit_move(cg, RS_NONE, REG_RA, s1_srs, s1_lit, s1_val);
                    }
                    if (mcc_target.opt_level >= 1 && !has_later_inst(fn, bb, in)) break;
                    emit_jmp(cg, epi_lbl);
                    break;

                case IR_ASM:
                    emit_inline_asm(cg, in->label);
                    break;

                default:
                    break;
            }
        }
    }

    emit_label(cg, epi_lbl, 0);
    if (use_fp) {
        emit_move(cg, RS_NONE, REG_RP, RS_FP, 1, 1);
        emit_move(cg, RS_NONE, REG_SP, RS_FP, 0, 2);
        emit_move(cg, RS_NONE, REG_FP, RS_FP, 1, 0);
    } else {
        if (save_rp) {
            emit_move(cg, RS_NONE, REG_RP, RS_SP, 1, fn->frame_size);
        }
        if (total_sp > 0) {
            emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, total_sp);
        }
    }
    emit_ret(cg);

    if (mcc_target.opt_level >= 1) {
        peephole_range(cg, func_start, fn->pinned_words, fn->is_variadic, use_fp);
    }
}

/* -------------------------------------------------------------------------- */
/* Constant Evaluation for Global Initializers                                */
/* -------------------------------------------------------------------------- */
static mcc_word_t eval_glob_expr(node_t *n, char *ref_out, int ref_cap) {
    char r1[64];
    char r2[64];
    ref_out[0] = '\0';
    if (!n) return 0;
    switch (n->kind) {
        case ND_NUM: return (mcc_word_t)n->ival;
        case ND_NEG: return -eval_glob_expr(n->lhs, ref_out, ref_cap);
        case ND_NOT: return !eval_glob_expr(n->lhs, ref_out, ref_cap);
        case ND_BITNOT: return ~eval_glob_expr(n->lhs, ref_out, ref_cap);
        case ND_CAST: return eval_glob_expr(n->lhs, ref_out, ref_cap);
        case ND_STR:
            mcc_fmt(ref_out, ref_cap, ".L_str%d", n->str_id);
            return 0;
        case ND_ADDR:
            return eval_glob_expr(n->lhs, ref_out, ref_cap);
        case ND_VAR:
            if (n->sym) {
                if (n->sym->kind == SYM_FUNC) mcc_fmt(ref_out, ref_cap, "fn_%s", n->sym->name);
                else if (n->sym->link_name) mcc_fmt(ref_out, ref_cap, "%s", n->sym->link_name);
                else mcc_fmt(ref_out, ref_cap, "_g_%s", n->sym->name);
            }
            return 0;
        case ND_ADD: {
            mcc_word_t v1 = eval_glob_expr(n->lhs, r1, 64);
            mcc_word_t v2 = eval_glob_expr(n->rhs, r2, 64);
            if (r1[0]) mcc_fmt(ref_out, ref_cap, "%s", r1);
            else if (r2[0]) mcc_fmt(ref_out, ref_cap, "%s", r2);
            return v1 + v2;
        }
        case ND_SUB: {
            mcc_word_t v1 = eval_glob_expr(n->lhs, r1, 64);
            mcc_word_t v2 = eval_glob_expr(n->rhs, r2, 64);
            if (r1[0]) mcc_fmt(ref_out, ref_cap, "%s", r1);
            return v1 - v2;
        }
        case ND_MUL:
            return eval_glob_expr(n->lhs, r1, 64) * eval_glob_expr(n->rhs, r2, 64);
        case ND_SHL:
            return eval_glob_expr(n->lhs, r1, 64) << eval_glob_expr(n->rhs, r2, 64);
        case ND_SHR:
            return eval_glob_expr(n->lhs, r1, 64) >> eval_glob_expr(n->rhs, r2, 64);
        case ND_BITOR:
            return eval_glob_expr(n->lhs, r1, 64) | eval_glob_expr(n->rhs, r2, 64);
        case ND_BITAND:
            return eval_glob_expr(n->lhs, r1, 64) & eval_glob_expr(n->rhs, r2, 64);
        default:
            return 0;
    }
}

/* -------------------------------------------------------------------------- */
/* Relaxation, Encoding & MOBJ v2 Serialization                               */
/* -------------------------------------------------------------------------- */
static int fits_signed(mcc_word_t v, int bits) {
    if (bits >= 64) return 1;
    mcc_word_t minv = -((mcc_word_t)1 << (bits - 1));
    mcc_word_t maxv = ((mcc_word_t)1 << (bits - 1)) - 1;
    return v >= minv && v <= maxv;
}

static int fits_unsigned(mcc_word_t v, int bits) {
    if (bits >= 64) return 1;
    if (v < 0) return 0;
    mcc_uword_t maxv = ((mcc_uword_t)1 << bits) - 1;
    return (mcc_uword_t)v <= maxv;
}

static int cg_sym_hash(const char *s) {
    unsigned int h = 5381;
    for (int i = 0; s[i]; i++) {
        h = ((h << 5) + h) ^ (unsigned char)s[i];
    }
    return (int)(h & 255);
}

static int sym_find(cg_t *cg, const char *name) {
    if (!name) return -1;
    int h = cg_sym_hash(name);
    for (int i = cg->sym_buckets[h]; i >= 0; i = cg->syms[i].hash_next) {
        if (strcmp(cg->syms[i].name, name) == 0) return i;
    }
    return -1;
}

static void sym_set(cg_t *cg, const char *name, mcc_word_t addr, int is_global) {
    int idx = sym_find(cg, name);
    if (idx < 0) {
        if (cg->nsyms >= cg->capsyms) {
            size_t old_sz = (size_t)cg->capsyms * sizeof(m_sym_t);
            int ncap = cg->capsyms ? cg->capsyms * 2 : 128;
            cg->syms = mcc_realloc(cg->syms, old_sz, (size_t)ncap * sizeof(m_sym_t));
            cg->capsyms = ncap;
        }
        idx = cg->nsyms++;
        memset(&cg->syms[idx], 0, sizeof(m_sym_t));
        mcc_fmt(cg->syms[idx].name, 64, "%s", name);
        int h = cg_sym_hash(cg->syms[idx].name);
        cg->syms[idx].hash_next = cg->sym_buckets[h];
        cg->sym_buckets[h] = idx;
    }
    cg->syms[idx].addr = addr;
    cg->syms[idx].is_global = is_global;
}

typedef struct {
    int         valid;
    int         srs;
    int         lit;
    mcc_word_t  src;
    const char *src_ref;
} cg_val_cache_t;

static int cache_slot_for_dst(const m_inst_t *it) {
    if (it->drs != RS_NONE || it->dst_ref) return -1;
    if (it->dst == REG_RA) return 0;
    if (it->dst == REG_RB) return 1;
    if (it->dst == ALU_A)  return 2;
    if (it->dst == ALU_B)  return 3;
    return -1;
}

static int cache_matches(const cg_val_cache_t *c, const m_inst_t *it) {
    if (!c->valid) return 0;
    if (c->srs != it->srs || c->lit != it->lit || c->src != it->src) return 0;
    if (c->src_ref == NULL && it->src_ref == NULL) return 1;
    if (c->src_ref == NULL || it->src_ref == NULL) return 0;
    return strcmp(c->src_ref, it->src_ref) == 0;
}

static int cacheable_src(const m_inst_t *it, int base_rs) {
    if (it->srs == RS_NONE && it->lit == 0) return 1;
    if (it->srs == base_rs && it->lit == 0) return 1;
    if (it->srs == base_rs && it->lit == 1 && !it->src_ref) return 1;
    return 0;
}

static void peephole_range(cg_t *cg, int start, int pinned_words, int is_variadic, int use_fp) {
    int base_rs = use_fp ? RS_FP : RS_SP;
    if (start < 0) start = 0;
    /* Phase A: temp-slot forwarding (adjacent + across batched SP-N args) */
    for (int pass = 0; pass < 4; pass++) {
        int count = cg->ninsts - start;
        if (count <= 1) break;
        int changed = 0;
        int *dead = mcc_calloc((size_t)count, sizeof(int));
        for (int i = start; i < cg->ninsts; i++) {
            if (dead[i - start]) continue;
            m_inst_t *a = &cg->insts[i];
            if (a->kind != M_MOVE || !a->auto_size || !a->temp_valid ||
                a->drs != a->temp_drs || a->dst != a->temp_dst || a->dst_ref) {
                continue;
            }
            /* Pattern 1: a (SRC ~> T), b (#T ~> DST) for both stack slots and GP regs */
            if (!a->is_volatile && i + 1 < cg->ninsts && !dead[i + 1 - start]) {
                m_inst_t *b = &cg->insts[i + 1];
                int gp_ok = 1;
                if (a->temp_drs == RS_NONE && b->drs == reg_to_rs(a->temp_dst)) {
                    gp_ok = 0;
                }
                if (gp_ok && b->kind == M_MOVE && b->auto_size && !b->is_volatile &&
                    b->srs == a->temp_drs && b->lit == 1 && b->src == a->temp_dst && !b->src_ref &&
                    !(a->src_ref && b->dst_ref)) {
                    b->srs = a->srs;
                    b->lit = a->lit;
                    b->src = a->src;
                    b->src_ref = a->src_ref;
                    a->src_ref = NULL;
                    dead[i - start] = 1;
                    if (b->drs == RS_NONE && b->srs == RS_NONE && b->lit == 1 &&
                        !b->dst_ref && !b->src_ref && b->dst == b->src &&
                        b->dst >= REG_RP && b->dst <= REG_RC) {
                        dead[i + 1 - start] = 1;
                    }
                    changed = 1;
                    continue;
                }
            }
            /* Pattern 2: a (SRC ~> FP+k), s (SP-N ~> SP), 0..16 SP+off stores, b (#FP+k ~> SP+off) */
            if (use_fp && a->temp_drs == RS_FP && i + 2 < cg->ninsts && !dead[i + 1 - start]) {
                m_inst_t *s = &cg->insts[i + 1];
                int a_reads_sp = (a->srs == RS_SP || (a->srs == RS_NONE && a->lit == 1 && a->src == REG_SP));
                if (!a_reads_sp &&
                    s->kind == M_MOVE && s->auto_size && s->drs == RS_NONE &&
                    s->dst == REG_SP && !s->dst_ref && s->srs == RS_SP &&
                    s->lit == 0 && s->src < 0 && !s->src_ref) {
                    int lim = i + 18;
                    if (lim > cg->ninsts) lim = cg->ninsts;
                    for (int j = i + 2; j < lim; j++) {
                        if (dead[j - start]) continue;
                        m_inst_t *m = &cg->insts[j];
                        if (m->kind != M_MOVE || !m->auto_size || m->drs != RS_SP || m->dst_ref) break;
                        if (m->srs == RS_FP && m->lit == 1 && m->src == a->temp_dst && !m->src_ref) {
                            m->srs = a->srs;
                            m->lit = a->lit;
                            m->src = a->src;
                            m->src_ref = a->src_ref;
                            a->src_ref = NULL;
                            dead[i - start] = 1;
                            changed = 1;
                            break;
                        }
                    }
                }
            }
        }
        /* Pattern 3: dead store to BASE+k overwritten in same BB before any read */
        for (int i = start; i < cg->ninsts; i++) {
            if (dead[i - start]) continue;
            m_inst_t *a = &cg->insts[i];
            if (a->kind != M_MOVE || !a->auto_size || a->drs != base_rs || a->dst_ref || a->is_volatile) continue;
            mcc_word_t k = a->dst;
            for (int j = i + 1; j < cg->ninsts; j++) {
                if (dead[j - start]) continue;
                m_inst_t *b = &cg->insts[j];
                if (b->kind != M_MOVE || !b->auto_size || b->is_volatile ||
                    (b->drs == RS_NONE && !b->dst_ref && b->dst == REG_IP) ||
                    (b->drs == RS_NONE && !b->dst_ref && (b->dst == REG_FP || b->dst == REG_SP))) {
                    break;
                }
                if (b->srs == base_rs && b->lit == 1 && b->src == k && !b->src_ref) {
                    break;
                }
                if ((pinned_words > 0 || is_variadic) &&
                    b->lit == 1 && b->srs != RS_NONE && b->srs != base_rs) {
                    break;
                }
                if (b->drs == base_rs && b->dst == k && !b->dst_ref) {
                    dead[i - start] = 1;
                    changed = 1;
                    break;
                }
            }
        }
        if (changed) {
            int out = start;
            for (int i = start; i < cg->ninsts; i++) {
                if (dead[i - start]) {
                    if (cg->insts[i].dst_ref) free(cg->insts[i].dst_ref);
                    if (cg->insts[i].src_ref) free(cg->insts[i].src_ref);
                    if (cg->insts[i].label) free(cg->insts[i].label);
                    continue;
                }
                if (out != i) cg->insts[out] = cg->insts[i];
                out++;
            }
            cg->ninsts = out;
        }
        free(dead);
        if (!changed) break;
    }

    /* Phase B: basic-block RA / RB / ALU_A / ALU_B redundant-load cache */
    {
        int count = cg->ninsts - start;
        if (count <= 1) return;
        int *dead = mcc_calloc((size_t)count, sizeof(int));
        int changed = 0;
        cg_val_cache_t cache[4];
        memset(cache, 0, sizeof(cache));

        for (int i = start; i < cg->ninsts; i++) {
            m_inst_t *it = &cg->insts[i];
            if (it->kind != M_MOVE || !it->auto_size ||
                (it->drs == RS_NONE && !it->dst_ref && it->dst == REG_IP)) {
                memset(cache, 0, sizeof(cache));
                continue;
            }
            int slot = cache_slot_for_dst(it);
            if (it->is_volatile) {
                if (slot >= 0) cache[slot].valid = 0;
                continue;
            }
            if (slot >= 0) {
                if (cache_matches(&cache[slot], it)) {
                    dead[i - start] = 1;
                    changed = 1;
                    continue;
                }
                if (cacheable_src(it, base_rs)) {
                    cache[slot].valid = 1;
                    cache[slot].srs = it->srs;
                    cache[slot].lit = it->lit;
                    cache[slot].src = it->src;
                    cache[slot].src_ref = it->src_ref;
                } else {
                    cache[slot].valid = 0;
                }
                continue;
            }
            if (it->drs == RS_NONE && !it->dst_ref &&
                (it->dst == REG_FP || it->dst == REG_SP)) {
                memset(cache, 0, sizeof(cache));
            } else if (it->drs == base_rs && !it->dst_ref) {
                for (int c = 0; c < 4; c++) {
                    if (cache[c].valid && cache[c].srs == base_rs &&
                        cache[c].lit == 1 && cache[c].src == it->dst) {
                        cache[c].valid = 0;
                    }
                }
            } else if (it->drs != RS_NONE || it->dst_ref || it->dst >= 0x40) {
                for (int c = 0; c < 4; c++) {
                    if (cache[c].valid && cache[c].srs == base_rs && cache[c].lit == 1 &&
                        (is_variadic || !use_fp || (cache[c].src < 0 && cache[c].src >= -pinned_words))) {
                        cache[c].valid = 0;
                    }
                }
            }
        }
        if (changed) {
            int out = start;
            for (int i = start; i < cg->ninsts; i++) {
                if (dead[i - start]) {
                    if (cg->insts[i].dst_ref) free(cg->insts[i].dst_ref);
                    if (cg->insts[i].src_ref) free(cg->insts[i].src_ref);
                    if (cg->insts[i].label) free(cg->insts[i].label);
                    continue;
                }
                if (out != i) cg->insts[out] = cg->insts[i];
                out++;
            }
            cg->ninsts = out;
        }
        free(dead);
    }
}

static void relax_code(cg_t *cg) {
    int is32 = (mcc_target.arch == ARCH_MAYN32);
    int dst_bits = is32 ? 12 : 24;
    int src_bits = is32 ? 12 : 32;

    /* Pre-populate all local labels before iteration 0 so forward references
       assemble directly as 1-word IP-relative SWIs instead of 2-word DWIs. */
    {
        mcc_word_t addr = 0;
        for (int i = 0; i < cg->ninsts; i++) {
            m_inst_t *it = &cg->insts[i];
            if (it->kind == M_LABEL) {
                sym_set(cg, it->label, addr, it->is_global);
            } else if (it->kind == M_WORD) {
                addr += 1;
            } else if (it->kind == M_SPACE) {
                addr += it->src;
            } else if (it->kind == M_MOVE) {
                addr += it->swi ? 1 : 2;
            }
        }
    }

    for (int iter = 0; iter < 64; iter++) {
        int changed = 0;
        mcc_word_t addr = 0;

        for (int i = 0; i < cg->ninsts; i++) {
            m_inst_t *it = &cg->insts[i];
            it->addr = addr;

            if (it->kind == M_LABEL) {
                int sidx = sym_find(cg, it->label);
                if (sidx < 0 || cg->syms[sidx].addr != addr) {
                    sym_set(cg, it->label, addr, it->is_global);
                    changed = 1;
                }
            } else if (it->kind == M_WORD) {
                addr += 1;
            } else if (it->kind == M_SPACE) {
                addr += it->src;
            } else if (it->kind == M_MOVE) {
                if (it->auto_size && it->swi) {
                    int dst_si = it->dst_ref ? sym_find(cg, it->dst_ref) : -1;
                    int src_si = it->src_ref ? sym_find(cg, it->src_ref) : -1;
                    int dst_undef = (it->dst_ref && dst_si < 0);
                    int src_undef = (it->src_ref && src_si < 0);

                    mcc_word_t dv = it->dst + (dst_si >= 0 ? cg->syms[dst_si].addr : 0);
                    mcc_word_t sv = it->src + (src_si >= 0 ? cg->syms[src_si].addr : 0);

                    if (dst_undef || src_undef || it->dst_ref) {
                        /* External or relocatable dst must be 2-word DWI */
                        it->ip_rel = 0;
                        it->swi = 0;
                        changed = 1;
                    } else if (it->src_ref && src_si >= 0) {
                        /* Local section-relative src: use IP-relative SWI when in range */
                        mcc_word_t delta = sv - addr;
                        int dst_ok = (it->drs == 0) ? fits_unsigned(dv, dst_bits) : fits_signed(dv, dst_bits);
                        if (mcc_target.opt_level >= 1 && it->lit == 0 && (it->srs == 0 || it->ip_rel) &&
                            dst_ok && fits_signed(delta, src_bits)) {
                            it->ip_rel = 1;
                            it->srs = RS_IP;
                        } else {
                            it->ip_rel = 0;
                            it->srs = RS_NONE;
                            it->swi = 0;
                            changed = 1;
                        }
                    } else {
                        int dst_ok = (it->drs == 0) ? fits_unsigned(dv, dst_bits) : fits_signed(dv, dst_bits);
                        int src_ok = (it->srs == 0 && it->lit == 1)
                                     ? fits_unsigned(sv, src_bits) : fits_signed(sv, src_bits);
                        if (!dst_ok || !src_ok) {
                            it->swi = 0;
                            changed = 1;
                        }
                    }
                }
                addr += it->swi ? 1 : 2;
            }
        }
        if (!changed) break;
    }
}

static void pack_name8(mcc_uword_t *out, const char *name) {
    char buf[32];
    memset(buf, 0, 32);
    int n = (int)strlen(name);
    if (n > 31) n = 31;
    if (n > 0) memcpy(buf, name, (size_t)n);
    for (int i = 0; i < 8; i++) {
        out[i] = ((mcc_uword_t)(unsigned char)buf[i * 4 + 0] << 24) |
                 ((mcc_uword_t)(unsigned char)buf[i * 4 + 1] << 16) |
                 ((mcc_uword_t)(unsigned char)buf[i * 4 + 2] << 8)  |
                 ((mcc_uword_t)(unsigned char)buf[i * 4 + 3]);
    }
}

static void mobj_push_word(mcc_uword_t **arr, int *len, int *cap, mcc_uword_t w) {
    if (*len >= *cap) {
        size_t old_sz = (size_t)(*cap) * sizeof(mcc_uword_t);
        int ncap = (*cap) ? (*cap) * 2 : 512;
        *arr = mcc_realloc(*arr, old_sz, (size_t)ncap * sizeof(mcc_uword_t));
        *cap = ncap;
    }
    (*arr)[(*len)++] = w;
}

static void mobj_push_reloc(m_reloc_t **arr, int *len, int *cap,
                            const char *name, mcc_word_t pidx, int type, mcc_word_t addend) {
    if (*len >= *cap) {
        size_t old_sz = (size_t)(*cap) * sizeof(m_reloc_t);
        int ncap = (*cap) ? (*cap) * 2 : 64;
        *arr = mcc_realloc(*arr, old_sz, (size_t)ncap * sizeof(m_reloc_t));
        *cap = ncap;
    }
    m_reloc_t *r = &(*arr)[(*len)++];
    mcc_fmt(r->name, 64, "%s", name);
    r->patch_idx = pidx;
    r->type = type;
    r->addend = addend;
}

static void emit_mexe_runtime_trampolines(cg_t *cg, int need_div) {
    emit_label(cg, "_mexe_entry", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    emit_push(cg, RS_NONE, 0, 0);
    emit_push(cg, RS_NONE, 0, 0);
    emit_call(cg, "fn_main");
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 2);
    emit_pop(cg, RS_NONE, REG_RP);
    emit_ret(cg);

    if (need_div) {
        mcc_word_t sys_vec = (mcc_target.arch == ARCH_MAYN32)
                             ? (mcc_word_t)0x100011
                             : (mcc_word_t)0x1000000000011;
        emit_label(cg, "__rt_sdiv", 1);
        emit_push(cg, RS_NONE, 1, REG_RP);
        emit_push(cg, RS_NONE, 0, 19);
        emit_push(cg, RS_SP, 1, 4);
        emit_push(cg, RS_SP, 1, 4);
        emit_push(cg, RS_NONE, 0, 0);
        emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, sys_vec);
        emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 4);
        emit_pop(cg, RS_NONE, REG_RP);
        emit_ret(cg);

        emit_label(cg, "__rt_smod", 1);
        emit_push(cg, RS_NONE, 1, REG_RP);
        emit_push(cg, RS_NONE, 0, 20);
        emit_push(cg, RS_SP, 1, 4);
        emit_push(cg, RS_SP, 1, 4);
        emit_push(cg, RS_NONE, 0, 0);
        emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, sys_vec);
        emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 4);
        emit_pop(cg, RS_NONE, REG_RP);
        emit_ret(cg);
    }
}

static void fpu_jmp(cg_t *cg, const char *lbl) {
    emit_move_ex(cg, RS_NONE, REG_IP, NULL, RS_NONE, 0, 0, lbl, 0);
}

static void fpu_br(cg_t *cg, int cond_srs, int cond_lit, mcc_word_t cond_val,
                   const char *t_lbl, const char *f_lbl) {
    emit_move(cg, RS_NONE, REG_RC, cond_srs, cond_lit, cond_val);
    emit_move_ex(cg, RS_NONE, REG_RA, NULL, RS_NONE, 0, 0, t_lbl, 0);
    emit_move_ex(cg, RS_NONE, REG_RB, NULL, RS_NONE, 0, 0, f_lbl, 0);
    emit_move(cg, RS_NONE, REG_IP, RS_NONE, 1, REG_SW);
}

/* Emit resource-aware System Control FPU discovery prefix inside __rt_f* (a=[SP+2], b=[SP+1]).
 * Scans Tile 0x380 ("MSYS") resource descriptors via Portal 6 so it never touches an unmapped
 * TILE_FPU (0x700) on FPU-less SoCs. On hit, maps Portal 6 -> 0x700, runs op, returns in RA.
 * On miss, unmaps Portal 6 and falls through to pure-integer IEEE-754 SW fallback. */
static void fpu_emit_auto_probe(cg_t *cg, const char *name, int op_reg, int has_b, int is_fle) {
    char hw_lbl[64], sw_lbl[64], scan_lbl[64], loop_lbl[64], next_lbl[64], found_lbl[64];
    mcc_word_t sys_cfg = ((mcc_word_t)1 << 31) | ((mcc_word_t)0x380 << 16);
    mcc_word_t fpu_cfg = ((mcc_word_t)1 << 31) | ((mcc_word_t)TILE_FPU << 16);
    mcc_fmt(hw_lbl,    64, ".L_%s_hw",    name);
    mcc_fmt(sw_lbl,    64, ".L_%s_sw",    name);
    mcc_fmt(scan_lbl,  64, ".L_%s_scan",  name);
    mcc_fmt(loop_lbl,  64, ".L_%s_loop",  name);
    mcc_fmt(next_lbl,  64, ".L_%s_next",  name);
    mcc_fmt(found_lbl, 64, ".L_%s_found", name);

    /* Save 2 scratch words: [SP+1]=count, [SP+0]=index; caller args shift to [SP+4]=a, [SP+3]=b */
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    emit_move(cg, RS_NONE, MMIO_PORTAL_IDX, RS_NONE, 0, PORTAL_FPU);
    emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, sys_cfg);
    emit_alu(cg, ALU_EQ, RS_NONE, 1, FPU_PORTAL_BASE + 0,
             RS_NONE, 0, (mcc_word_t)0x4D535953U, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, scan_lbl, sw_lbl);

    emit_label(cg, scan_lbl, 0);
    emit_move(cg, RS_SP, 1, RS_NONE, 1, FPU_PORTAL_BASE + 3); /* SYS_RESOURCE_COUNT */
    emit_move(cg, RS_SP, 0, RS_NONE, 0, 0);

    emit_label(cg, loop_lbl, 0);
    emit_alu(cg, ALU_LT, RS_SP, 1, 0, RS_SP, 1, 1, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, next_lbl, sw_lbl);

    emit_label(cg, next_lbl, 0);
    /* base = 0x1000 + index * 8 */
    emit_alu(cg, ALU_SHL, RS_SP, 1, 0, RS_NONE, 0, 3, RS_NONE, REG_RA);
    emit_alu(cg, ALU_ADD, RS_NONE, 1, REG_RA, RS_NONE, 0, 0x1000, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 0, sys_cfg, RS_NONE, REG_RA);
    emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 1, REG_RA);
    emit_alu(cg, ALU_EQ, RS_NONE, 1, FPU_PORTAL_BASE + 0, RS_NONE, 0, 0x0008, RS_NONE, REG_RC);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    fpu_br(cg, RS_NONE, 1, REG_RC, found_lbl, loop_lbl);

    emit_label(cg, found_lbl, 0);
    emit_alu(cg, ALU_EQ, RS_NONE, 1, FPU_PORTAL_BASE + 2, RS_NONE, 0, TILE_FPU, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, hw_lbl, loop_lbl);

    emit_label(cg, hw_lbl, 0);
    emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, fpu_cfg);
    emit_move(cg, RS_NONE, FPU_PORTAL_BASE + FPU_OP_A, RS_SP, 1, 4);
    if (has_b) emit_move(cg, RS_NONE, FPU_PORTAL_BASE + FPU_OP_B, RS_SP, 1, 3);
    if (is_fle) {
        emit_move(cg, RS_NONE, REG_RA, RS_NONE, 1, FPU_PORTAL_BASE + FPU_OP_FLT);
        emit_move(cg, RS_NONE, REG_RB, RS_NONE, 1, FPU_PORTAL_BASE + FPU_OP_FEQ);
        emit_alu(cg, ALU_OR, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    } else {
        emit_move(cg, RS_NONE, REG_RA, RS_NONE, 1, FPU_PORTAL_BASE + op_reg);
    }
    emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 2);
    emit_pop(cg, RS_NONE, REG_RP);
    emit_ret(cg);

    emit_label(cg, sw_lbl, 0);
    emit_move(cg, RS_NONE, MMIO_PORTAL_CFG, RS_NONE, 0, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, 2);
}

/* Helper to emit a 1-word register-saving return from __rt_f* SW bodies */
static void fpu_sw_ret(cg_t *cg, int nframe) {
    if (nframe > 0) emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, nframe);
    emit_pop(cg, RS_NONE, REG_RP);
    emit_ret(cg);
}

/* Emit pure-integer IEEE-754 binary32 software helpers (mask to 32 bits for MAYN64 safety).
 * Frame convention on entry after PUSH RP: a=[SP+2], b=[SP+1], saved_RP=[SP+0]. */
static void emit_rt_fpu_helpers(cg_t *cg, int is_auto) {
    const mcc_word_t M32   = (mcc_word_t)0xFFFFFFFFU;
    const mcc_word_t SBIT  = (mcc_word_t)0x80000000U;
    const mcc_word_t ABS_M = (mcc_word_t)0x7FFFFFFFU;
    const mcc_word_t IMP   = (mcc_word_t)0x00800000U;
    const mcc_word_t FRACM = (mcc_word_t)0x007FFFFFU;

    /* ---- __rt_feq(a, b) ---- */
    emit_label(cg, "__rt_feq", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "feq", FPU_OP_FEQ, 1, 0);
    /* Mask both to 32 bits; if (a|b)&0x7FFFFFFF == 0 return 1 (-0.0 == +0.0) */
    emit_alu(cg, ALU_AND, RS_SP, 1, 2, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 1, RS_NONE, 0, M32, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, ABS_M, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_feq_nz", ".L_feq_true");
    emit_label(cg, ".L_feq_nz", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 2, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 1, RS_NONE, 0, M32, RS_NONE, REG_RB);
    emit_alu(cg, ALU_EQ,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 0);
    emit_label(cg, ".L_feq_true", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 1);
    fpu_sw_ret(cg, 0);

    /* ---- __rt_flt(a, b) ---- */
    /* Convert sign-magnitude f32 to ordered unsigned key: if sign, ~x; else x ^ 0x80000000 */
    emit_label(cg, "__rt_flt", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "flt", FPU_OP_FLT, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    /* If both zero (ignoring sign), return 0 */
    emit_alu(cg, ALU_AND, RS_SP, 1, 4, RS_NONE, 0, ABS_M, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 3, RS_NONE, 0, ABS_M, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_flt_nz", ".L_flt_z");
    emit_label(cg, ".L_flt_z", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 2);
    emit_label(cg, ".L_flt_nz", 0);
    /* key(a) -> [SP+1] */
    emit_alu(cg, ALU_AND, RS_SP, 1, 4, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_flt_aneg", ".L_flt_apos");
    emit_label(cg, ".L_flt_aneg", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 4, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 0, M32, RS_SP, 1);
    fpu_jmp(cg, ".L_flt_b");
    emit_label(cg, ".L_flt_apos", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 4, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 1);
    emit_label(cg, ".L_flt_b", 0);
    /* key(b) -> [SP+0] */
    emit_alu(cg, ALU_AND, RS_SP, 1, 3, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_flt_bneg", ".L_flt_bpos");
    emit_label(cg, ".L_flt_bneg", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 3, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 0, M32, RS_SP, 0);
    fpu_jmp(cg, ".L_flt_cmp");
    emit_label(cg, ".L_flt_bpos", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 3, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 0);
    emit_label(cg, ".L_flt_cmp", 0);
    emit_alu(cg, ALU_LTU, RS_SP, 1, 1, RS_SP, 1, 0, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 2);

    /* ---- __rt_fle(a, b) ---- */
    emit_label(cg, "__rt_fle", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "fle", FPU_OP_FLT, 1, 1);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    emit_move(cg, RS_SP, 1, RS_SP, 1, 4);
    emit_move(cg, RS_SP, 0, RS_SP, 1, 3);
    emit_call(cg, "__rt_flt");
    fpu_br(cg, RS_NONE, 1, REG_RA, ".L_fle_yes", ".L_fle_eq");
    emit_label(cg, ".L_fle_yes", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 1);
    fpu_sw_ret(cg, 2);
    emit_label(cg, ".L_fle_eq", 0);
    emit_call(cg, "__rt_feq");
    fpu_sw_ret(cg, 2);

    /* ---- __rt_itof(int32 a) ---- */
    /* Local frame (3 words): [SP+2]=sign, [SP+1]=mag, [SP+0]=exp */
    emit_label(cg, "__rt_itof", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "itof", FPU_OP_ITOF, 0, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -3);
    emit_alu(cg, ALU_AND, RS_SP, 1, 5, RS_NONE, 0, M32, RS_NONE, REG_RA);
    fpu_br(cg, RS_NONE, 1, REG_RA, ".L_itof_nz", ".L_itof_z");
    emit_label(cg, ".L_itof_z", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 3);
    emit_label(cg, ".L_itof_nz", 0);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 2);
    fpu_br(cg, RS_SP, 1, 2, ".L_itof_neg", ".L_itof_pos");
    emit_label(cg, ".L_itof_neg", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 5, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SUB, RS_NONE, 0, 0, RS_NONE, 1, REG_RA, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, M32, RS_SP, 1);
    fpu_jmp(cg, ".L_itof_norm");
    emit_label(cg, ".L_itof_pos", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 5, RS_NONE, 0, M32, RS_SP, 1);
    emit_label(cg, ".L_itof_norm", 0);
    emit_move(cg, RS_SP, 0, RS_NONE, 0, 150); /* 127 + 23 */
    emit_label(cg, ".L_itof_shl", 0);
    emit_alu(cg, ALU_LTU, RS_SP, 1, 1, RS_NONE, 0, IMP, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_itof_shl_step", ".L_itof_shr");
    emit_label(cg, ".L_itof_shl_step", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 1, RS_NONE, 0, 1, RS_SP, 1);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    fpu_jmp(cg, ".L_itof_shl");
    emit_label(cg, ".L_itof_shr", 0);
    emit_alu(cg, ALU_LTU, RS_NONE, 0, (mcc_word_t)0x00FFFFFFU, RS_SP, 1, 1, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_itof_shr_step", ".L_itof_pack");
    emit_label(cg, ".L_itof_shr_step", 0);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 1, RS_NONE, 0, 1, RS_SP, 1);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    fpu_jmp(cg, ".L_itof_shr");
    emit_label(cg, ".L_itof_pack", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 1, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 0, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_SP, 1, 2, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 3);

    /* ---- __rt_ftoi(float a) ---- */
    /* Local frame (3 words): [SP+2]=sign, [SP+1]=exp, [SP+0]=mant */
    emit_label(cg, "__rt_ftoi", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "ftoi", FPU_OP_FTOI, 0, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -3);
    emit_alu(cg, ALU_AND, RS_SP, 1, 5, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 2);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, 0xFF, RS_SP, 1);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 0, IMP, RS_SP, 0);
    /* exp < 127 => 0 */
    emit_alu(cg, ALU_LT, RS_SP, 1, 1, RS_NONE, 0, 127, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_ftoi_zero", ".L_ftoi_ok");
    emit_label(cg, ".L_ftoi_zero", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 3);
    emit_label(cg, ".L_ftoi_ok", 0);
    /* e = exp - 127 -> [SP+1] */
    emit_alu(cg, ALU_SUB, RS_SP, 1, 1, RS_NONE, 0, 127, RS_SP, 1);
    /* if e >= 23: mant <<= (e - 23); else mant >>= (23 - e) */
    emit_alu(cg, ALU_LT, RS_SP, 1, 1, RS_NONE, 0, 23, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_ftoi_shr", ".L_ftoi_shl");
    emit_label(cg, ".L_ftoi_shr", 0);
    emit_alu(cg, ALU_SUB, RS_NONE, 0, 23, RS_SP, 1, 1, RS_NONE, REG_RB);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 0, RS_NONE, 1, REG_RB, RS_SP, 0);
    fpu_jmp(cg, ".L_ftoi_sgn");
    emit_label(cg, ".L_ftoi_shl", 0);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 1, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 0, RS_NONE, 1, REG_RB, RS_SP, 0);
    emit_label(cg, ".L_ftoi_sgn", 0);
    fpu_br(cg, RS_SP, 1, 2, ".L_ftoi_neg", ".L_ftoi_done");
    emit_label(cg, ".L_ftoi_neg", 0);
    emit_alu(cg, ALU_SUB, RS_NONE, 0, 0, RS_SP, 1, 0, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 3);
    emit_label(cg, ".L_ftoi_done", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_SP, 1, 0);
    fpu_sw_ret(cg, 3);

    /* ---- __rt_fsub(a, b) = __rt_fadd(a, b ^ 0x80000000) ---- */
    emit_label(cg, "__rt_fsub", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "fsub", FPU_OP_FSUB, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -2);
    emit_move(cg, RS_SP, 1, RS_SP, 1, 4);
    emit_alu(cg, ALU_XOR, RS_SP, 1, 3, RS_NONE, 0, SBIT, RS_SP, 0);
    emit_call(cg, "__rt_fadd");
    fpu_sw_ret(cg, 2);

    /* ---- __rt_fadd(a, b) ---- */
    /* Local frame (7 words):
     *   [SP+6]=sa, [SP+5]=ea, [SP+4]=ma, [SP+3]=sb, [SP+2]=eb, [SP+1]=mb, [SP+0]=tmp
     *   caller args at [SP+9]=a, [SP+8]=b */
    emit_label(cg, "__rt_fadd", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "fadd", FPU_OP_FADD, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -7);
    /* Unpack a */
    emit_alu(cg, ALU_AND, RS_SP, 1, 9, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 6);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, 0xFF, RS_SP, 5);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, FRACM, RS_SP, 4);
    fpu_br(cg, RS_SP, 1, 5, ".L_fa_ma", ".L_fa_unpack_b");
    emit_label(cg, ".L_fa_ma", 0);
    emit_alu(cg, ALU_OR, RS_SP, 1, 4, RS_NONE, 0, IMP, RS_SP, 4);
    /* Unpack b */
    emit_label(cg, ".L_fa_unpack_b", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, SBIT, RS_SP, 3);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, 0xFF, RS_SP, 2);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, FRACM, RS_SP, 1);
    fpu_br(cg, RS_SP, 1, 2, ".L_fa_mb", ".L_fa_chkz");
    emit_label(cg, ".L_fa_mb", 0);
    emit_alu(cg, ALU_OR, RS_SP, 1, 1, RS_NONE, 0, IMP, RS_SP, 1);
    emit_label(cg, ".L_fa_chkz", 0);
    /* If a == 0 return b; if b == 0 return a */
    fpu_br(cg, RS_SP, 1, 5, ".L_fa_nz_a", ".L_fa_ret_b");
    emit_label(cg, ".L_fa_ret_b", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 7);
    emit_label(cg, ".L_fa_nz_a", 0);
    fpu_br(cg, RS_SP, 1, 2, ".L_fa_align", ".L_fa_ret_a");
    emit_label(cg, ".L_fa_ret_a", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 9, RS_NONE, 0, M32, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 7);
    /* Align smaller exp to larger exp (shift up by 0, keep guard at 3 bits via <<3) */
    emit_label(cg, ".L_fa_align", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 4, RS_NONE, 0, 3, RS_SP, 4);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 1, RS_NONE, 0, 3, RS_SP, 1);
    emit_alu(cg, ALU_LT, RS_SP, 1, 5, RS_SP, 1, 2, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_swap", ".L_fa_no_swap");
    emit_label(cg, ".L_fa_swap", 0);
    emit_move(cg, RS_SP, 0, RS_SP, 1, 6); emit_move(cg, RS_SP, 6, RS_SP, 1, 3); emit_move(cg, RS_SP, 3, RS_SP, 1, 0);
    emit_move(cg, RS_SP, 0, RS_SP, 1, 5); emit_move(cg, RS_SP, 5, RS_SP, 1, 2); emit_move(cg, RS_SP, 2, RS_SP, 1, 0);
    emit_move(cg, RS_SP, 0, RS_SP, 1, 4); emit_move(cg, RS_SP, 4, RS_SP, 1, 1); emit_move(cg, RS_SP, 1, RS_SP, 1, 0);
    emit_label(cg, ".L_fa_no_swap", 0);
    /* diff = ea - eb -> [SP+0] (saved across fpu_br!) */
    emit_alu(cg, ALU_SUB, RS_SP, 1, 5, RS_SP, 1, 2, RS_SP, 0);
    emit_alu(cg, ALU_LT, RS_SP, 1, 0, RS_NONE, 0, 31, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_sh", ".L_fa_zero_b");
    emit_label(cg, ".L_fa_zero_b", 0);
    emit_move(cg, RS_SP, 1, RS_NONE, 0, 0);
    fpu_jmp(cg, ".L_fa_op");
    emit_label(cg, ".L_fa_sh", 0);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 1, RS_SP, 1, 0, RS_SP, 1);
    emit_label(cg, ".L_fa_op", 0);
    /* Same sign? */
    emit_alu(cg, ALU_XOR, RS_SP, 1, 6, RS_SP, 1, 3, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_diff", ".L_fa_same");
    emit_label(cg, ".L_fa_same", 0);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 4, RS_SP, 1, 1, RS_SP, 4);
    fpu_jmp(cg, ".L_fa_norm");
    emit_label(cg, ".L_fa_diff", 0);
    emit_alu(cg, ALU_LTU, RS_SP, 1, 4, RS_SP, 1, 1, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_sub_ba", ".L_fa_sub_ab");
    emit_label(cg, ".L_fa_sub_ab", 0);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 4, RS_SP, 1, 1, RS_SP, 4);
    fpu_jmp(cg, ".L_fa_norm");
    emit_label(cg, ".L_fa_sub_ba", 0);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 1, RS_SP, 1, 4, RS_SP, 4);
    emit_move(cg, RS_SP, 6, RS_SP, 1, 3);
    /* Normalize [SP+4] to bit 26 (0x04000000 = IMP << 3) */
    emit_label(cg, ".L_fa_norm", 0);
    fpu_br(cg, RS_SP, 1, 4, ".L_fa_nz", ".L_fa_z");
    emit_label(cg, ".L_fa_z", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 7);
    emit_label(cg, ".L_fa_nz", 0);
    emit_label(cg, ".L_fa_shr", 0);
    emit_alu(cg, ALU_LTU, RS_NONE, 0, (mcc_word_t)0x07FFFFFFU, RS_SP, 1, 4, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_shr_s", ".L_fa_shl");
    emit_label(cg, ".L_fa_shr_s", 0);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 4, RS_NONE, 0, 1, RS_SP, 4);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 5, RS_NONE, 0, 1, RS_SP, 5);
    fpu_jmp(cg, ".L_fa_shr");
    emit_label(cg, ".L_fa_shl", 0);
    emit_alu(cg, ALU_LTU, RS_SP, 1, 4, RS_NONE, 0, (mcc_word_t)0x04000000U, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_shl_s", ".L_fa_pack");
    emit_label(cg, ".L_fa_shl_s", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 4, RS_NONE, 0, 1, RS_SP, 4);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 5, RS_NONE, 0, 1, RS_SP, 5);
    fpu_jmp(cg, ".L_fa_shl");
    emit_label(cg, ".L_fa_pack", 0);
    /* Round guard bits and shift right 3 */
    emit_alu(cg, ALU_ADD, RS_SP, 1, 4, RS_NONE, 0, 4, RS_SP, 4);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 4, RS_NONE, 0, 3, RS_SP, 4);
    emit_alu(cg, ALU_LTU, RS_NONE, 0, (mcc_word_t)0x00FFFFFFU, RS_SP, 1, 4, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fa_rnd_ov", ".L_fa_emit");
    emit_label(cg, ".L_fa_rnd_ov", 0);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 4, RS_NONE, 0, 1, RS_SP, 4);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 5, RS_NONE, 0, 1, RS_SP, 5);
    emit_label(cg, ".L_fa_emit", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 4, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 5, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_SP, 1, 6, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 7);

    /* ---- __rt_fmul(a, b) ---- */
    /* Uses 12-bit split (ah*bh, ah*bl + al*bh) so it never overflows 32-bit ALU_MUL!
     * Frame (7 words): [SP+6]=sgn, [SP+5]=exp, [SP+4]=ah, [SP+3]=al, [SP+2]=bh, [SP+1]=bl, [SP+0]=p
     * caller args at [SP+9]=a, [SP+8]=b */
    emit_label(cg, "__rt_fmul", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "fmul", FPU_OP_FMUL, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -7);
    emit_alu(cg, ALU_AND, RS_SP, 1, 9, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RB);
    /* sign = (a^b) & 0x80000000 */
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, SBIT, RS_SP, 6);
    /* exp_a -> [SP+5], exp_b -> [SP+0] */
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 23, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, 0xFF, RS_SP, 5);
    fpu_br(cg, RS_SP, 1, 5, ".L_fm_eb", ".L_fm_z");
    emit_label(cg, ".L_fm_eb", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RB);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RB, RS_NONE, 0, 23, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, 0xFF, RS_SP, 0);
    fpu_br(cg, RS_SP, 1, 0, ".L_fm_go", ".L_fm_z");
    emit_label(cg, ".L_fm_z", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 7);
    emit_label(cg, ".L_fm_go", 0);
    /* exp = ea + eb - 127 */
    emit_alu(cg, ALU_ADD, RS_SP, 1, 5, RS_SP, 1, 0, RS_SP, 5);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 5, RS_NONE, 0, 127, RS_SP, 5);
    /* Reload a, b (fpu_br clobbers RA/RB) */
    emit_alu(cg, ALU_AND, RS_SP, 1, 9, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RB);
    /* ma = (a & FRACM) | IMP, split into 12-bit ah, al */
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 0, IMP, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 12, RS_SP, 4);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, 0xFFF, RS_SP, 3);
    /* mb split */
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, FRACM, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RB, RS_NONE, 0, IMP, RS_NONE, REG_RB);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RB, RS_NONE, 0, 12, RS_SP, 2);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, 0xFFF, RS_SP, 1);
    /* p = ((ah*bh) << 1) + ((ah*bl + al*bh + ((al*bl)>>12)) >> 11) -> scaled to bit 23/24 */
    emit_alu(cg, ALU_MUL, RS_SP, 1, 4, RS_SP, 1, 2, RS_SP, 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    emit_alu(cg, ALU_MUL, RS_SP, 1, 4, RS_SP, 1, 1, RS_NONE, REG_RA);
    emit_alu(cg, ALU_MUL, RS_SP, 1, 3, RS_SP, 1, 2, RS_NONE, REG_RB);
    emit_alu(cg, ALU_ADD, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_MUL, RS_SP, 1, 3, RS_SP, 1, 1, RS_NONE, REG_RB);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RB, RS_NONE, 0, 12, RS_NONE, REG_RB);
    emit_alu(cg, ALU_ADD, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 11, RS_NONE, REG_RA);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 0, RS_NONE, 1, REG_RA, RS_SP, 0);
    /* Normalize if p >= 0x01000000 */
    emit_alu(cg, ALU_LTU, RS_NONE, 0, (mcc_word_t)0x00FFFFFFU, RS_SP, 1, 0, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fm_sh1", ".L_fm_pack");
    emit_label(cg, ".L_fm_sh1", 0);
    emit_alu(cg, ALU_SHR, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 5, RS_NONE, 0, 1, RS_SP, 5);
    emit_label(cg, ".L_fm_pack", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 0, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 5, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_SP, 1, 6, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 7);

    /* ---- __rt_fdiv(a, b) ---- */
    /* 24-iteration restoring shift-subtract on 24-bit mantissas (exact on 32b & 64b).
     * Frame (6 words): [SP+5]=sgn, [SP+4]=exp, [SP+3]=rem, [SP+2]=div, [SP+1]=quot, [SP+0]=cnt
     * caller args at [SP+8]=a, [SP+7]=b */
    emit_label(cg, "__rt_fdiv", 1);
    emit_push(cg, RS_NONE, 1, REG_RP);
    if (is_auto) fpu_emit_auto_probe(cg, "fdiv", FPU_OP_FDIV, 1, 0);
    emit_move(cg, RS_NONE, REG_SP, RS_SP, 0, -6);
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 7, RS_NONE, 0, M32, RS_NONE, REG_RB);
    emit_alu(cg, ALU_XOR, RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, SBIT, RS_SP, 5);
    /* exp_a -> [SP+4], exp_b -> [SP+0] */
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RA, RS_NONE, 0, 23, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, 0xFF, RS_SP, 4);
    emit_alu(cg, ALU_SHR, RS_NONE, 1, REG_RB, RS_NONE, 0, 23, RS_NONE, REG_RC);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RC, RS_NONE, 0, 0xFF, RS_SP, 0);
    /* Check zero dividend or divisor */
    fpu_br(cg, RS_SP, 1, 4, ".L_fd_nz_a", ".L_fd_z");
    emit_label(cg, ".L_fd_nz_a", 0);
    fpu_br(cg, RS_SP, 1, 0, ".L_fd_go", ".L_fd_z");
    emit_label(cg, ".L_fd_z", 0);
    emit_move(cg, RS_NONE, REG_RA, RS_NONE, 0, 0);
    fpu_sw_ret(cg, 6);
    emit_label(cg, ".L_fd_go", 0);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 4, RS_SP, 1, 0, RS_SP, 4);
    emit_alu(cg, ALU_ADD, RS_SP, 1, 4, RS_NONE, 0, 127, RS_SP, 4);
    /* Reload a, b (fpu_br clobbers RA/RB) */
    emit_alu(cg, ALU_AND, RS_SP, 1, 8, RS_NONE, 0, M32, RS_NONE, REG_RA);
    emit_alu(cg, ALU_AND, RS_SP, 1, 7, RS_NONE, 0, M32, RS_NONE, REG_RB);
    /* rem = ma, div = mb */
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RA, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 0, IMP, RS_SP, 3);
    emit_alu(cg, ALU_AND, RS_NONE, 1, REG_RB, RS_NONE, 0, FRACM, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RB, RS_NONE, 0, IMP, RS_SP, 2);
    /* If rem < div: rem <<= 1; exp-- */
    emit_alu(cg, ALU_LTU, RS_SP, 1, 3, RS_SP, 1, 2, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fd_pre", ".L_fd_loop_init");
    emit_label(cg, ".L_fd_pre", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 3, RS_NONE, 0, 1, RS_SP, 3);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 4, RS_NONE, 0, 1, RS_SP, 4);
    emit_label(cg, ".L_fd_loop_init", 0);
    emit_move(cg, RS_SP, 1, RS_NONE, 0, 0);  /* quot = 0 */
    emit_move(cg, RS_SP, 0, RS_NONE, 0, 24); /* 24 bits */
    emit_label(cg, ".L_fd_loop", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 1, RS_NONE, 0, 1, RS_SP, 1);
    emit_alu(cg, ALU_LTU, RS_SP, 1, 3, RS_SP, 1, 2, RS_NONE, REG_RC);
    fpu_br(cg, RS_NONE, 1, REG_RC, ".L_fd_skip", ".L_fd_sub");
    emit_label(cg, ".L_fd_sub", 0);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 3, RS_SP, 1, 2, RS_SP, 3);
    emit_alu(cg, ALU_OR,  RS_SP, 1, 1, RS_NONE, 0, 1, RS_SP, 1);
    emit_label(cg, ".L_fd_skip", 0);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 3, RS_NONE, 0, 1, RS_SP, 3);
    emit_alu(cg, ALU_SUB, RS_SP, 1, 0, RS_NONE, 0, 1, RS_SP, 0);
    fpu_br(cg, RS_SP, 1, 0, ".L_fd_loop", ".L_fd_pack");
    emit_label(cg, ".L_fd_pack", 0);
    emit_alu(cg, ALU_AND, RS_SP, 1, 1, RS_NONE, 0, FRACM, RS_NONE, REG_RA);
    emit_alu(cg, ALU_SHL, RS_SP, 1, 4, RS_NONE, 0, 23, RS_NONE, REG_RB);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_NONE, 1, REG_RB, RS_NONE, REG_RA);
    emit_alu(cg, ALU_OR,  RS_NONE, 1, REG_RA, RS_SP, 1, 5, RS_NONE, REG_RA);
    fpu_sw_ret(cg, 6);
}

static int cg_contains_str(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    size_t hl = (size_t)strlen(hay);
    size_t nl = (size_t)strlen(needle);
    if (nl == 0) return 1;
    if (nl > hl) return 0;
    for (size_t i = 0; i <= hl - nl; i++) {
        if (memcmp(hay + i, needle, nl) == 0) return 1;
    }
    return 0;
}

static void mark_init_func_refs(node_t *n, ir_func_t **fns, int *live, int nfuncs) {
    if (!n) return;
    if (n->kind == ND_VAR && n->sym && n->sym->kind == SYM_FUNC && n->sym->name) {
        for (int j = 0; j < nfuncs; j++) {
            if (strcmp(fns[j]->name, n->sym->name) == 0) live[j] = 1;
        }
        return;
    }
    if (n->kind == ND_INIT_LIST) {
        for (node_t *it = n->init_items; it; it = it->next) {
            mark_init_func_refs(it, fns, live, nfuncs);
        }
        return;
    }
    mark_init_func_refs(n->lhs, fns, live, nfuncs);
    mark_init_func_refs(n->rhs, fns, live, nfuncs);
}

void codegen_mayn(ir_prog_t *prog, int out_fd) {
    cg_t cg;
    memset(&cg, 0, sizeof(cg));
    for (int i = 0; i < 256; i++) cg.sym_buckets[i] = -1;

    int has_main = 0;
    int nfuncs = 0;
    for (ir_func_t *fn = prog->funcs; fn; fn = fn->next) {
        if (strcmp(fn->name, "main") == 0) has_main = 1;
        nfuncs++;
    }

    /* Reserve 0x00..0x3F for MEX2 MHEP heap descriptor (kernel/syscall.c:622)
     * and place _mexe_entry right at offset 0x40. */
    if (mcc_target.mexe_mode && has_main) {
        int need_div = (mcc_target.div_mode == DIV_SYSCALL);
        emit_space(&cg, 0x40);
        emit_mexe_runtime_trampolines(&cg, need_div);
    }

    if (prog->uses_float && mcc_target.fpu_mode != FPU_PORTAL) {
        emit_rt_fpu_helpers(&cg, mcc_target.fpu_mode == FPU_AUTO);
    }

    /* Dead static function elimination */
    ir_func_t **fns = NULL;
    int *live = NULL;
    if (nfuncs > 0) {
        fns = mcc_malloc((size_t)nfuncs * sizeof(ir_func_t *));
        live = mcc_calloc((size_t)nfuncs, sizeof(int));
        int fi = 0;
        for (ir_func_t *fn = prog->funcs; fn; fn = fn->next) {
            fns[fi] = fn;
            if (!fn->is_static || strcmp(fn->name, "main") == 0) live[fi] = 1;
            fi++;
        }
        for (global_var_t *gv = prog->globals; gv; gv = gv->next) {
            if (gv->init_expr) mark_init_func_refs(gv->init_expr, fns, live, nfuncs);
        }
        int changed = 1;
        while (changed) {
            changed = 0;
            for (int i = 0; i < nfuncs; i++) {
                if (!live[i]) continue;
                for (ir_bb_t *bb = fns[i]->bbs; bb; bb = bb->next) {
                    for (ir_inst_t *in = bb->head; in; in = in->next) {
                        if (in->op == IR_NOP || !in->label) continue;
                        if (in->op == IR_CALL || in->op == IR_ADDR_FUNC) {
                            for (int j = 0; j < nfuncs; j++) {
                                if (!live[j] && strcmp(fns[j]->name, in->label) == 0) {
                                    live[j] = 1;
                                    changed = 1;
                                }
                            }
                        } else if (in->op == IR_ASM) {
                            char fn_lbl[96];
                            for (int j = 0; j < nfuncs; j++) {
                                if (!live[j] && fns[j]->is_static) {
                                    mcc_fmt(fn_lbl, 96, "fn_%s", fns[j]->name);
                                    if (cg_contains_str(in->label, fn_lbl)) {
                                        live[j] = 1;
                                        changed = 1;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        for (int i = 0; i < nfuncs; i++) {
            if (live[i]) emit_func(&cg, fns[i]);
        }
        free(fns);
        free(live);
    }

    /* Emit globals */
    for (global_var_t *gv = prog->globals; gv; gv = gv->next) {
        char gsym[96];
        if (gv->sym->link_name) mcc_fmt(gsym, 96, "%s", gv->sym->link_name);
        else mcc_fmt(gsym, 96, "_g_%s", gv->sym->name);
        emit_label(&cg, gsym, !gv->sym->is_static && !gv->sym->link_name);

        int total = (gv->sym->ty && gv->sym->ty->size > 0) ? gv->sym->ty->size : 1;
        if (!gv->init_expr) {
            emit_space(&cg, total);
        } else if (gv->init_expr->kind == ND_INIT_LIST) {
            mcc_word_t *vals = mcc_calloc((size_t)total, sizeof(mcc_word_t));
            char **refs = mcc_calloc((size_t)total, sizeof(char *));
            for (node_t *it = gv->init_expr->init_items; it; it = it->next) {
                int off = it->init_offset;
                if (off < 0 || off >= total) continue;
                char rbuf[64];
                vals[off] = eval_glob_expr(it, rbuf, 64);
                if (refs[off]) free(refs[off]);
                refs[off] = rbuf[0] ? mcc_strdup(rbuf) : NULL;
            }
            for (int k = 0; k < total; k++) {
                emit_word(&cg, vals[k], refs[k]);
                if (refs[k]) free(refs[k]);
            }
            free(vals);
            free(refs);
        } else {
            char rbuf[64];
            mcc_word_t v = eval_glob_expr(gv->init_expr, rbuf, 64);
            emit_word(&cg, v, rbuf[0] ? rbuf : NULL);
            if (total > 1) emit_space(&cg, total - 1);
        }
    }

    /* Emit string literals (1 word per char + trailing 0 word) */
    for (str_lit_t *sl = prog->strings; sl; sl = sl->next) {
        char slbl[64];
        mcc_fmt(slbl, 64, ".L_str%d", sl->id);
        emit_label(&cg, slbl, 0);
        for (size_t i = 0; i < sl->len; i++) {
            emit_word(&cg, (unsigned char)sl->data[i], NULL);
        }
        emit_word(&cg, 0, NULL);
    }

    /* Pass 1: relax SWI/DWI and IP-relative deltas */
    relax_code(&cg);

    /* Pass 2: encode machine words and collect relocations */
    mcc_uword_t *code = NULL;
    int n_code = 0, cap_code = 0;
    m_reloc_t *relocs = NULL;
    int n_relocs = 0, cap_relocs = 0;
    int is32 = (mcc_target.arch == ARCH_MAYN32);

    for (int i = 0; i < cg.ninsts; i++) {
        m_inst_t *it = &cg.insts[i];
        if (it->kind == M_LABEL) continue;
        if (it->kind == M_SPACE) {
            for (mcc_word_t k = 0; k < it->src; k++) {
                mobj_push_word(&code, &n_code, &cap_code, 0);
            }
            continue;
        }
        if (it->kind == M_WORD) {
            if (it->src_ref) {
                int si = sym_find(&cg, it->src_ref);
                if (si >= 0) {
                    mobj_push_reloc(&relocs, &n_relocs, &cap_relocs,
                                    ".text", n_code, RELOC_ABS_WORD, cg.syms[si].addr + it->src);
                } else {
                    mobj_push_reloc(&relocs, &n_relocs, &cap_relocs,
                                    it->src_ref, n_code, RELOC_ABS_WORD, it->src);
                }
                mobj_push_word(&code, &n_code, &cap_code, 0);
            } else {
                mobj_push_word(&code, &n_code, &cap_code, (mcc_uword_t)it->src);
            }
            continue;
        }
        /* M_MOVE */
        int dst_si = it->dst_ref ? sym_find(&cg, it->dst_ref) : -1;
        int src_si = it->src_ref ? sym_find(&cg, it->src_ref) : -1;
        mcc_word_t dv = it->dst + (dst_si >= 0 ? cg.syms[dst_si].addr : 0);
        mcc_word_t sv = it->src + (src_si >= 0 ? cg.syms[src_si].addr : 0);
        int emit_dst_rel = (it->dst_ref != NULL);
        int emit_src_rel = (it->src_ref != NULL && !it->ip_rel);

        if (it->ip_rel) {
            sv = sv - it->addr;
        }
        if (emit_dst_rel) {
            mobj_push_reloc(&relocs, &n_relocs, &cap_relocs,
                            dst_si >= 0 ? ".text" : it->dst_ref,
                            n_code, RELOC_DWI_DST, dv);
            dv = 0;
        }
        if (emit_src_rel) {
            mobj_push_reloc(&relocs, &n_relocs, &cap_relocs,
                            src_si >= 0 ? ".text" : it->src_ref,
                            n_code + 1, RELOC_ABS_WORD, sv);
            sv = 0;
        }

        if (is32) {
            mcc_uword_t hdr = ((mcc_uword_t)(it->swi & 1) << 31) |
                              ((mcc_uword_t)(it->drs & 7) << 28) |
                              ((mcc_uword_t)(it->srs & 7) << 25) |
                              ((mcc_uword_t)(it->lit & 1) << 24);
            if (it->swi) {
                mcc_uword_t w = hdr | (((mcc_uword_t)dv & 0xFFF) << 12) | ((mcc_uword_t)sv & 0xFFF);
                mobj_push_word(&code, &n_code, &cap_code, w);
            } else {
                mobj_push_word(&code, &n_code, &cap_code, hdr | ((mcc_uword_t)dv & 0xFFFFFF));
                mobj_push_word(&code, &n_code, &cap_code, (mcc_uword_t)sv & 0xFFFFFFFF);
            }
        } else {
            mcc_uword_t hdr = ((mcc_uword_t)(it->swi & 1) << 63) |
                              ((mcc_uword_t)(it->drs & 7) << 60) |
                              ((mcc_uword_t)(it->srs & 7) << 57) |
                              ((mcc_uword_t)(it->lit & 1) << 56);
            if (it->swi) {
                mcc_uword_t w = hdr | (((mcc_uword_t)dv & 0xFFFFFF) << 32) | ((mcc_uword_t)sv & 0xFFFFFFFF);
                mobj_push_word(&code, &n_code, &cap_code, w);
            } else {
                mcc_uword_t dst_mask = ((mcc_uword_t)1 << 56) - 1;
                mobj_push_word(&code, &n_code, &cap_code, hdr | ((mcc_uword_t)dv & dst_mask));
                mobj_push_word(&code, &n_code, &cap_code, (mcc_uword_t)sv);
            }
        }
    }

    /* Count exported symbols */
    int n_exp = 0;
    for (int i = 0; i < cg.nsyms; i++) {
        if (cg.syms[i].is_global) n_exp++;
    }

    /* Collect hardware resource requirements (7 words each, matching mexe_resource_req_t) */
    mcc_uword_t res_reqs[8 * 7];
    int n_res_reqs = 0;
    if (mcc_target.div_mode == DIV_PORTAL && cg.used_div) {
        int p = n_res_reqs * 7;
        res_reqs[p + 0] = TILE_DIV; res_reqs[p + 1] = 1; res_reqs[p + 2] = 1; res_reqs[p + 3] = 1;
        res_reqs[p + 4] = PORTAL_DIV; res_reqs[p + 5] = 2; res_reqs[p + 6] = 0;
        n_res_reqs++;
    }
    if (mcc_target.has_hw_fpu || (mcc_target.fpu_mode == FPU_PORTAL && cg.used_fpu)) {
        int p = n_res_reqs * 7;
        res_reqs[p + 0] = 0x700; /* TILE_FPU */ res_reqs[p + 1] = 1; res_reqs[p + 2] = 1; res_reqs[p + 3] = 1;
        res_reqs[p + 4] = 6; res_reqs[p + 5] = 2; res_reqs[p + 6] = 0;
        n_res_reqs++;
    }
    if (mcc_target.has_dma) {
        int p = n_res_reqs * 7;
        res_reqs[p + 0] = 0x500; /* TILE_DMA */ res_reqs[p + 1] = 1; res_reqs[p + 2] = 1; res_reqs[p + 3] = 1;
        res_reqs[p + 4] = 4; res_reqs[p + 5] = 2; res_reqs[p + 6] = 0;
        n_res_reqs++;
    }

    /* Write MOBJ v2 header (6 words) */
    int bits = (int)mcc_target.arch;
    mcc_uword_t mobj_flags = (mcc_uword_t)2 | (n_res_reqs > 0 ? (mcc_uword_t)0x100 : 0);

    mcc_uword_t hdr[6];
    hdr[0] = (mcc_uword_t)MOBJ_MAGIC;
    hdr[1] = (mcc_uword_t)bits;
    hdr[2] = (mcc_uword_t)n_code;
    hdr[3] = (mcc_uword_t)n_exp;
    hdr[4] = (mcc_uword_t)n_relocs;
    hdr[5] = mobj_flags;
    mcc_write_words(out_fd, hdr, 6, bits);

    /* Write code/data section */
    if (n_code > 0) mcc_write_words(out_fd, code, n_code, bits);

    /* Write symbol table (9 words each, batched into one write) */
    if (n_exp > 0) {
        mcc_uword_t *sbuf = mcc_malloc((size_t)n_exp * 9 * sizeof(mcc_uword_t));
        int sp = 0;
        for (int i = 0; i < cg.nsyms; i++) {
            if (!cg.syms[i].is_global) continue;
            pack_name8(&sbuf[sp], cg.syms[i].name);
            sbuf[sp + 8] = (mcc_uword_t)cg.syms[i].addr;
            sp += 9;
        }
        mcc_write_words(out_fd, sbuf, n_exp * 9, bits);
        free(sbuf);
    }

    /* Write relocation table (11 words each, batched into one write) */
    if (n_relocs > 0) {
        mcc_uword_t *rbuf = mcc_malloc((size_t)n_relocs * 11 * sizeof(mcc_uword_t));
        int rp = 0;
        for (int i = 0; i < n_relocs; i++) {
            pack_name8(&rbuf[rp], relocs[i].name);
            rbuf[rp + 8] = (mcc_uword_t)relocs[i].patch_idx;
            rbuf[rp + 9] = (mcc_uword_t)relocs[i].type;
            rbuf[rp + 10] = (mcc_uword_t)relocs[i].addend;
            rp += 11;
        }
        mcc_write_words(out_fd, rbuf, n_relocs * 11, bits);
        free(rbuf);
    }

    /* Write optional MOBJ resource requirement table */
    if (n_res_reqs > 0) {
        mcc_uword_t nword = (mcc_uword_t)n_res_reqs;
        mcc_write_words(out_fd, &nword, 1, bits);
        mcc_write_words(out_fd, res_reqs, n_res_reqs * 7, bits);
    }

    /* Cleanup */
    for (int i = 0; i < cg.ninsts; i++) {
        if (cg.insts[i].dst_ref) free(cg.insts[i].dst_ref);
        if (cg.insts[i].src_ref) free(cg.insts[i].src_ref);
        if (cg.insts[i].label) free(cg.insts[i].label);
    }
    if (cg.insts) free(cg.insts);
    if (cg.syms) free(cg.syms);
    if (code) free(code);
    if (relocs) free(relocs);
}
