/*
 * pp.c — C Preprocessor for mcc (native Maynix + host compatible)
 */
#include "lex.h"

#define MAX_MACROS     1024
#define MAX_MACRO_ARGS 16
#define MAX_INC_PATHS  32
#define MAX_IF_DEPTH   32
#define MAX_INC_DEPTH  32

typedef struct {
    char  *name;
    size_t name_len;
    char  *body;
    char  *args[MAX_MACRO_ARGS];
    int    nargs;       /* -1 = object-like, >= 0 = function-like */
    int    is_variadic;
    int    active;      /* recursion guard */
    int    hash_next;
} macro_t;

static macro_t *macros = NULL;
static int macro_buckets[256];
static int nmacros = 0;

static char *inc_paths[MAX_INC_PATHS];
static int ninc_paths = 0;

static void pp_ensure_macros(void) {
    if (!macros) {
        macros = mcc_calloc(MAX_MACROS, sizeof(macro_t));
        for (int i = 0; i < 256; i++) macro_buckets[i] = -1;
    }
}

static int pp_hash(const char *s, size_t len) {
    unsigned int h = 5381;
    for (size_t i = 0; i < len; i++) {
        h = ((h << 5) + h) ^ (unsigned char)s[i];
    }
    return (int)(h & 255);
}

void pp_add_include_path(const char *dir) {
    if (ninc_paths < MAX_INC_PATHS) {
        inc_paths[ninc_paths++] = mcc_strdup(dir);
    }
}

static int pp_find_idx(const char *name, size_t len) {
    pp_ensure_macros();
    int h = pp_hash(name, len);
    for (int i = macro_buckets[h]; i >= 0; i = macros[i].hash_next) {
        if (macros[i].name && macros[i].name_len == len &&
            memcmp(macros[i].name, name, len) == 0) {
            return i;
        }
    }
    return -1;
}

static void pp_free_macro_fields(macro_t *m) {
    if (m->body) { free(m->body); m->body = NULL; }
    for (int i = 0; i < m->nargs; i++) {
        if (m->args[i]) { free(m->args[i]); m->args[i] = NULL; }
    }
}

void pp_define(const char *name, const char *val) {
    pp_ensure_macros();
    size_t nlen = (size_t)strlen(name);
    int idx = pp_find_idx(name, nlen);
    if (idx < 0) {
        if (nmacros >= MAX_MACROS) mcc_die("<pp>", 0, "too many macros");
        idx = nmacros++;
        macros[idx].name = mcc_malloc(nlen + 1);
        memcpy(macros[idx].name, name, nlen + 1);
        macros[idx].name_len = nlen;
        int h = pp_hash(name, nlen);
        macros[idx].hash_next = macro_buckets[h];
        macro_buckets[h] = idx;
        macros[idx].nargs = -1;
        macros[idx].body = NULL;
    } else {
        pp_free_macro_fields(&macros[idx]);
    }
    size_t vlen = val ? (size_t)strlen(val) : 0;
    macros[idx].body = mcc_malloc(vlen + 1);
    if (val && vlen > 0) memcpy(macros[idx].body, val, vlen);
    macros[idx].body[vlen] = '\0';
    macros[idx].nargs = -1;
    macros[idx].is_variadic = 0;
    macros[idx].active = 0;
}

void pp_undef(const char *name) {
    pp_ensure_macros();
    size_t nlen = (size_t)strlen(name);
    int h = pp_hash(name, nlen);
    int prev = -1;
    for (int i = macro_buckets[h]; i >= 0; i = macros[i].hash_next) {
        if (macros[i].name && macros[i].name_len == nlen &&
            memcmp(macros[i].name, name, nlen) == 0) {
            if (prev >= 0) macros[prev].hash_next = macros[i].hash_next;
            else macro_buckets[h] = macros[i].hash_next;
            free(macros[i].name);
            macros[i].name = NULL;
            macros[i].name_len = 0;
            pp_free_macro_fields(&macros[i]);
            macros[i].nargs = -1;
            macros[i].hash_next = -1;
            return;
        }
        prev = i;
    }
}

