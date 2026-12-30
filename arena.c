/*
 * arena.c — Arena allocator, memory wrappers, string buffer, formatter, and diagnostics
 */
#include "mcc.h"

#ifndef __MAYN__
int    g_host_argc = 0;
char **g_host_argv = NULL;
#endif

mcc_target_t mcc_target = {
    .arch = ARCH_MAYN64,
    .word_size = 1,
    .ptr_size = 1,
    .has_hw_mul = 1,
    .div_mode = DIV_SOFT,
    .div_mode_explicit = 0,
    .fpu_mode = FPU_AUTO,
    .fpu_mode_explicit = 0,
    .has_hw_fpu = 0,
    .has_dma = 0,
    .has_shram = 1,
    .wide_relocs = 0,
    .opt_level = 2,
    .mexe_mode = 0,
    .compile_only = 0
};

mcc_diag_cfg_t mcc_diag;

/* -------------------------------------------------------------------------- */
/* Memory Helpers (portable between Maynix word-heap and host byte-heap)      */
/* -------------------------------------------------------------------------- */
void *mcc_malloc(size_t size) {
    if (size == 0) size = 1;
    void *p = malloc(size);
    if (!p) mcc_die("<internal>", 0, "out of memory");
    return p;
}

void *mcc_calloc(size_t count, size_t size) {
    if (count == 0) count = 1;
    if (size == 0) size = 1;
    void *p = calloc(count, size);
    if (!p) mcc_die("<internal>", 0, "out of memory");
    return p;
}

void *mcc_realloc(void *ptr, size_t old_size, size_t new_size) {
    if (!ptr) return mcc_malloc(new_size);
    if (new_size <= old_size) return ptr;
    void *np = mcc_malloc(new_size);
    if (old_size > 0) memcpy(np, ptr, old_size);
    free(ptr);
    return np;
}

void mcc_free(void *ptr) {
    if (ptr) free(ptr);
}

char *mcc_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = (size_t)strlen(s);
    char *p = mcc_malloc(n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *mcc_read_file(const char *path, int *len_out) {
    int fd = mcc_open(path, O_RDONLY);
    if (fd < 0) return NULL;
#ifdef __MAYN__
    size_t cap = 1024;
#else
    size_t cap = 4096;
#endif
    size_t len = 0;
    char *buf = mcc_malloc(cap);
    for (;;) {
        if (len + 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            buf = mcc_realloc(buf, cap, ncap);
            cap = ncap;
        }
        int n = mcc_read(fd, buf + len, 1024);
        if (n <= 0) break;
        len += (size_t)n;
    }
    mcc_close(fd);
    buf[len] = '\0';
    if (len_out) *len_out = (int)len;
    return buf;
}

/* -------------------------------------------------------------------------- */
/* Integer Parsing & Minimal printf Formatter (%s, %d, %x, %c, %%)            */
/* -------------------------------------------------------------------------- */
mcc_word_t mcc_parse_int(const char *s, const char **end_out) {
    int neg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;

    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    } else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        base = 2;
        s += 2;
    } else if (s[0] == '0' && s[1] >= '0' && s[1] <= '7') {
        base = 8;
        s += 1;
    }

    mcc_uword_t v = 0;
    for (;;) {
        int c = *s;
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0 || d >= base) break;
        v = v * (mcc_uword_t)base + (mcc_uword_t)d;
        s++;
    }
    while (*s == 'u' || *s == 'U' || *s == 'l' || *s == 'L') s++;
    if (end_out) *end_out = s;
    return neg ? -(mcc_word_t)v : (mcc_word_t)v;
}

static void fmt_int(char *buf, int cap, int *pos, mcc_word_t val, int base, int is_unsigned) {
    char tmp[68];
    int n = 0;
    mcc_uword_t uv = (mcc_uword_t)val;
    if (!is_unsigned && val < 0) {
        if (*pos < cap - 1) buf[(*pos)++] = '-';
        uv = (mcc_uword_t)(0 - val);
    }
    if (uv == 0) {
        tmp[n++] = '0';
    } else {
        while (uv > 0 && n < 64) {
            mcc_uword_t q = 0;
            int d = 0;
            if (base == 16) {
                d = (int)(uv & 15);
                q = uv >> 4;
            } else {
#ifdef __MAYN__
                d = u_smod((int)uv, base);
                q = (mcc_uword_t)u_sdiv((int)uv, base);
#else
                d = (int)(uv % (mcc_uword_t)base);
                q = uv / (mcc_uword_t)base;
#endif
            }
            tmp[n++] = (char)((d < 10) ? ('0' + d) : ('a' + d - 10));
            uv = q;
        }
    }
    while (n > 0 && *pos < cap - 1) {
        buf[(*pos)++] = tmp[--n];
    }
}

