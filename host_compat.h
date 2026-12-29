/*
 * host_compat.h — Lightweight translation layer from MAYNIX libc/syscalls
 * to host Unix (POSIX/C99). Included ONLY when compiling mcc on the host.
 */
#ifndef MCC_HOST_COMPAT_H
#define MCC_HOST_COMPAT_H

#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int64_t  mcc_word_t;
typedef uint64_t mcc_uword_t;

#ifndef STDIN_FILENO
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#define SYS_EXIT 1

typedef struct {
    int arch_bits;
    int n_cores;
    int n_divs;
    int n_fpus;
    int has_dma;
    int shram_words;
    int lram_words;
} hwinfo_t;

extern int    g_host_argc;
extern char **g_host_argv;

static inline int u_argc(void) { return g_host_argc; }
static inline char *u_argv(int i) {
    return (i >= 0 && i < g_host_argc) ? g_host_argv[i] : NULL;
}

static inline int u_sdiv(int a, int b) { return b ? (a / b) : 0; }
static inline int u_smod(int a, int b) { return b ? (a % b) : 0; }

static inline int hwinfo(hwinfo_t *info) {
    if (!info) return -1;
    info->arch_bits = 64;
    info->n_cores = 1;
    info->n_divs = 1;
    info->n_fpus = 0;
    info->has_dma = 0;
    info->shram_words = 0;
    info->lram_words = 0;
    return 0;
}

static inline int mcc_open(const char *path, int flags) {
    return open(path, flags, 0644);
}

static inline int mcc_close(int fd) {
    return close(fd);
}

static inline int mcc_read(int fd, char *buf, int len) {
    ssize_t n = read(fd, buf, (size_t)len);
    return (n < 0) ? -1 : (int)n;
}

static inline int mcc_write(int fd, const char *buf, int len) {
    ssize_t n = write(fd, buf, (size_t)len);
    return (n < 0) ? -1 : (int)n;
}

static inline void mcc_exit(int code) {
    exit(code);
}

static inline int mcc_strchr_idx(const char *s, int ch) {
    const char *p = strchr(s, ch);
    return p ? (int)(p - s) : -1;
}

static inline int mcc_strrchr_idx(const char *s, int ch) {
    const char *p = strrchr(s, ch);
    return p ? (int)(p - s) : -1;
}

/* Write an array of MAYN words as big-endian 64-bit or 32-bit cells */
static inline int mcc_write_words(int fd, const mcc_uword_t *words, int nwords, int bits) {
    uint8_t buf[256 * 8];
    int wbytes = (bits == 32) ? 4 : 8;
    int pos = 0;
    while (pos < nwords) {
        int chunk = nwords - pos;
        if (chunk > 256) chunk = 256;
        int blen = 0;
        for (int i = 0; i < chunk; i++) {
            uint64_t v = (uint64_t)words[pos + i];
            for (int b = wbytes - 1; b >= 0; b--) {
                buf[blen + b] = (uint8_t)(v & 0xFF);
                v >>= 8;
            }
            blen += wbytes;
        }
        int written = 0;
        while (written < blen) {
            ssize_t r = write(fd, buf + written, (size_t)(blen - written));
            if (r <= 0) return -1;
            written += (int)r;
        }
        pos += chunk;
    }
    return 0;
}

#endif /* MCC_HOST_COMPAT_H */