static int is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static int is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* -------------------------------------------------------------------------- */
/* Macro Expansion (supports ## token pasting and # stringification)          */
/* -------------------------------------------------------------------------- */
static void expand_line_ex(sbuf_t *out, const char *s, size_t len, int in_if_expr) {
    size_t i = 0;
    while (i < len) {
        if (s[i] == '"' || s[i] == '\'') {
            char q = s[i];
            sb_putc(out, s[i++]);
            while (i < len && s[i] != q) {
                if (s[i] == '\\' && i + 1 < len) sb_putc(out, s[i++]);
                sb_putc(out, s[i++]);
            }
            if (i < len) sb_putc(out, s[i++]);
            continue;
        }
        if (is_ident_start(s[i])) {
            size_t start = i;
            while (i < len && is_ident_char(s[i])) i++;
            size_t nlen = i - start;

            /* Inside #if/#elif, do NOT expand the identifier after `defined` */
            if (in_if_expr && nlen == 7 && memcmp(s + start, "defined", 7) == 0) {
                sb_append(out, s + start, nlen);
                while (i < len && (s[i] == ' ' || s[i] == '\t')) sb_putc(out, s[i++]);
                if (i < len && s[i] == '(') {
                    sb_putc(out, s[i++]);
                    while (i < len && (s[i] == ' ' || s[i] == '\t')) sb_putc(out, s[i++]);
                    while (i < len && is_ident_char(s[i])) sb_putc(out, s[i++]);
                    while (i < len && (s[i] == ' ' || s[i] == '\t')) sb_putc(out, s[i++]);
                    if (i < len && s[i] == ')') sb_putc(out, s[i++]);
                } else {
                    while (i < len && is_ident_char(s[i])) sb_putc(out, s[i++]);
                }
                continue;
            }

            int idx = pp_find_idx(s + start, nlen);
            if (idx >= 0 && !macros[idx].active) {
                if (macros[idx].nargs == -1) {
                    macros[idx].active = 1;
                    expand_line_ex(out, macros[idx].body, (size_t)strlen(macros[idx].body), in_if_expr);
                    macros[idx].active = 0;
                    continue;
                }
                /* Function-like macro */
                size_t j = i;
                while (j < len && (s[j] == ' ' || s[j] == '\t')) j++;
                if (j < len && s[j] == '(') {
                    j++;
                    char *args[MAX_MACRO_ARGS];
                    int nargs = 0;
                    int depth = 1;
                    size_t arg_start = j;
                    while (j < len && depth > 0) {
                        if (s[j] == '"' || s[j] == '\'') {
                            char q = s[j++];
                            while (j < len && s[j] != q) {
                                if (s[j] == '\\' && j + 1 < len) j++;
                                j++;
                            }
                            if (j < len) j++;
                            continue;
                        }
                        if (s[j] == '(') {
                            depth++;
                        } else if (s[j] == ')') {
                            depth--;
                            if (depth == 0) {
                                if (j > arg_start || nargs > 0) {
                                    size_t as = arg_start;
                                    size_t alen = j - as;
                                    while (alen > 0 && (s[as] == ' ' || s[as] == '\t')) { as++; alen--; }
                                    while (alen > 0 && (s[as + alen - 1] == ' ' || s[as + alen - 1] == '\t')) alen--;
                                    if (nargs < MAX_MACRO_ARGS) {
                                        args[nargs] = mcc_malloc(alen + 1);
                                        if (alen > 0) memcpy(args[nargs], s + as, alen);
                                        args[nargs][alen] = '\0';
                                        nargs++;
                                    }
                                }
                                j++;
                                break;
                            }
                        } else if (s[j] == ',' && depth == 1) {
                            size_t as = arg_start;
                            size_t alen = j - as;
                            while (alen > 0 && (s[as] == ' ' || s[as] == '\t')) { as++; alen--; }
                            while (alen > 0 && (s[as + alen - 1] == ' ' || s[as + alen - 1] == '\t')) alen--;
                            if (nargs < MAX_MACRO_ARGS) {
                                args[nargs] = mcc_malloc(alen + 1);
                                if (alen > 0) memcpy(args[nargs], s + as, alen);
                                args[nargs][alen] = '\0';
                                nargs++;
                            }
                            arg_start = j + 1;
                        }
                        j++;
                    }

                    /* Pre-expand arguments per C99 prescan rule (before setting active=1) */
                    char *exp_args[MAX_MACRO_ARGS];
                    for (int a = 0; a < nargs; a++) {
                        sbuf_t ea;
                        sb_init(&ea);
                        expand_line_ex(&ea, args[a], (size_t)strlen(args[a]), in_if_expr);
                        exp_args[a] = ea.data ? ea.data : mcc_strdup("");
                    }

                    /* Substitute parameters into body (with # and ## support) */
                    sbuf_t sub;
                    sb_init(&sub);
                    const char *b = macros[idx].body;
                    size_t blen = (size_t)strlen(b);
                    size_t bi = 0;
                    int prev_paste = 0;
                    while (bi < blen) {
                        if (b[bi] == '"' || b[bi] == '\'') {
                            char q = b[bi];
                            sb_putc(&sub, b[bi++]);
                            while (bi < blen && b[bi] != q) {
                                if (b[bi] == '\\' && bi + 1 < blen) sb_putc(&sub, b[bi++]);
                                sb_putc(&sub, b[bi++]);
                            }
                            if (bi < blen) sb_putc(&sub, b[bi++]);
                            prev_paste = 0;
                            continue;
                        }
                        /* Token pasting operator ## */
                        if (b[bi] == '#' && bi + 1 < blen && b[bi + 1] == '#') {
                            while (sub.len > 0 && (sub.data[sub.len - 1] == ' ' || sub.data[sub.len - 1] == '\t')) {
                                sub.data[--sub.len] = '\0';
                            }
                            bi += 2;
                            while (bi < blen && (b[bi] == ' ' || b[bi] == '\t')) bi++;
                            prev_paste = 1;
                            continue;
                        }
                        /* Stringification operator #param */
                        if (b[bi] == '#' && bi + 1 < blen) {
                            size_t ti = bi + 1;
                            while (ti < blen && (b[ti] == ' ' || b[ti] == '\t')) ti++;
                            if (ti < blen && is_ident_start(b[ti])) {
                                size_t ts = ti;
                                while (ti < blen && is_ident_char(b[ti])) ti++;
                                size_t tn = ti - ts;
                                int matched = -1;
                                for (int a = 0; a < macros[idx].nargs; a++) {
                                    if ((size_t)strlen(macros[idx].args[a]) == tn &&
                                        memcmp(macros[idx].args[a], b + ts, tn) == 0) {
                                        matched = a;
                                        break;
                                    }
                                }
                                if (matched >= 0 && matched < nargs) {
                                    sb_putc(&sub, '"');
                                    const char *av = args[matched];
                                    while (*av) {
                                        if (*av == '"' || *av == '\\') sb_putc(&sub, '\\');
                                        sb_putc(&sub, *av++);
                                    }
                                    sb_putc(&sub, '"');
                                    bi = ti;
                                    prev_paste = 0;
                                    continue;
                                }
                            }
                        }
                        if (is_ident_start(b[bi])) {
                            size_t bs = bi;
                            while (bi < blen && is_ident_char(b[bi])) bi++;
                            size_t bn = bi - bs;
                            size_t la = bi;
                            while (la < blen && (b[la] == ' ' || b[la] == '\t')) la++;
                            int next_paste = (la + 1 < blen && b[la] == '#' && b[la + 1] == '#');
                            int matched = -1;
                            for (int a = 0; a < macros[idx].nargs; a++) {
                                if ((size_t)strlen(macros[idx].args[a]) == bn &&
                                    memcmp(macros[idx].args[a], b + bs, bn) == 0) {
                                    matched = a;
                                    break;
                                }
                            }
                            if (matched >= 0 && matched < nargs) {
                                sb_puts(&sub, (prev_paste || next_paste) ? args[matched] : exp_args[matched]);
                            } else {
                                sb_append(&sub, b + bs, bn);
                            }
                            prev_paste = 0;
                        } else {
                            char ch = b[bi++];
                            if (ch != ' ' && ch != '\t') prev_paste = 0;
                            sb_putc(&sub, ch);
                        }
                    }

                    macros[idx].active = 1;
                    if (sub.data) expand_line_ex(out, sub.data, sub.len, in_if_expr);
                    macros[idx].active = 0;
                    sb_free(&sub);
                    for (int a = 0; a < nargs; a++) {
                        free(args[a]);
                        free(exp_args[a]);
                    }
                    i = j;
                    continue;
                }
            }
            sb_append(out, s + start, nlen);
            continue;
        }
        sb_putc(out, s[i++]);
    }
}