void mcc_fmt_va(char *buf, int cap, const char *fmt, va_list ap) {
    int pos = 0;
    int i = 0;
    if (!buf || cap <= 0) return;
    while (fmt[i] && pos < cap - 1) {
        if (fmt[i] != '%') {
            buf[pos++] = fmt[i++];
            continue;
        }
        i++;
        if (!fmt[i]) break;
        if (fmt[i] == '%') {
            buf[pos++] = '%';
            i++;
        } else if (fmt[i] == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s && pos < cap - 1) buf[pos++] = *s++;
            i++;
        } else if (fmt[i] == 'c') {
            int c = va_arg(ap, int);
            buf[pos++] = (char)c;
            i++;
        } else if (fmt[i] == 'd') {
            int v = va_arg(ap, int);
            fmt_int(buf, cap, &pos, (mcc_word_t)v, 10, 0);
            i++;
        } else if (fmt[i] == 'x') {
            int v = va_arg(ap, int);
            fmt_int(buf, cap, &pos, (mcc_word_t)v, 16, 1);
            i++;
        } else {
            buf[pos++] = fmt[i++];
        }
    }
    buf[pos] = '\0';
}

void mcc_fmt(char *buf, int cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(buf, cap, fmt, ap);
    va_end(ap);
}

static void write_stderr_str(const char *s) {
    int len = (int)strlen(s);
    if (len > 0) mcc_write(STDERR_FILENO, s, len);
}

static const char *warn_flag_name(mcc_warn_kind_t k) {
    switch (k) {
        case W_UNUSED_VAR:     return "unused-variable";
        case W_UNUSED_PARAM:   return "unused-parameter";
        case W_UNUSED_FUNC:    return "unused-function";
        case W_UNINITIALIZED:  return "uninitialized";
        case W_RETURN_TYPE:    return "return-type";
        case W_IMPLICIT_DECL:  return "implicit-function-declaration";
        case W_INT_CONVERSION: return "int-conversion";
        case W_SIGN_COMPARE:   return "sign-compare";
        case W_SHADOW:         return "shadow";
        case W_UNREACHABLE:    return "unreachable-code";
        case W_SHIFT_COUNT:    return "shift-count-overflow";
        case W_DIV_ZERO:       return "div-by-zero";
        case W_PARENTHESES:    return "parentheses";
        case W_CPP:            return "cpp";
        default:               return NULL;
    }
}

static mcc_warn_kind_t lookup_warn_name(const char *name) {
    if (strcmp(name, "incompatible-pointer-types") == 0) return W_INT_CONVERSION;
    for (int k = 1; k < W_COUNT; k++) {
        const char *fn = warn_flag_name((mcc_warn_kind_t)k);
        if (fn && strcmp(name, fn) == 0) return (mcc_warn_kind_t)k;
    }
    return W_NONE;
}

static void set_warn_group(const char *name, int val, int as_err) {
    if (strcmp(name, "unused") == 0) {
        mcc_warn_kind_t grp[3];
        grp[0] = W_UNUSED_VAR;
        grp[1] = W_UNUSED_PARAM;
        grp[2] = W_UNUSED_FUNC;
        for (int i = 0; i < 3; i++) {
            if (as_err) {
                mcc_diag.warn_error[grp[i]] = val;
                if (val) mcc_diag.warn_enabled[grp[i]] = 1;
            } else {
                mcc_diag.warn_enabled[grp[i]] = val;
            }
        }
        return;
    }
    mcc_warn_kind_t k = lookup_warn_name(name);
    if (k != W_NONE) {
        if (as_err) {
            mcc_diag.warn_error[k] = val;
            if (val) mcc_diag.warn_enabled[k] = 1;
        } else {
            mcc_diag.warn_enabled[k] = val;
        }
        return;
    }
    if (!mcc_diag.inhibit_warnings) {
        mcc_warn_at(W_NONE, "<cmdline>", 0, 0, "unknown warning option '-W%s%s'",
                    as_err ? (val ? "error=" : "no-error=") : (val ? "" : "no-"), name);
    }
}

