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
    .has_hw_fpu = 0,
    .has_dma = 0,
    .has_shram = 1,
    .wide_relocs = 0,
    .opt_level = 2,
    .mexe_mode = 0,
    .compile_only = 0
};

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

void mcc_die(const char *file, int line, const char *fmt, ...) {
    static char hdr[128];
    static char msg[256];
    va_list ap;
    mcc_fmt(hdr, 128, "mcc error (%s:%d): ", file ? file : "<input>", line);
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    write_stderr_str(hdr);
    write_stderr_str(msg);
    write_stderr_str("\n");
    mcc_exit(1);
}

void mcc_warn(const char *file, int line, const char *fmt, ...) {
    static char hdr[128];
    static char msg[256];
    va_list ap;
    mcc_fmt(hdr, 128, "mcc warning (%s:%d): ", file ? file : "<input>", line);
    va_start(ap, fmt);
    mcc_fmt_va(msg, 256, fmt, ap);
    va_end(ap);
    write_stderr_str(hdr);
    write_stderr_str(msg);
    write_stderr_str("\n");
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