/* -------------------------------------------------------------------------- */
/* #if Constant Expression Evaluator                                          */
/* -------------------------------------------------------------------------- */
static const char *if_p;

static void if_skip_ws(void) {
    while (*if_p == ' ' || *if_p == '\t') if_p++;
}

static mcc_word_t if_expr(void);

static mcc_word_t if_primary(void) {
    if_skip_ws();
    if (*if_p == '(') {
        if_p++;
        mcc_word_t v = if_expr();
        if_skip_ws();
        if (*if_p == ')') if_p++;
        return v;
    }
    if (*if_p == '!') { if_p++; return !if_primary(); }
    if (*if_p == '~') { if_p++; return ~if_primary(); }
    if (*if_p == '-') { if_p++; return -if_primary(); }
    if (*if_p == '+') { if_p++; return if_primary(); }

    if (strncmp(if_p, "defined", 7) == 0 && !is_ident_char(if_p[7])) {
        if_p += 7;
        if_skip_ws();
        int paren = 0;
        if (*if_p == '(') { paren = 1; if_p++; if_skip_ws(); }
        const char *start = if_p;
        while (is_ident_char(*if_p)) if_p++;
        size_t len = (size_t)(if_p - start);
        if (paren) { if_skip_ws(); if (*if_p == ')') if_p++; }
        return pp_find_idx(start, len) >= 0 ? 1 : 0;
    }

    if (isdigit((unsigned char)*if_p)) {
        const char *end = NULL;
        mcc_word_t v = mcc_parse_int(if_p, &end);
        if_p = end;
        return v;
    }

    if (is_ident_start(*if_p)) {
        const char *start = if_p;
        while (is_ident_char(*if_p)) if_p++;
        int idx = pp_find_idx(start, (size_t)(if_p - start));
        if (idx >= 0 && macros[idx].nargs == -1) {
            return mcc_parse_int(macros[idx].body, NULL);
        }
        return 0;
    }
    return 0;
}

