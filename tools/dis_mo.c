/*
 * tools/dis_mo.c — Standalone MOBJ v2 (.mo) disassembler for MAYN64 & MAYN32
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOBJ_MAGIC 0x4D4F424AULL

typedef struct {
    char     name[36];
    uint64_t addr;
} sym_ent_t;

typedef struct {
    char     name[36];
    uint64_t patch_idx;
    uint64_t type;
    int64_t  addend;
} reloc_ent_t;

static const char *REG_NAMES[8] = { "IP", "RP", "SP", "FP", "RA", "RB", "RC", "SW" };

static const char *mmio_name(int64_t v) {
    switch (v) {
        case 0x0008: return "MUX_IDX";
        case 0x0009: return "MUX_TILE";
        case 0x000A: return "MUX_OFFSET";
        case 0x000B: return "MUX_CTRL";
        case 0x000E: return "PORTAL_IDX";
        case 0x000F: return "PORTAL_CFG";
        case 0x0010: return "ALU_A";
        case 0x0011: return "ALU_B";
        case 0x0014: return "ALU_ADD";
        case 0x0015: return "ALU_SUB";
        case 0x0016: return "ALU_MUL";
        case 0x0017: return "ALU_AND";
        case 0x0018: return "ALU_OR";
        case 0x0019: return "ALU_XOR";
        case 0x001A: return "ALU_SHL";
        case 0x001B: return "ALU_SHR";
        case 0x001C: return "ALU_ASR";
        case 0x001D: return "ALU_EQ";
        case 0x001E: return "ALU_LT";
        case 0x001F: return "ALU_LTU";
        case 0x0020: return "TIMER_CYCLES";
        case 0x0030: return "UART_TX";
        case 0x0031: return "UART_RX";
        case 0x0032: return "UART_STATUS";
        default:     return NULL;
    }
}

static int64_t sext(uint64_t v, int bits) {
    if (bits >= 64) return (int64_t)v;
    uint64_t sign = 1ULL << (bits - 1);
    uint64_t mask = (1ULL << bits) - 1;
    v &= mask;
    return (v & sign) ? (int64_t)(v - (1ULL << bits)) : (int64_t)v;
}

static uint64_t read_be(const uint8_t *buf, size_t idx, int is64) {
    int n = is64 ? 8 : 4;
    const uint8_t *p = buf + idx * (size_t)n;
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

static void read_name8(const uint8_t *buf, size_t idx, int is64, char *out) {
    memset(out, 0, 36);
    for (int i = 0; i < 8; i++) {
        uint64_t w = read_be(buf, idx + (size_t)i, is64);
        out[i * 4 + 0] = (char)((w >> 24) & 0xFF);
        out[i * 4 + 1] = (char)((w >> 16) & 0xFF);
        out[i * 4 + 2] = (char)((w >> 8)  & 0xFF);
        out[i * 4 + 3] = (char)(w & 0xFF);
    }
    out[32] = '\0';
}

static void fmt_op(char *out, size_t cap, int rs, int lit, int64_t val, int is_dst) {
    const char *pfx = is_dst ? "" : (lit ? "#" : "");
    if (rs != 0) {
        const char *rname = REG_NAMES[(~rs) & 7];
        if (val == 0) snprintf(out, cap, "%s%s+0", pfx, rname);
        else          snprintf(out, cap, "%s%s%+lld", pfx, rname, (long long)val);
        return;
    }
    if ((is_dst || lit) && val >= 0 && val < 8) {
        snprintf(out, cap, "%s%s", pfx, REG_NAMES[val]);
        return;
    }
    if (is_dst || lit) {
        const char *mn = mmio_name(val);
        if (mn) { snprintf(out, cap, "%s%s", pfx, mn); return; }
    }
    if (val >= -256 && val <= 256) {
        snprintf(out, cap, "%s%lld", pfx, (long long)val);
    } else {
        snprintf(out, cap, "%s0x%llx", pfx, (unsigned long long)val);
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <file.mo>\n", argv[0]);
        return 1;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 24) { fclose(f); fprintf(stderr, "dis_mo: %s: too small\n", argv[1]); return 1; }

    uint8_t *buf = malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fclose(f); free(buf); fprintf(stderr, "dis_mo: read error\n"); return 1;
    }
    fclose(f);

    int is64 = 1;
    if (read_be(buf, 0, 1) != MOBJ_MAGIC) {
        if (read_be(buf, 0, 0) == MOBJ_MAGIC) is64 = 0;
        else { free(buf); fprintf(stderr, "dis_mo: %s: not MOBJ\n", argv[1]); return 1; }
    }

    uint64_t arch = read_be(buf, 1, is64);
    uint64_t nc   = read_be(buf, 2, is64);
    uint64_t ns   = read_be(buf, 3, is64);
    uint64_t nr   = read_be(buf, 4, is64);
    uint64_t ver  = read_be(buf, 5, is64);
    printf("; %s: MOBJ v%llu MAYN%llu, code=%lluw, syms=%llu, relocs=%llu\n",
           argv[1], (unsigned long long)ver, (unsigned long long)arch,
           (unsigned long long)nc, (unsigned long long)ns, (unsigned long long)nr);

    sym_ent_t *syms = ns ? calloc(ns, sizeof(sym_ent_t)) : NULL;
    reloc_ent_t *rels = nr ? calloc(nr, sizeof(reloc_ent_t)) : NULL;

    size_t pos = 6 + (size_t)nc;
    for (uint64_t s = 0; s < ns; s++) {
        read_name8(buf, pos, is64, syms[s].name);
        syms[s].addr = read_be(buf, pos + 8, is64);
        pos += 9;
    }
    for (uint64_t r = 0; r < nr; r++) {
        read_name8(buf, pos, is64, rels[r].name);
        rels[r].patch_idx = read_be(buf, pos + 8, is64);
        rels[r].type      = read_be(buf, pos + 9, is64);
        rels[r].addend    = sext(read_be(buf, pos + 10, is64), (int)arch);
        pos += 11;
    }

    uint64_t i = 0;
    while (i < nc) {
        for (uint64_t s = 0; s < ns; s++) {
            if (syms[s].addr == i) printf("\n%s:\n", syms[s].name);
        }
        uint64_t w = read_be(buf, 6 + (size_t)i, is64);
        int swi, drs, srs, lit;
        int64_t dst, src;
        uint64_t step;
        if (is64) {
            swi = (int)((w >> 63) & 1);
            drs = (int)((w >> 60) & 7);
            srs = (int)((w >> 57) & 7);
            lit = (int)((w >> 56) & 1);
            if (swi) {
                dst = sext((w >> 32) & 0xFFFFFF, 24);
                src = sext(w & 0xFFFFFFFF, 32);
                step = 1;
            } else {
                dst = sext(w & ((1ULL << 56) - 1), 56);
                src = (i + 1 < nc) ? (int64_t)read_be(buf, 6 + (size_t)i + 1, 1) : 0;
                step = 2;
            }
        } else {
            swi = (int)((w >> 31) & 1);
            drs = (int)((w >> 28) & 7);
            srs = (int)((w >> 25) & 7);
            lit = (int)((w >> 24) & 1);
            if (swi) {
                dst = sext((w >> 12) & 0xFFF, 12);
                src = sext(w & 0xFFF, 12);
                step = 1;
            } else {
                dst = sext(w & 0xFFFFFF, 24);
                src = (i + 1 < nc) ? sext(read_be(buf, 6 + (size_t)i + 1, 0), 32) : 0;
                step = 2;
            }
        }

        int has_rel_dst = 0, has_rel_src = 0;
        uint64_t rel_dst_i = 0, rel_src_i = 0;
        for (uint64_t r = 0; r < nr; r++) {
            if (rels[r].patch_idx == i) { has_rel_dst = 1; rel_dst_i = r; }
            if (step == 2 && rels[r].patch_idx == i + 1) { has_rel_src = 1; rel_src_i = r; }
        }

        if (!swi && w == 0 && !has_rel_src) {
            printf("  %04llx:  .word 0\n", (unsigned long long)i);
            i += 1;
            continue;
        }

        char s_str[64], d_str[64];
        fmt_op(s_str, sizeof(s_str), srs, lit, src, 0);
        fmt_op(d_str, sizeof(d_str), drs, 0, dst, 1);
        printf("  %04llx:  [%s] %-18s ~> %s",
               (unsigned long long)i, swi ? "SWI" : "DWI", s_str, d_str);
        if (srs == 7 && lit == 0) {
            int64_t tgt = (int64_t)i + src;
            printf("  ; -> 0x%llx", (unsigned long long)tgt);
            for (uint64_t s = 0; s < ns; s++) {
                if ((int64_t)syms[s].addr == tgt) { printf(" (%s)", syms[s].name); break; }
            }
        }
        if (has_rel_dst) {
            printf("  ; reloc_dst=%s%+lld", rels[rel_dst_i].name, (long long)rels[rel_dst_i].addend);
        }
        if (has_rel_src) {
            printf("  ; reloc_src=%s%+lld", rels[rel_src_i].name, (long long)rels[rel_src_i].addend);
        }
        putchar('\n');
        i += step;
    }

    free(syms);
    free(rels);
    free(buf);
    return 0;
}