void mcc_diag_init(void) {
    memset(&mcc_diag, 0, sizeof(mcc_diag));
    mcc_diag.max_errors = 20;
    mcc_diag.warn_enabled[W_RETURN_TYPE] = 1;
    mcc_diag.warn_enabled[W_IMPLICIT_DECL] = 1;
    mcc_diag.warn_enabled[W_INT_CONVERSION] = 1;
    mcc_diag.warn_enabled[W_DIV_ZERO] = 1;
    mcc_diag.warn_enabled[W_SHIFT_COUNT] = 1;
    mcc_diag.warn_enabled[W_CPP] = 1;
}

int mcc_diag_parse_flag(const char *arg) {
    if (!arg || arg[0] != '-') return 0;
    if (strcmp(arg, "-w") == 0) {
        mcc_diag.inhibit_warnings = 1;
        return 1;
    }
    if (strncmp(arg, "-ferror-limit=", 14) == 0) {
        mcc_diag.max_errors = (int)mcc_parse_int(arg + 14, NULL);
        return 1;
    }
    if (strncmp(arg, "-fmax-errors=", 13) == 0) {
        mcc_diag.max_errors = (int)mcc_parse_int(arg + 13, NULL);
        return 1;
    }
    if (arg[1] != 'W') return 0;
    const char *w = arg + 2;
    if (strcmp(w, "all") == 0) {
        mcc_diag.warn_enabled[W_UNUSED_VAR] = 1;
        mcc_diag.warn_enabled[W_UNUSED_FUNC] = 1;
        mcc_diag.warn_enabled[W_UNINITIALIZED] = 1;
        mcc_diag.warn_enabled[W_RETURN_TYPE] = 1;
        mcc_diag.warn_enabled[W_IMPLICIT_DECL] = 1;
        mcc_diag.warn_enabled[W_INT_CONVERSION] = 1;
        mcc_diag.warn_enabled[W_UNREACHABLE] = 1;
        mcc_diag.warn_enabled[W_SHIFT_COUNT] = 1;
        mcc_diag.warn_enabled[W_DIV_ZERO] = 1;
        mcc_diag.warn_enabled[W_PARENTHESES] = 1;
        mcc_diag.warn_enabled[W_CPP] = 1;
        return 1;
    }
    if (strcmp(w, "extra") == 0) {
        mcc_diag.warn_enabled[W_UNUSED_PARAM] = 1;
        mcc_diag.warn_enabled[W_SIGN_COMPARE] = 1;
        return 1;
    }
    if (strcmp(w, "error") == 0) {
        mcc_diag.warnings_as_errors = 1;
        return 1;
    }
    if (strcmp(w, "no-error") == 0) {
        mcc_diag.warnings_as_errors = 0;
        for (int k = 0; k < W_COUNT; k++) mcc_diag.warn_error[k] = 0;
        return 1;
    }
    if (strncmp(w, "error=", 6) == 0) {
        set_warn_group(w + 6, 1, 1);
        return 1;
    }
    if (strncmp(w, "no-error=", 9) == 0) {
        set_warn_group(w + 9, 0, 1);
        return 1;
    }
    if (strncmp(w, "no-", 3) == 0) {
        set_warn_group(w + 3, 0, 0);
        return 1;
    }
    set_warn_group(w, 1, 0);
    return 1;
}