static mcc_word_t if_mul(void) {
    mcc_word_t v = if_primary();
    for (;;) {
        if_skip_ws();
        if (*if_p == '*') { if_p++; v *= if_primary(); }
        else if (*if_p == '/') {
            if_p++;
            mcc_word_t r = if_primary();
#ifdef __MAYN__
            v = r ? (mcc_word_t)u_sdiv((int)v, (int)r) : 0;
#else
            v = r ? v / r : 0;
#endif
        } else if (*if_p == '%') {
            if_p++;
            mcc_word_t r = if_primary();
#ifdef __MAYN__
            v = r ? (mcc_word_t)u_smod((int)v, (int)r) : 0;
#else
            v = r ? v % r : 0;
#endif
        } else break;
    }
    return v;
}

static mcc_word_t if_add(void) {
    mcc_word_t v = if_mul();
    for (;;) {
        if_skip_ws();
        if (*if_p == '+') { if_p++; v += if_mul(); }
        else if (*if_p == '-') { if_p++; v -= if_mul(); }
        else break;
    }
    return v;
}

static mcc_word_t if_shift(void) {
    mcc_word_t v = if_add();
    for (;;) {
        if_skip_ws();
        if (if_p[0] == '<' && if_p[1] == '<') { if_p += 2; v <<= if_add(); }
        else if (if_p[0] == '>' && if_p[1] == '>') { if_p += 2; v >>= if_add(); }
        else break;
    }
    return v;
}

