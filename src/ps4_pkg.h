/* ps4_pkg.h - minimal PS4 fPKG (CNT header at 0x00) metadata reader + param.sfo parser.
 *
 * PS4 packages start with "\x7fCNT" at offset 0 and are big-endian (unlike PS5 fPKGs,
 * which start with "\x7fFIH" and point to a CNT header).  Only plaintext header entries
 * (param.sfo, icons, pics, playgo, ...) are read; the encrypted PFS image is never touched.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef PS4_PKG_H
#define PS4_PKG_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PS4_MAX_ENTRIES 256
#define PS4_MAX_SFO 96
#define PS4_SFO_STR 768

typedef struct {
    uint32_t id, flags1, flags2, offset, size;
    char name[96];
} Ps4Entry;

typedef struct {
    FILE *f;
    uint64_t size;
    uint32_t content_type, content_flags, entry_count;
    uint64_t pkg_size;
    char content_id[64];
    Ps4Entry ent[PS4_MAX_ENTRIES];
    int nent;
    char error[160];
} Ps4Pkg;

typedef struct {
    char key[48];
    uint32_t fmt, ival;
    char sval[PS4_SFO_STR];
} SfoField;

typedef struct { SfoField f[PS4_MAX_SFO]; int n; } Sfo;

static uint32_t p4_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t p4_be64(const unsigned char *p) {
    return ((uint64_t)p4_be32(p) << 32) | p4_be32(p + 4);
}
static uint32_t p4_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int p4_read_at(Ps4Pkg *p, uint64_t off, void *out, size_t n) {
    if (off > p->size || n > p->size - off) return -1;
    if (fseeko(p->f, (int64_t)off, SEEK_SET) != 0) return -1;
    return fread(out, 1, n, p->f) == n ? 0 : -1;
}

static void ps4_pkg_close(Ps4Pkg *p) {
    if (p->f) fclose(p->f);
    p->f = NULL;
}

/* Open a PS4 fPKG, read the CNT header, entry table and entry-name table. Returns 0 ok. */
static int ps4_pkg_open(Ps4Pkg *p, const char *path) {
    memset(p, 0, sizeof(*p));
    p->f = fopen(path, "rb");
    if (!p->f) { snprintf(p->error, sizeof(p->error), "cannot open"); return -1; }
    if (fseeko(p->f, 0, SEEK_END) != 0) { snprintf(p->error, sizeof(p->error), "seek failed"); goto fail; }
    off_t sz = ftello(p->f);
    if (sz <= 0) { snprintf(p->error, sizeof(p->error), "empty file"); goto fail; }
    p->size = (uint64_t)sz;
    unsigned char h[0x440];
    if (p4_read_at(p, 0, h, sizeof(h)) != 0) { snprintf(p->error, sizeof(p->error), "header too small"); goto fail; }
    if (memcmp(h, "\x7f" "CNT", 4) != 0) { snprintf(p->error, sizeof(p->error), "no CNT magic"); goto fail; }
    p->entry_count = p4_be32(h + 0x10);
    uint32_t table_off = p4_be32(h + 0x18);
    p->content_type = p4_be32(h + 0x74);
    p->content_flags = p4_be32(h + 0x78);
    memcpy(p->content_id, h + 0x40, 36);
    p->content_id[36] = 0;
    p->pkg_size = p4_be64(h + 0x430);
    if (p->entry_count == 0 || p->entry_count > PS4_MAX_ENTRIES) { snprintf(p->error, sizeof(p->error), "unsupported entry count %u", p->entry_count); goto fail; }
    if (table_off < 0x100 || (uint64_t)table_off + (uint64_t)p->entry_count * 32 > p->size) { snprintf(p->error, sizeof(p->error), "entry table outside package"); goto fail; }
    unsigned char *tab = malloc((size_t)p->entry_count * 32);
    if (!tab) { snprintf(p->error, sizeof(p->error), "out of memory"); goto fail; }
    if (p4_read_at(p, table_off, tab, (size_t)p->entry_count * 32) != 0) { free(tab); snprintf(p->error, sizeof(p->error), "cannot read entry table"); goto fail; }
    for (uint32_t i = 0; i < p->entry_count; i++) {
        const unsigned char *e = tab + i * 32;
        Ps4Entry *pe = &p->ent[p->nent];
        pe->id = p4_be32(e);
        pe->flags1 = p4_be32(e + 8);
        pe->flags2 = p4_be32(e + 12);
        pe->offset = p4_be32(e + 16);
        pe->size = p4_be32(e + 20);
        pe->name[0] = 0;
        if ((uint64_t)pe->offset + pe->size > p->size) continue;   /* ignore bogus entries */
        p->nent++;
    }
    free(tab);
    /* entry names: NUL-terminated list, assigned in order to file entries (ids 0x1000..0x1fff) */
    const Ps4Entry *nt = NULL;
    for (int i = 0; i < p->nent; i++) if (p->ent[i].id == 0x200) { nt = &p->ent[i]; break; }
    if (nt && nt->size && nt->size <= 65536) {
        unsigned char *names = malloc(nt->size);
        if (names && p4_read_at(p, nt->offset, names, nt->size) == 0) {
            size_t pos = 0;
            if (nt->size && names[0] == 0) pos = 1;
            int next = 0;
            for (int i = 0; i < p->nent; i++) {
                Ps4Entry *e = &p->ent[i];
                if (e->id < 0x1000 || e->id >= 0x2000) continue;
                while (pos < nt->size && names[pos] == 0) pos++;
                if (pos >= nt->size) break;
                size_t start = pos;
                while (pos < nt->size && names[pos] != 0) pos++;
                size_t len = pos - start;
                if (len >= sizeof(e->name)) len = sizeof(e->name) - 1;
                memcpy(e->name, names + start, len);
                e->name[len] = 0;
                next++;
            }
            (void)next;
        }
        free(names);
    }
    return 0;
fail:
    ps4_pkg_close(p);
    return -1;
}

