/* Minimal JSON parser + compact serializer + string buffer for the fPKG DB restore payload.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef MINI_JSON_H
#define MINI_JSON_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- string buffer ---------------- */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} sbuf;

static void sb_init(sbuf *b) { b->buf = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
static void sb_free(sbuf *b) { free(b->buf); b->buf = NULL; b->len = b->cap = 0; }
static void sb_reserve(sbuf *b, size_t extra) {
    if (b->oom) return;
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra + 1) cap *= 2;
    char *nb = (char *)realloc(b->buf, cap);
    if (!nb) { b->oom = 1; return; }
    b->buf = nb;
    b->cap = cap;
}
static void sb_putn(sbuf *b, const char *s, size_t n) {
    sb_reserve(b, n);
    if (b->oom) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}
static void sb_puts(sbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }
static void sb_putc(sbuf *b, char c) { sb_putn(b, &c, 1); }
static void sb_printf(sbuf *b, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) { b->oom = 1; return; }
    if ((size_t)n < sizeof(tmp)) { sb_putn(b, tmp, (size_t)n); return; }
    sb_reserve(b, (size_t)n);
    if (b->oom) return;
    va_start(ap, fmt);
    vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}
static char *sb_take(sbuf *b) {
    if (b->oom) { sb_free(b); return NULL; }
    if (!b->buf) return strdup("");
    char *r = b->buf;
    b->buf = NULL; b->len = b->cap = 0;
    return r;
}

/* ---------------- JSON DOM ---------------- */
enum { MJ_NULL = 0, MJ_BOOL, MJ_NUM, MJ_STR, MJ_ARR, MJ_OBJ };

typedef struct mj_val mj_val;
struct mj_val {
    int type;
    int boolean;
    int is_int;
    long long ival;
    double dval;
    char *str;       /* MJ_STR */
    int count;       /* MJ_ARR / MJ_OBJ */
    char **keys;     /* MJ_OBJ */
    mj_val **items;  /* MJ_ARR / MJ_OBJ values */
};

typedef struct {
    const char *p;
    int depth;
} mj_parser;

static void mj_free(mj_val *v) {
    if (!v) return;
    if (v->type == MJ_STR) free(v->str);
    if (v->type == MJ_ARR || v->type == MJ_OBJ) {
        for (int i = 0; i < v->count; i++) {
            if (v->keys) free(v->keys[i]);
            mj_free(v->items[i]);
        }
        free(v->keys);
        free(v->items);
    }
    free(v);
}

static void mj_skip_ws(mj_parser *ps) {
    while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\r' || *ps->p == '\n') ps->p++;
}