static mcc_word_t if_rel(void) {
    mcc_word_t v = if_shift();
    for (;;) {
        if_skip_ws();
        if (if_p[0] == '<' && if_p[1] == '=') { if_p += 2; v = (v <= if_shift()); }
        else if (if_p[0] == '>' && if_p[1] == '=') { if_p += 2; v = (v >= if_shift()); }
        else if (*if_p == '<') { if_p++; v = (v < if_shift()); }
        else if (*if_p == '>') { if_p++; v = (v > if_shift()); }
        else break;
    }
    return v;
}

static mcc_word_t if_eq(void) {
    mcc_word_t v = if_rel();
    for (;;) {
        if_skip_ws();
        if (if_p[0] == '=' && if_p[1] == '=') { if_p += 2; v = (v == if_rel()); }
        else if (if_p[0] == '!' && if_p[1] == '=') { if_p += 2; v = (v != if_rel()); }
        else break;
    }
    return v;
}

static mcc_word_t if_bitand(void) {
    mcc_word_t v = if_eq();
    while ((if_skip_ws(), if_p[0] == '&' && if_p[1] != '&')) { if_p++; v &= if_eq(); }
    return v;
}

static mcc_word_t if_bitxor(void) {
    mcc_word_t v = if_bitand();
    while ((if_skip_ws(), *if_p == '^')) { if_p++; v ^= if_bitand(); }
    return v;
}

static mcc_word_t if_bitor(void) {
    mcc_word_t v = if_bitxor();
    while ((if_skip_ws(), if_p[0] == '|' && if_p[1] != '|')) { if_p++; v |= if_bitxor(); }
    return v;
}

static mcc_word_t if_land(void) {
    mcc_word_t v = if_bitor();
    while ((if_skip_ws(), if_p[0] == '&' && if_p[1] == '&')) {
        if_p += 2;
        mcc_word_t r = if_bitor();
        v = (v && r) ? 1 : 0;
    }
    return v;
}

static mcc_word_t if_lor(void) {
    mcc_word_t v = if_land();
    while ((if_skip_ws(), if_p[0] == '|' && if_p[1] == '|')) {
        if_p += 2;
        mcc_word_t r = if_land();
        v = (v || r) ? 1 : 0;
    }
    return v;
}

static mcc_word_t if_expr(void) {
    mcc_word_t c = if_lor();
    if_skip_ws();
    if (*if_p == '?') {
        if_p++;
        mcc_word_t t = if_expr();
        if_skip_ws();
        if (*if_p == ':') if_p++;
        mcc_word_t f = if_expr();
        return c ? t : f;
    }
    return c;
}

static int eval_if_cond(const char *s) {
    sbuf_t ex;
    sb_init(&ex);
    expand_line_ex(&ex, s, (size_t)strlen(s), 1);
    if_p = ex.data ? ex.data : "";
    int res = (if_expr() != 0);
    sb_free(&ex);
    return res;
}

/* -------------------------------------------------------------------------- */
/* File Processing                                                            */
/* -------------------------------------------------------------------------- */
static void pp_normalize_path(char *path) {
    int is_abs = (path[0] == '/');
    char *segs[32];
    int nsegs = 0;
    char *buf = mcc_strdup(path);
    char *p = buf;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        if (strcmp(start, ".") == 0) {
            continue;
        } else if (strcmp(start, "..") == 0) {
            if (nsegs > 0 && strcmp(segs[nsegs - 1], "..") != 0) nsegs--;
            else if (!is_abs && nsegs < 32) segs[nsegs++] = start;
        } else {
            if (nsegs < 32) segs[nsegs++] = start;
        }
    }
    int pos = 0;
    if (is_abs) path[pos++] = '/';
    for (int i = 0; i < nsegs; i++) {
        if (i > 0 && pos < 254) path[pos++] = '/';
        for (int k = 0; segs[i][k] && pos < 255; k++) path[pos++] = segs[i][k];
    }
    if (pos == 0) path[pos++] = '.';
    path[pos] = '\0';
    free(buf);
}