static void print_source_caret(const char *file, int line, int col) {
    if (!file || !file[0] || file[0] == '<' || line <= 0) return;
    int fd = mcc_open(file, O_RDONLY);
    if (fd < 0) return;

    char chunk[256];
    char line_buf[256];
    int line_len = 0;
    int cur_line = 1;
    int found = 0;

    for (;;) {
        int n = mcc_read(fd, chunk, 256);
        if (n <= 0) {
            if (cur_line == line) found = 1;
            break;
        }
        for (int i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\n') {
                if (cur_line == line) { found = 1; break; }
                cur_line++;
                line_len = 0;
            } else if (cur_line == line && c != '\r') {
                if (line_len < 254) line_buf[line_len++] = c;
            }
        }
        if (found || cur_line > line) break;
    }
    mcc_close(fd);
    if (!found) return;
    line_buf[line_len] = '\0';

    char lnum[32];
    char gutter[48];
    char spaces[48];
    mcc_fmt(lnum, 32, "%d", line);
    int nlen = (int)strlen(lnum);
    int pad = (nlen < 5) ? (5 - nlen) : 0;
    int gp = 0;
    for (int i = 0; i < pad; i++) gutter[gp++] = ' ';
    for (int i = 0; i < nlen; i++) gutter[gp++] = lnum[i];
    gutter[gp++] = ' ';
    gutter[gp++] = '|';
    gutter[gp++] = ' ';
    gutter[gp] = '\0';

    int sp = 0;
    for (int i = 0; i < pad + nlen; i++) spaces[sp++] = ' ';
    spaces[sp++] = ' ';
    spaces[sp++] = '|';
    spaces[sp++] = ' ';
    spaces[sp] = '\0';

    write_stderr_str(gutter);
    write_stderr_str(line_buf);
    write_stderr_str("\n");

    if (col > 0) {
        char caret[260];
        int cp = 0;
        int target = col - 1;
        if (target > line_len) target = line_len;
        for (int i = 0; i < target && cp < 256; i++) {
            caret[cp++] = (line_buf[i] == '\t') ? '\t' : ' ';
        }
        caret[cp++] = '^';
        caret[cp] = '\0';
        write_stderr_str(spaces);
        write_stderr_str(caret);
        write_stderr_str("\n");
    }
}

static void emit_diag_hdr(const char *file, int line, int col, const char *level) {
    char hdr[320];
    const char *f = file ? file : "<input>";
    if (line > 0 && col > 0) {
        mcc_fmt(hdr, 320, "%s:%d:%d: %s: ", f, line, col, level);
    } else if (line > 0) {
        mcc_fmt(hdr, 320, "%s:%d: %s: ", f, line, level);
    } else {
        mcc_fmt(hdr, 320, "%s: %s: ", f, level);
    }
    write_stderr_str(hdr);
}

static void print_diag_summary(void) {
    char buf[128];
    if (mcc_diag.warning_count == 0 && mcc_diag.error_count == 0) return;
    if (mcc_diag.warning_count > 0 && mcc_diag.error_count > 0) {
        mcc_fmt(buf, 128, "%d warning%s and %d error%s generated.\n",
                mcc_diag.warning_count, mcc_diag.warning_count == 1 ? "" : "s",
                mcc_diag.error_count, mcc_diag.error_count == 1 ? "" : "s");
    } else if (mcc_diag.error_count > 0) {
        mcc_fmt(buf, 128, "%d error%s generated.\n",
                mcc_diag.error_count, mcc_diag.error_count == 1 ? "" : "s");
    } else {
        mcc_fmt(buf, 128, "%d warning%s generated.\n",
                mcc_diag.warning_count, mcc_diag.warning_count == 1 ? "" : "s");
    }
    write_stderr_str(buf);
}

void mcc_error_at(const char *file, int line, int col, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    emit_diag_hdr(file, line, col, "error");
    write_stderr_str(msg);
    write_stderr_str("\n");
    print_source_caret(file, line, col);
    mcc_diag.error_count++;
    if (mcc_diag.max_errors > 0 && mcc_diag.error_count >= mcc_diag.max_errors) {
        write_stderr_str("mcc: fatal error: too many errors emitted, stopping now\n");
        print_diag_summary();
        mcc_exit(1);
    }
}

void mcc_warn_at(mcc_warn_kind_t kind, const char *file, int line, int col, const char *fmt, ...) {
    if (mcc_diag.inhibit_warnings) return;
    if (kind != W_NONE && !mcc_diag.warn_enabled[kind]) return;
    int as_err = 0;
    if (kind != W_NONE) {
        as_err = mcc_diag.warnings_as_errors || mcc_diag.warn_error[kind];
    }
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    emit_diag_hdr(file, line, col, as_err ? "error" : "warning");
    write_stderr_str(msg);
    const char *fname = warn_flag_name(kind);
    if (fname) {
        char tag[64];
        mcc_fmt(tag, 64, " [-W%s%s]", as_err ? "error=" : "", fname);
        write_stderr_str(tag);
    }
    write_stderr_str("\n");
    print_source_caret(file, line, col);
    if (as_err) mcc_diag.error_count++;
    else mcc_diag.warning_count++;
}

