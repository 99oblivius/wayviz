/* wayviz — common utilities shared by all modules. Header-only. */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp / strncasecmp */

#define WVZ_VERSION "1.0.0"

static inline void *xmalloc(size_t n) {
    void *p = calloc(1, n ? n : 1);
    if (!p) { fprintf(stderr, "wayviz: out of memory\n"); abort(); }
    return p;
}

static inline void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "wayviz: out of memory\n"); abort(); }
    return q;
}

static inline char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/* vprintf into a freshly allocated string; never returns NULL. */
static inline char *wvz_vasprintf(const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    char *s = xmalloc((size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return s;
}

/* printf into a freshly allocated string; never returns NULL. */
static inline char *wvz_asprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = wvz_vasprintf(fmt, ap);
    va_end(ap);
    return s;
}

/* Set *err (if non-NULL) to a formatted message. Frees any previous value. */
static inline void wvz_errf(char **err, const char *fmt, ...) {
    if (!err) return;
    va_list ap;
    va_start(ap, fmt);
    char *s = wvz_vasprintf(fmt, ap);
    va_end(ap);
    free(*err);
    *err = s;
}

/* Growable string buffer (for GLSL codegen and error accumulation). */
typedef struct {
    char *data;
    size_t len, cap;
} StrBuf;

static inline void sb_init(StrBuf *sb) {
    sb->cap = 256;
    sb->len = 0;
    sb->data = xmalloc(sb->cap);
    sb->data[0] = '\0';
}

/* Ensure room for `extra` more bytes plus the NUL terminator. */
static inline void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 > sb->cap) {
        while (sb->len + extra + 1 > sb->cap) sb->cap *= 2;
        sb->data = xrealloc(sb->data, sb->cap);
    }
}

static inline void sb_appendn(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static inline void sb_append(StrBuf *sb, const char *s) { sb_appendn(sb, s, strlen(s)); }

static inline void sb_appendf(StrBuf *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    sb_reserve(sb, (size_t)n);
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
}

/* Detach the buffer; caller owns the returned string. */
static inline char *sb_finish(StrBuf *sb) {
    char *s = sb->data;
    sb->data = NULL;
    sb->len = sb->cap = 0;
    return s;
}

static inline void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

/* Read entire file; returns malloc'd NUL-terminated buffer or NULL with *err set. */
static inline char *wvz_read_file(const char *path, char **err) {
    FILE *f = fopen(path, "rb");
    if (!f) { wvz_errf(err, "%s: cannot open file", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); wvz_errf(err, "%s: cannot stat", path); return NULL; }
    char *buf = xmalloc((size_t)n + 1);
    size_t rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

static inline float wvz_clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }
static inline float wvz_saturate(float x) { return wvz_clampf(x, 0.0f, 1.0f); }

/* NaN/Inf guard: pass finite values through, map non-finite to 0. Used to keep
 * recursive DSP/signal state from latching onto a NaN. */
static inline float wvz_nz(float x) { return isfinite(x) ? x : 0.0f; }

/* 2^24: the largest integer exactly representable as a float. Bounds integer
 * values kept in floats (signal counters, the [0,1) PRNG scale). */
#define WVZ_FLOAT_INT_MAX 16777216.0f

/* xorshift32 PRNG step (shifts 13/17/5): advances *s, returns the new state. */
static inline uint32_t wvz_xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *s = x;
}

/* Case-insensitive equality / substring test, NULL-safe (empty needle = no match). */
static inline bool wvz_iequals(const char *a, const char *b) {
    return a && b && strcasecmp(a, b) == 0;
}
static inline bool wvz_icontains(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t hn = strlen(haystack), nn = strlen(needle);
    if (nn > hn) return false;
    for (size_t i = 0; i + nn <= hn; i++)
        if (strncasecmp(haystack + i, needle, nn) == 0) return true;
    return false;
}

/* Bounded string copy that always NUL-terminates (truncates if needed). */
static inline void wvz_strlcpy(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}
