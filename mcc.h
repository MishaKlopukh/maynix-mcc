/*
 * mcc.h — Core definitions for maynix/mcc (Optimizing C Compiler for MAYN32/MAYN64)
 *
 * Primary target is native MAYNIX (using Maynix's own include/libc headers).
 * When compiled on a host Unix machine, host_compat.h translates Maynix
 * syscalls and libc calls to host POSIX/C99.
 */
#ifndef MCC_H
#define MCC_H

#ifdef __MAYN__
#include <ctype.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef long          mcc_word_t;
typedef unsigned long mcc_uword_t;

static int mcc_open(const char *path, int flags) {
    return open(path, flags);
}

static int mcc_close(int fd) {
    return close(fd);
}

static int mcc_read(int fd, char *buf, int len) {
    return read(fd, buf, len);
}

static int mcc_write(int fd, const char *buf, int len) {
    return write(fd, buf, len);
}

static void mcc_exit(int code) {
    syscall(SYS_EXIT, code, 0, 0);
}

static int mcc_strchr_idx(const char *s, int ch) {
    return strchr(s, ch);
}

static int mcc_strrchr_idx(const char *s, int ch) {
    return strrchr(s, ch);
}

static int mcc_write_words(int fd, const mcc_uword_t *words, int nwords, int bits) {
    (void)bits;
    int pos = 0;
    while (pos < nwords) {
        int chunk = nwords - pos;
        if (chunk > 256) chunk = 256;
        int r = write(fd, (const char *)(words + pos), chunk);
        if (r <= 0) return -1;
        pos += r;
    }
    return 0;
}
#else
#include "host_compat.h"
#endif

/* -------------------------------------------------------------------------- */
/* Target & Hardware Capabilities                                             */
/* -------------------------------------------------------------------------- */
typedef enum {
    ARCH_MAYN32 = 32,
    ARCH_MAYN64 = 64
} mcc_arch_t;

typedef enum {
    DIV_SOFT = 0,     /* Call __rt_sdiv / __rt_smod (default for -c) */
    DIV_SYSCALL = 1,  /* Emit SYS_SDIV / SYS_SMOD trampoline (default for --mexe) */
    DIV_PORTAL = 2    /* Inline Portal 5 TILE_DIV hardware divider */
} mcc_div_mode_t;

typedef enum {
    FPU_AUTO = 0,     /* Resource-aware: probe Portal 6 TILE_FPU at runtime, fallback to soft IEEE-754 */
    FPU_PORTAL = 1,   /* Direct Portal 6 TILE_FPU hardware ops (emits MXR2 requirement) */
    FPU_SOFT = 2,     /* Pure-integer IEEE-754 binary32 software emulation */
    FPU_SYSCALL = 3   /* Kernel syscall fallback (uses soft helper trampoline when unimplemented) */
} mcc_fpu_mode_t;

typedef struct {
    mcc_arch_t arch;
    int word_size;         /* 1 word (MAYN is word-addressable) */
    int ptr_size;          /* 1 word */
    int has_hw_mul;        /* local zero-hop ALU_MUL */
    mcc_div_mode_t div_mode;
    int div_mode_explicit;
    mcc_fpu_mode_t fpu_mode;
    int fpu_mode_explicit;
    int has_hw_fpu;        /* Portal 6 TILE_FPU available */
    int has_dma;           /* Portal 4 TILE_DMA available */
    int has_shram;         /* Shared SRAM available */
    int wide_relocs;       /* RELOC_SWI64_* support (default 0 for max ld compat) */
    int opt_level;         /* 0 = -O0, 1 = -O1, 2 = -O2 */
    int mexe_mode;         /* 1 = emit _mexe_entry + syscall div trampolines */
    int compile_only;      /* 1 = -c relocatable object */
    int has_xalus;         /* XALUS available */
    char *required_modules[32];  /* Required hardware modules */
    int n_required_modules;
} mcc_target_t;

extern mcc_target_t mcc_target;

/* -------------------------------------------------------------------------- */
/* Memory & Utility Helpers (no host-only realloc/strdup/strtoll)             */
/* -------------------------------------------------------------------------- */
void  *mcc_malloc(size_t size);
void  *mcc_calloc(size_t count, size_t size);
void  *mcc_realloc(void *ptr, size_t old_size, size_t new_size);
void   mcc_free(void *ptr);
char  *mcc_strdup(const char *s);
char  *mcc_read_file(const char *path, int *len_out);
mcc_word_t mcc_parse_int(const char *s, const char **end_out);
void   mcc_fmt_va(char *buf, int cap, const char *fmt, va_list ap);
void   mcc_fmt(char *buf, int cap, const char *fmt, ...);

/* -------------------------------------------------------------------------- */
/* Diagnostics                                                                */
/* -------------------------------------------------------------------------- */
typedef enum {
    W_NONE = 0,
    W_UNUSED_VAR,
    W_UNUSED_PARAM,
    W_UNUSED_FUNC,
    W_UNINITIALIZED,
    W_RETURN_TYPE,
    W_IMPLICIT_DECL,
    W_INT_CONVERSION,
    W_SIGN_COMPARE,
    W_SHADOW,
    W_UNREACHABLE,
    W_SHIFT_COUNT,
    W_DIV_ZERO,
    W_PARENTHESES,
    W_CPP,
    W_COUNT
} mcc_warn_kind_t;

typedef struct {
    int warn_enabled[W_COUNT];
    int warn_error[W_COUNT];
    int warnings_as_errors;
    int inhibit_warnings;
    int error_count;
    int warning_count;
    int max_errors;
    const char *main_file;
} mcc_diag_cfg_t;

extern mcc_diag_cfg_t mcc_diag;

void mcc_diag_init(void);
int  mcc_diag_parse_flag(const char *arg);
void mcc_error_at(const char *file, int line, int col, const char *fmt, ...);
void mcc_warn_at(mcc_warn_kind_t kind, const char *file, int line, int col, const char *fmt, ...);
void mcc_note_at(const char *file, int line, int col, const char *fmt, ...);
void mcc_diag_finish(void);
void mcc_die(const char *file, int line, const char *fmt, ...);
void mcc_warn(const char *file, int line, const char *fmt, ...);

/* -------------------------------------------------------------------------- */
/* Arena Allocator                                                            */
/* -------------------------------------------------------------------------- */
typedef struct mcc_arena_chunk {
    struct mcc_arena_chunk *next;
    size_t used;
    size_t cap;
    mcc_uword_t data[1];
} mcc_arena_chunk_t;

typedef struct {
    mcc_arena_chunk_t *head;
    mcc_arena_chunk_t *cur;
} mcc_arena_t;

void  arena_init(mcc_arena_t *a);
void *arena_alloc(mcc_arena_t *a, size_t size);
char *arena_strdup(mcc_arena_t *a, const char *s);
char *arena_strndup(mcc_arena_t *a, const char *s, size_t n);
void  arena_reset(mcc_arena_t *a);
void  arena_free(mcc_arena_t *a);

/* -------------------------------------------------------------------------- */
/* String Buffer                                                              */
/* -------------------------------------------------------------------------- */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} sbuf_t;

void sb_init(sbuf_t *sb);
void sb_free(sbuf_t *sb);
void sb_append(sbuf_t *sb, const char *s, size_t n);
void sb_puts(sbuf_t *sb, const char *s);
void sb_putc(sbuf_t *sb, char c);
void sb_printf(sbuf_t *sb, const char *fmt, ...);

#endif /* MCC_H */