void mcc_note_at(const char *file, int line, int col, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    emit_diag_hdr(file, line, col, "note");
    write_stderr_str(msg);
    write_stderr_str("\n");
    print_source_caret(file, line, col);
}

void mcc_diag_finish(void) {
    if (mcc_diag.error_count > 0) {
        print_diag_summary();
        mcc_exit(1);
    }
}

void mcc_die(const char *file, int line, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    emit_diag_hdr(file, line, 0, "error");
    write_stderr_str(msg);
    write_stderr_str("\n");
    print_source_caret(file, line, 0);
    mcc_exit(1);
}

void mcc_warn(const char *file, int line, const char *fmt, ...) {
    if (mcc_diag.inhibit_warnings) return;
    int as_err = mcc_diag.warnings_as_errors;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    emit_diag_hdr(file, line, 0, as_err ? "error" : "warning");
    write_stderr_str(msg);
    write_stderr_str("\n");
    print_source_caret(file, line, 0);
    if (as_err) mcc_diag.error_count++;
    else mcc_diag.warning_count++;
}

/* -------------------------------------------------------------------------- */
/* Arena Allocator                                                            */
/* -------------------------------------------------------------------------- */
#ifdef __MAYN__
#define ARENA_DEFAULT_CAP 2048
#else
#define ARENA_DEFAULT_CAP 65536
#endif

void arena_init(mcc_arena_t *a) {
    a->head = NULL;
    a->cur = NULL;
}

void *arena_alloc(mcc_arena_t *a, size_t size) {
    size_t align = sizeof(mcc_uword_t);
    size = ((size + align - 1) / align) * align;
    if (size == 0) size = align;
    if (!a->cur || a->cur->used + size > a->cur->cap) {
        size_t cap = ARENA_DEFAULT_CAP;
        if (size > cap) cap = size;
        mcc_arena_chunk_t *c = mcc_malloc(sizeof(mcc_arena_chunk_t) + cap);
        c->next = NULL;
        c->used = 0;
        c->cap = cap;
        if (a->cur) {
            a->cur->next = c;
            a->cur = c;
        } else {
            a->head = c;
            a->cur = c;
        }
    }
    char *base = (char *)a->cur->data;
    void *p = base + a->cur->used;
    a->cur->used += size;
    memset(p, 0, size);
    return p;
}

char *arena_strdup(mcc_arena_t *a, const char *s) {
    if (!s) return NULL;
    size_t n = (size_t)strlen(s);
    char *p = arena_alloc(a, n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *arena_strndup(mcc_arena_t *a, const char *s, size_t n) {
    char *p = arena_alloc(a, n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

void arena_reset(mcc_arena_t *a) {
    mcc_arena_chunk_t *c = a->head;
    while (c) {
        c->used = 0;
        c = c->next;
    }
    a->cur = a->head;
}

void arena_free(mcc_arena_t *a) {
    mcc_arena_chunk_t *c = a->head;
    while (c) {
        mcc_arena_chunk_t *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
    a->cur = NULL;
}

/* -------------------------------------------------------------------------- */
/* String Buffer                                                              */
/* -------------------------------------------------------------------------- */
void sb_init(sbuf_t *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_free(sbuf_t *sb) {
    if (sb->data) free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_append(sbuf_t *sb, const char *s, size_t n) {
    if (n == 0) return;
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2 : 1024;
        while (sb->len + n + 1 > ncap) ncap *= 2;
        sb->data = mcc_realloc(sb->data, sb->cap, ncap);
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void sb_puts(sbuf_t *sb, const char *s) {
    if (!s) return;
    sb_append(sb, s, (size_t)strlen(s));
}

void sb_putc(sbuf_t *sb, char c) {
    if (sb->len + 2 <= sb->cap) {
        sb->data[sb->len++] = c;
        sb->data[sb->len] = '\0';
        return;
    }
    sb_append(sb, &c, 1);
}

void sb_printf(sbuf_t *sb, const char *fmt, ...) {
    static char buf[256];
    va_list ap;
    va_start(ap, fmt);
    mcc_fmt_va(buf, 256, fmt, ap);
    va_end(ap);
    sb_puts(sb, buf);
}