static int mj_hex4(const char *s, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

static void mj_put_utf8(sbuf *b, unsigned cp) {
    if (cp < 0x80) {
        sb_putc(b, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(b, (char)(0xC0 | (cp >> 6)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(b, (char)(0xE0 | (cp >> 12)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(b, (char)(0xF0 | (cp >> 18)));
        sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

/* Parse a JSON string starting at the opening quote. Returns malloc'd UTF-8 string. */
static char *mj_parse_string(mj_parser *ps) {
    if (*ps->p != '"') return NULL;
    ps->p++;
    sbuf b;
    sb_init(&b);
    while (*ps->p && *ps->p != '"') {
        unsigned char c = (unsigned char)*ps->p++;
        if (c == '\\') {
            char e = *ps->p++;
            switch (e) {
                case '"': sb_putc(&b, '"'); break;
                case '\\': sb_putc(&b, '\\'); break;
                case '/': sb_putc(&b, '/'); break;
                case 'b': sb_putc(&b, '\b'); break;
                case 'f': sb_putc(&b, '\f'); break;
                case 'n': sb_putc(&b, '\n'); break;
                case 'r': sb_putc(&b, '\r'); break;
                case 't': sb_putc(&b, '\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (mj_hex4(ps->p, &cp) != 0) { sb_free(&b); return NULL; }
                    ps->p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && ps->p[0] == '\\' && ps->p[1] == 'u') {
                        unsigned lo = 0;
                        if (mj_hex4(ps->p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            ps->p += 6;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                    }
                    mj_put_utf8(&b, cp);
                    break;
                }
                default: sb_free(&b); return NULL;
            }
        } else {
            sb_putc(&b, (char)c);
        }
    }
    if (*ps->p != '"') { sb_free(&b); return NULL; }
    ps->p++;
    return sb_take(&b);
}

static mj_val *mj_parse_value(mj_parser *ps);

static mj_val *mj_new(int type) {
    mj_val *v = (mj_val *)calloc(1, sizeof(mj_val));
    if (v) v->type = type;
    return v;
}

static int mj_push(mj_val *v, char *key, mj_val *child) {
    mj_val **ni = (mj_val **)realloc(v->items, (size_t)(v->count + 1) * sizeof(*ni));
    if (!ni) return -1;
    v->items = ni;
    if (v->type == MJ_OBJ) {
        char **nk = (char **)realloc(v->keys, (size_t)(v->count + 1) * sizeof(*nk));
        if (!nk) return -1;
        v->keys = nk;
        v->keys[v->count] = key;
    }
    v->items[v->count] = child;
    v->count++;
    return 0;
}

static mj_val *mj_parse_value(mj_parser *ps) {
    mj_skip_ws(ps);
    if (++ps->depth > 64) return NULL;
    char c = *ps->p;
    mj_val *v = NULL;
    if (c == '"') {
        char *s = mj_parse_string(ps);
        if (!s) { ps->depth--; return NULL; }
        v = mj_new(MJ_STR);
        if (!v) { free(s); ps->depth--; return NULL; }
        v->str = s;
    } else if (c == '{' || c == '[') {
        int is_obj = (c == '{');
        v = mj_new(is_obj ? MJ_OBJ : MJ_ARR);
        if (!v) { ps->depth--; return NULL; }
        ps->p++;
        mj_skip_ws(ps);
        char close = is_obj ? '}' : ']';
        if (*ps->p == close) { ps->p++; ps->depth--; return v; }
        for (;;) {
            char *key = NULL;
            if (is_obj) {
                mj_skip_ws(ps);
                key = mj_parse_string(ps);
                if (!key) { mj_free(v); ps->depth--; return NULL; }
                mj_skip_ws(ps);
                if (*ps->p != ':') { free(key); mj_free(v); ps->depth--; return NULL; }
                ps->p++;
            }
            mj_val *child = mj_parse_value(ps);
            if (!child) { free(key); mj_free(v); ps->depth--; return NULL; }
            if (mj_push(v, key, child) != 0) { free(key); mj_free(child); mj_free(v); ps->depth--; return NULL; }
            mj_skip_ws(ps);
            if (*ps->p == ',') { ps->p++; continue; }
            if (*ps->p == close) { ps->p++; break; }
            mj_free(v); ps->depth--; return NULL;
        }
    } else if (!strncmp(ps->p, "true", 4)) {
        v = mj_new(MJ_BOOL); if (v) v->boolean = 1;
        ps->p += 4;
    } else if (!strncmp(ps->p, "false", 5)) {
        v = mj_new(MJ_BOOL);
        ps->p += 5;
    } else if (!strncmp(ps->p, "null", 4)) {
        v = mj_new(MJ_NULL);
        ps->p += 4;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        const char *start = ps->p;
        int is_int = 1;
        if (*ps->p == '-') ps->p++;
        while (*ps->p >= '0' && *ps->p <= '9') ps->p++;
        if (*ps->p == '.') { is_int = 0; ps->p++; while (*ps->p >= '0' && *ps->p <= '9') ps->p++; }
        if (*ps->p == 'e' || *ps->p == 'E') {
            is_int = 0; ps->p++;
            if (*ps->p == '+' || *ps->p == '-') ps->p++;
            while (*ps->p >= '0' && *ps->p <= '9') ps->p++;
        }
        v = mj_new(MJ_NUM);
        if (v) {
            v->is_int = is_int;
            if (is_int) v->ival = strtoll(start, NULL, 10);
            else v->dval = strtod(start, NULL);
        }
    }
    ps->depth--;
    return v;
}

static mj_val *mj_parse(const char *text) {
    mj_parser ps;
    ps.p = text;
    ps.depth = 0;
    mj_val *v = mj_parse_value(&ps);
    if (!v) return NULL;
    mj_skip_ws(&ps);
    if (*ps.p != '\0') { mj_free(v); return NULL; }
    return v;
}

static mj_val *mj_get(const mj_val *obj, const char *key) {
    if (!obj || obj->type != MJ_OBJ) return NULL;
    for (int i = 0; i < obj->count; i++) {
        if (obj->keys[i] && strcmp(obj->keys[i], key) == 0) return obj->items[i];
    }
    return NULL;
}

static const char *mj_str(const mj_val *v) {
    return (v && v->type == MJ_STR) ? v->str : NULL;
}

static long long mj_int(const mj_val *v, long long def) {
    if (!v) return def;
    if (v->type == MJ_NUM) return v->is_int ? v->ival : (long long)v->dval;
    if (v->type == MJ_STR && v->str && *v->str) return strtoll(v->str, NULL, 0);
    return def;
}

static void mj_dump_string(sbuf *b, const char *s) {
    sb_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': sb_puts(b, "\\\""); break;
            case '\\': sb_puts(b, "\\\\"); break;
            case '\b': sb_puts(b, "\\b"); break;
            case '\f': sb_puts(b, "\\f"); break;
            case '\n': sb_puts(b, "\\n"); break;
            case '\r': sb_puts(b, "\\r"); break;
            case '\t': sb_puts(b, "\\t"); break;
            default:
                if (c < 0x20) sb_printf(b, "\\u%04x", c);
                else sb_putc(b, (char)c);
        }
    }
    sb_putc(b, '"');
}

/* Compact serializer (no spaces), preserves object key order. */
static void mj_dump(sbuf *b, const mj_val *v) {
    if (!v) { sb_puts(b, "null"); return; }
    switch (v->type) {
        case MJ_NULL: sb_puts(b, "null"); break;
        case MJ_BOOL: sb_puts(b, v->boolean ? "true" : "false"); break;
        case MJ_NUM:
            if (v->is_int) sb_printf(b, "%lld", v->ival);
            else sb_printf(b, "%.17g", v->dval);
            break;
        case MJ_STR: mj_dump_string(b, v->str); break;
        case MJ_ARR:
            sb_putc(b, '[');
            for (int i = 0; i < v->count; i++) {
                if (i) sb_putc(b, ',');
                mj_dump(b, v->items[i]);
            }
            sb_putc(b, ']');
            break;
        case MJ_OBJ:
            sb_putc(b, '{');
            for (int i = 0; i < v->count; i++) {
                if (i) sb_putc(b, ',');
                mj_dump_string(b, v->keys[i]);
                sb_putc(b, ':');
                mj_dump(b, v->items[i]);
            }
            sb_putc(b, '}');
            break;
    }
}

#endif /* MINI_JSON_H */