static int file_exists(const char *path) {
    int fd = mcc_open(path, O_RDONLY);
    if (fd < 0) return 0;
    mcc_close(fd);
    return 1;
}

static void pp_process(sbuf_t *out, const char *path, int depth) {
    if (depth > MAX_INC_DEPTH) mcc_die(path, 0, "include depth exceeded");
    char *src = mcc_read_file(path, NULL);
    if (!src) mcc_die(path, 0, "cannot open file");

    int if_active[MAX_IF_DEPTH];
    int if_done[MAX_IF_DEPTH];
    int if_top = 0;
    if_active[0] = 1;
    if_done[0] = 1;

    int line_no = 1;
    const char *p = src;
    int in_block_comment = 0;

    sb_printf(out, "# 1 \"%s\"\n", path);

    while (*p) {
        /* Read logical line (joining backslash-newline continuations) */
        sbuf_t raw;
        sb_init(&raw);
        int joined_lines = 0;
        for (;;) {
            while (*p && *p != '\n') {
                if (*p == '\r') { p++; continue; }
                sb_putc(&raw, *p++);
            }
            if (*p == '\n') p++;
            if (raw.len > 0 && raw.data[raw.len - 1] == '\\' && *p) {
                raw.data[--raw.len] = '\0';
                joined_lines++;
                continue;
            }
            break;
        }

        const char *line_start = raw.data ? raw.data : "";
        size_t len = raw.len;

        /* Strip comments into a clean line buffer */
        sbuf_t clean;
        sb_init(&clean);
        for (size_t i = 0; i < len; i++) {
            if (in_block_comment) {
                if (line_start[i] == '*' && i + 1 < len && line_start[i + 1] == '/') {
                    in_block_comment = 0;
                    i++;
                    sb_putc(&clean, ' ');
                }
                continue;
            }
            if (line_start[i] == '"' || line_start[i] == '\'') {
                char q = line_start[i];
                sb_putc(&clean, line_start[i++]);
                while (i < len && line_start[i] != q) {
                    if (line_start[i] == '\\' && i + 1 < len) sb_putc(&clean, line_start[i++]);
                    sb_putc(&clean, line_start[i++]);
                }
                if (i < len) sb_putc(&clean, line_start[i]);
                continue;
            }
            if (line_start[i] == '/' && i + 1 < len && line_start[i + 1] == '/') {
                break;
            }
            if (line_start[i] == '/' && i + 1 < len && line_start[i + 1] == '*') {
                in_block_comment = 1;
                i++;
                sb_putc(&clean, ' ');
                continue;
            }
            sb_putc(&clean, line_start[i]);
        }
        sb_free(&raw);

        const char *ls = clean.data ? clean.data : "";
        while (*ls == ' ' || *ls == '\t') ls++;

        if (*ls == '#') {
            ls++;
            while (*ls == ' ' || *ls == '\t') ls++;
            if (strncmp(ls, "ifdef", 5) == 0 && !is_ident_char(ls[5])) {
                ls += 5;
                while (*ls == ' ' || *ls == '\t') ls++;
                const char *ns = ls;
                while (is_ident_char(*ls)) ls++;
                int cond = if_active[if_top] && (pp_find_idx(ns, (size_t)(ls - ns)) >= 0);
                if (if_top + 1 >= MAX_IF_DEPTH) mcc_die(path, line_no, "#if nesting too deep");
                if_top++;
                if_active[if_top] = cond;
                if_done[if_top] = cond;
            } else if (strncmp(ls, "ifndef", 6) == 0 && !is_ident_char(ls[6])) {
                ls += 6;
                while (*ls == ' ' || *ls == '\t') ls++;
                const char *ns = ls;
                while (is_ident_char(*ls)) ls++;
                int cond = if_active[if_top] && (pp_find_idx(ns, (size_t)(ls - ns)) < 0);
                if (if_top + 1 >= MAX_IF_DEPTH) mcc_die(path, line_no, "#if nesting too deep");
                if_top++;
                if_active[if_top] = cond;
                if_done[if_top] = cond;
            } else if (strncmp(ls, "if", 2) == 0 && !is_ident_char(ls[2])) {
                ls += 2;
                int cond = if_active[if_top] && eval_if_cond(ls);
                if (if_top + 1 >= MAX_IF_DEPTH) mcc_die(path, line_no, "#if nesting too deep");
                if_top++;
                if_active[if_top] = cond;
                if_done[if_top] = cond;
            } else if (strncmp(ls, "elif", 4) == 0 && !is_ident_char(ls[4])) {
                if (if_top == 0) mcc_die(path, line_no, "unmatched #elif");
                ls += 4;
                if (if_active[if_top - 1] && !if_done[if_top] && eval_if_cond(ls)) {
                    if_active[if_top] = 1;
                    if_done[if_top] = 1;
                } else {
                    if_active[if_top] = 0;
                }
            } else if (strncmp(ls, "else", 4) == 0 && !is_ident_char(ls[4])) {
                if (if_top == 0) mcc_die(path, line_no, "unmatched #else");
                if (if_active[if_top - 1] && !if_done[if_top]) {
                    if_active[if_top] = 1;
                    if_done[if_top] = 1;
                } else {
                    if_active[if_top] = 0;
                }
            } else if (strncmp(ls, "endif", 5) == 0 && !is_ident_char(ls[5])) {
                if (if_top == 0) mcc_die(path, line_no, "unmatched #endif");
                if_top--;
            } else if (if_active[if_top]) {
                if (strncmp(ls, "define", 6) == 0 && !is_ident_char(ls[6])) {
                    ls += 6;
                    while (*ls == ' ' || *ls == '\t') ls++;
                    const char *ns = ls;
                    while (is_ident_char(*ls)) ls++;
                    size_t nlen = (size_t)(ls - ns);
                    char *name = mcc_malloc(nlen + 1);
                    if (nlen > 0) memcpy(name, ns, nlen);
                    name[nlen] = '\0';
                    if (*ls == '(') {
                        ls++;
                        char *args[MAX_MACRO_ARGS];
                        int nargs = 0;
                        while (*ls && *ls != ')') {
                            while (*ls == ' ' || *ls == '\t' || *ls == ',') ls++;
                            if (*ls == ')') break;
                            const char *as = ls;
                            while (is_ident_char(*ls)) ls++;
                            size_t alen = (size_t)(ls - as);
                            if (nargs < MAX_MACRO_ARGS && alen > 0) {
                                args[nargs] = mcc_malloc(alen + 1);
                                memcpy(args[nargs], as, alen);
                                args[nargs][alen] = '\0';
                                nargs++;
                            }
                        }
                        if (*ls == ')') ls++;
                        while (*ls == ' ' || *ls == '\t') ls++;
                        /* Trim trailing spaces from body */
                        size_t blen = (size_t)strlen(ls);
                        while (blen > 0 && (ls[blen - 1] == ' ' || ls[blen - 1] == '\t')) blen--;
                        char *body = mcc_malloc(blen + 1);
                        if (blen > 0) memcpy(body, ls, blen);
                        body[blen] = '\0';
                        pp_define(name, body);
                        free(body);
                        int idx = pp_find_idx(name, nlen);
                        macros[idx].nargs = nargs;
                        for (int a = 0; a < nargs; a++) macros[idx].args[a] = args[a];
                    } else {
                        while (*ls == ' ' || *ls == '\t') ls++;
                        size_t blen = (size_t)strlen(ls);
                        while (blen > 0 && (ls[blen - 1] == ' ' || ls[blen - 1] == '\t')) blen--;
                        char *body = mcc_malloc(blen + 1);
                        if (blen > 0) memcpy(body, ls, blen);
                        body[blen] = '\0';
                        pp_define(name, body);
                        free(body);
                    }
                    free(name);
                } else if (strncmp(ls, "undef", 5) == 0 && !is_ident_char(ls[5])) {
                    ls += 5;
                    while (*ls == ' ' || *ls == '\t') ls++;
                    const char *ns = ls;
                    while (is_ident_char(*ls)) ls++;
                    size_t nlen = (size_t)(ls - ns);
                    char *name = mcc_malloc(nlen + 1);
                    if (nlen > 0) memcpy(name, ns, nlen);
                    name[nlen] = '\0';
                    pp_undef(name);
                    free(name);
                } else if (strncmp(ls, "include", 7) == 0 && !is_ident_char(ls[7])) {
                    ls += 7;
                    while (*ls == ' ' || *ls == '\t') ls++;
                    char q = *ls;
                    if (q == '"' || q == '<') {
                        char endq = (q == '"') ? '"' : '>';
                        ls++;
                        const char *fs = ls;
                        while (*ls && *ls != endq) ls++;
                        size_t flen = (size_t)(ls - fs);
                        char *inc = mcc_malloc(flen + 1);
                        if (flen > 0) memcpy(inc, fs, flen);
                        inc[flen] = '\0';

                        char *resolved = mcc_malloc(256);
                        int found = 0;
                        if (q == '"' || inc[0] == '/') {
                            if (inc[0] == '/') {
                                mcc_fmt(resolved, 256, "%s", inc);
                            } else {
                                int slash = mcc_strrchr_idx(path, '/');
                                if (slash >= 0) {
                                    int dlen = slash + 1;
                                    if (dlen > 200) dlen = 200;
                                    memcpy(resolved, path, (size_t)dlen);
                                    resolved[dlen] = '\0';
                                    int rem = 255 - dlen;
                                    int ilen = (int)strlen(inc);
                                    if (ilen > rem) ilen = rem;
                                    memcpy(resolved + dlen, inc, (size_t)ilen);
                                    resolved[dlen + ilen] = '\0';
                                } else {
                                    mcc_fmt(resolved, 256, "%s", inc);
                                }
                            }
                            pp_normalize_path(resolved);
                            if (file_exists(resolved)) found = 1;
                        }
                        for (int k = 0; !found && k < ninc_paths; k++) {
                            mcc_fmt(resolved, 256, "%s/%s", inc_paths[k], inc);
                            pp_normalize_path(resolved);
                            if (file_exists(resolved)) found = 1;
                        }
                        if (!found) mcc_fmt(resolved, 256, "%s", inc);
                        free(inc);
                        pp_process(out, resolved, depth + 1);
                        free(resolved);
                        sb_printf(out, "# %d \"%s\"", line_no + 1 + joined_lines, path);
                    }
                } else if (strncmp(ls, "warning", 7) == 0 && !is_ident_char(ls[7])) {
                    mcc_warn_at(W_CPP, path, line_no, 1, "#warning%s", ls + 7);
                } else if (strncmp(ls, "error", 5) == 0 && !is_ident_char(ls[5])) {
                    mcc_die(path, line_no, "#error %s", ls + 5);
                }
            }
            sb_putc(out, '\n');
        } else if (if_active[if_top]) {
            if (clean.len > 0) expand_line_ex(out, clean.data, clean.len, 0);
            sb_putc(out, '\n');
        } else {
            sb_putc(out, '\n');
        }

        for (int j = 0; j < joined_lines; j++) sb_putc(out, '\n');
        sb_free(&clean);
        line_no += 1 + joined_lines;
    }

    free(src);
}

char *pp_preprocess_file(const char *path) {
    pp_define("__MAYN__", "1");
    pp_define("__MCC__", "1");
    if (mcc_target.arch == ARCH_MAYN32) {
        pp_define("__MAYN32__", "1");
    } else {
        pp_define("__MAYN64__", "1");
    }
    if (mcc_target.has_dma)    pp_define("__MAYN_DMA__", "1");
    if (mcc_target.has_hw_fpu) pp_define("__MAYN_FPU__", "1");
    if (mcc_target.has_xalus)  pp_define("__MAYN_XALUS__", "1");
    if (mcc_target.mexe_mode)  pp_define("__MAYN_MEX2__", "1");

#ifdef __MAYN__
    pp_add_include_path("/include/libc");
    pp_add_include_path("/include/maynix");
    pp_add_include_path("/etc");
#endif

    sbuf_t out;
    sb_init(&out);
    pp_process(&out, path, 0);
    return out.data ? out.data : mcc_strdup("");
}