static const Ps4Entry *ps4_find(const Ps4Pkg *p, uint32_t id) {
    for (int i = 0; i < p->nent; i++) if (p->ent[i].id == id) return &p->ent[i];
    return NULL;
}

static int ps4_read_entry_off(Ps4Pkg *p, const Ps4Entry *e, uint32_t off, void *buf, size_t n) {
    if (off > e->size || n > e->size - off) return -1;
    return p4_read_at(p, (uint64_t)e->offset + off, buf, n);
}
static int ps4_read_entry(Ps4Pkg *p, const Ps4Entry *e, void *buf, size_t max) {
    if (e->size > max) return -1;
    return ps4_read_entry_off(p, e, 0, buf, e->size);
}

/* param.sfo (PSF): header 0x14 bytes, 16-byte entry table, key table, data table. */
static int sfo_parse(const unsigned char *buf, size_t len, Sfo *s) {
    memset(s, 0, sizeof(*s));
    if (len < 0x14 || memcmp(buf, "\0PSF", 4) != 0) return -1;
    uint32_t key_off = p4_le32(buf + 8), data_off = p4_le32(buf + 12), count = p4_le32(buf + 16);
    if (key_off >= len || data_off >= len || count > PS4_MAX_SFO) return -1;
    if ((uint64_t)0x14 + (uint64_t)count * 16 > len) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const unsigned char *e = buf + 0x14 + i * 16;
        uint32_t ko = (uint32_t)e[0] | ((uint32_t)e[1] << 8);
        uint32_t fmt = (uint32_t)e[2] | ((uint32_t)e[3] << 8);
        uint32_t plen = p4_le32(e + 4);
        uint32_t doff = p4_le32(e + 12);
        if ((uint64_t)key_off + ko >= len) continue;
        const unsigned char *kp = buf + key_off + ko;
        const unsigned char *kend = memchr(kp, 0, len - ((size_t)key_off + ko));
        if (!kend) continue;
        if ((uint64_t)data_off + doff > len || (uint64_t)data_off + doff + plen > len) continue;
        if (fmt != 0x0204 && fmt != 0x0404) continue;
        SfoField *f = &s->f[s->n];
        size_t klen = (size_t)(kend - kp);
        if (klen >= sizeof(f->key)) klen = sizeof(f->key) - 1;
        memcpy(f->key, kp, klen);
        f->key[klen] = 0;
        f->fmt = fmt;
        f->ival = 0;
        f->sval[0] = 0;
        const unsigned char *dp = buf + data_off + doff;
        if (fmt == 0x0204) {
            size_t sl = plen;
            while (sl && dp[sl - 1] == 0) sl--;
            if (sl >= sizeof(f->sval)) sl = sizeof(f->sval) - 1;
            memcpy(f->sval, dp, sl);
            f->sval[sl] = 0;
        } else if (plen >= 4) {
            f->ival = p4_le32(dp);
        }
        s->n++;
    }
    return 0;
}

static const SfoField *sfo_get(const Sfo *s, const char *key) {
    for (int i = 0; i < s->n; i++) if (!strcmp(s->f[i].key, key)) return &s->f[i];
    return NULL;
}
static const char *sfo_str(const Sfo *s, const char *key) {
    const SfoField *f = sfo_get(s, key);
    return (f && f->fmt == 0x0204) ? f->sval : NULL;
}
static long long sfo_int(const Sfo *s, const char *key, long long def) {
    const SfoField *f = sfo_get(s, key);
    return (f && f->fmt == 0x0404) ? (long long)f->ival : def;
}

#endif
