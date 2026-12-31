/* ps5-db-restore — rebuild missing PS5 / PS4 game entries in app.db / appinfo.db.
 *
 * Finds games in these forms and restores the database rows + XMB metadata for each:
 *   1. PS5 fPKG on internal SSD: /user/app/<TITLE>/app.pkg (FIH+CNT, param.json) -> internal package pattern
 *   2. PS4 fPKG on internal SSD: /user/app/<TITLE>/app.pkg (CNT at 0, param.sfo) -> PS4 internal package pattern
 *   3. PS5 fPKG on M.2:  /mnt/ext1/user/app/<TITLE>/app.pkg (FIH+CNT, param.json) -> M.2 package pattern
 *   4. PS4 fPKG on M.2:  /mnt/ext1/user/app/<TITLE>/app.pkg (CNT at 0, param.sfo) -> PS4 M.2 package pattern
 *   5. folder games:     <dir>/sce_sys/param.json + <dir>/eboot.bin (PS5)         -> folder pattern + mount.lnk
 *   6. exFAT images:     <file>.exfat (read directly, no mounting, PS5)           -> folder pattern + mount.lnk/mount_img.lnk
 *
 * Existing titles (already in tbl_contentinfo) are never touched. Backups of both databases are
 * written to /data/ps5upload/dbcopy/backup-dbr-<epoch>/ before anything is changed. Every log
 * line is mirrored to /data/ps5upload/dbcopy/dbr_last_run.log (the klog ring drops lines).
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>
#include <ps5/kernel.h>

#include "pkg_reader.h"
#include "ps4_pkg.h"
#include "mini_json.h"

extern int klog_printf(const char *fmt, ...);
/* Log to the kernel log ([DBR] tag) and mirror every line into /data/ps5upload/dbcopy/dbr_last_run.log
 * (the klog ring drops lines while kstuff diagnostics are printing). */
static FILE *g_logf = NULL;
static void dbr_logf(const char *fmt, ...) {
    char buf[1200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    klog_printf("[DBR] %s", buf);
    if (g_logf) { fputs(buf, g_logf); fflush(g_logf); }
}
#define LOG(...) dbr_logf(__VA_ARGS__)

#define APP_BASE      "/mnt/ext1/user/app"
#define USER_APP_BASE "/user/app"
#define APPMETA_BASE  "/user/appmeta"
#define SYSMETA_BASE  "/system_data/priv/appmeta"
#define APP_DB        "/system_data/priv/mms/app.db"
#define APPINFO_DB    "/system_data/priv/mms/appinfo.db"
#define BACKUP_BASE   "/data/ps5upload/dbcopy"
#define ALLOWLIST     "/data/ps5upload/ps5_db_restore_titles.txt"

#define MAX_INPUT_FILE (64ULL * 1024ULL * 1024ULL)   /* biggest single metadata file we copy */
#define MAX_PARAM_FILE (2ULL * 1024ULL * 1024ULL)

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint32_t rd32le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64le(const unsigned char *p) {
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static int mkpath(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    if (mkdir(tmp, 0777) && errno != EEXIST) return -1;
    return 0;
}

static int mkdir_parent(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash) { *slash = 0; return mkpath(tmp); }
    return 0;
}

static int copy_file(const char *src, const char *dst) {
    if (mkdir_parent(dst) != 0) return -1;
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return -1; }
    static unsigned char buf[1 << 16];
    int ok = 1;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) { if (errno == EINTR) continue; ok = 0; break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (ok) fsync(out);
    close(out); close(in);
    return ok ? 0 : -1;
}

/* Write a small text file from memory (used for mount.lnk / mount_img.lnk). */
static int write_text_file(const char *dst, const char *text) {
    if (mkdir_parent(dst) != 0) return -1;
    int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(text), off = 0;
    int ok = 1;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w <= 0) { ok = 0; break; }
        off += (size_t)w;
    }
    if (ok) fsync(fd);
    close(fd);
    return ok ? 0 : -1;
}

static char *read_whole_file(const char *path, size_t *len_out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0 || (uint64_t)sb.st_size > MAX_PARAM_FILE) { close(fd); return NULL; }
    size_t len = (size_t)sb.st_size;
    char *buf = malloc(len + 1);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r < 0) { if (errno == EINTR) continue; ok = 0; break; }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    if (!ok || off != len) { free(buf); return NULL; }
    buf[len] = 0;
    if (len_out) *len_out = len;
    return buf;
}

static int name_ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

static int ends_with_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    if (ls < lf) return 0;
    return name_ieq(s + ls - lf, suffix);
}

/* Old PS5-Storage-Restore builds mounted M.2/USB titles read-only at /user/app/<T> via nullfs.
 * Such an app.pkg is not an internal install; let the real drive scan handle it. */
static int is_nullfs_mount(const char *path) {
    struct statfs sfs;
    if (statfs(path, &sfs) != 0) return 0;
    return !strcmp(sfs.f_fstypename, "nullfs");
}

static int appmeta_item(const char *name) {
    if (strchr(name, '/')) return 0;
    if (!strcmp(name, "param.json") || !strcmp(name, "playgo-scenario.json")) return 1;
    const char *ext = strrchr(name, '.');
    return ext && (!strcmp(ext, ".png") || !strcmp(ext, ".dds") || !strcmp(ext, ".at9"));
}

static int sysmeta_item(const char *name) {
    return !strncmp(name, "trophy2/", 8) || !strncmp(name, "uds/", 4) || !strcmp(name, "param.json");
}

/* ------------------------------------------------------------------ */
/* package item extraction (fPKG)                                      */
/* ------------------------------------------------------------------ */

static int write_pkg_item(const char *dest, Package *p, const PkgItem *it) {
    if (mkdir_parent(dest) != 0) return -1;
    int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { LOG("open %s failed errno=%d\n", dest, errno); return -1; }
    unsigned char *buf = malloc(65536);
    if (!buf) { close(fd); return -1; }
    int ok = 1;
    for (uint64_t off = 0; off < it->size; ) {
        size_t n = (it->size - off > 65536) ? 65536 : (size_t)(it->size - off);
        if (!pkg_read(p, it->offset + off, buf, n)) { ok = 0; break; }
        size_t pos = 0;
        while (pos < n) {
            ssize_t w = write(fd, buf + pos, n - pos);
            if (w <= 0) { ok = 0; break; }
            pos += (size_t)w;
        }
        if (!ok) break;
        off += n;
    }
    free(buf);
    if (ok) fsync(fd);
    close(fd);
    if (!ok) { LOG("write %s failed\n", dest); unlink(dest); return -1; }
    return 0;
}

/* ------------------------------------------------------------------ */
/* minimal read-only exFAT reader (to get param.json + metadata out of */
/* .exfat game images without mounting them)                           */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE *f;
    uint64_t size;
    uint32_t bps_shift, spc_shift;
    uint64_t cluster_size;
    uint64_t fat_offset, fat_length, heap_offset;
    uint32_t cluster_count;
    uint32_t root_cluster;
} Exfat;

static int exfat_read_at(Exfat *e, uint64_t off, void *buf, size_t n) {
    if (off > e->size || n > e->size - off) return -1;
    if (fseeko(e->f, (int64_t)off, SEEK_SET) != 0) return -1;
    return fread(buf, 1, n, e->f) == n ? 0 : -1;
}

static int exfat_cluster_off(const Exfat *e, uint32_t c, uint64_t *off) {
    if (c < 2 || c - 2 >= e->cluster_count) return -1;
    *off = e->heap_offset + (uint64_t)(c - 2) * e->cluster_size;
    return *off < e->size ? 0 : -1;
}

static uint32_t exfat_next_cluster(Exfat *e, uint32_t c) {
    unsigned char b[4];
    if (exfat_cluster_off(e, c, &(uint64_t){0}) != 0) return 0xFFFFFFFFu;
    uint64_t fat_pos = (uint64_t)c * 4ULL;
    if (fat_pos + 4 > e->fat_length) return 0xFFFFFFFFu;
    if (exfat_read_at(e, e->fat_offset + fat_pos, b, 4) != 0) return 0xFFFFFFFFu;
    return rd32le(b);
}

static int exfat_open(Exfat *e, const char *path) {
    memset(e, 0, sizeof(*e));
    e->f = fopen(path, "rb");
    if (!e->f) return -1;
    fseeko(e->f, 0, SEEK_END);
    e->size = (uint64_t)ftello(e->f);
    unsigned char bs[512];
    if (e->size < 512 || exfat_read_at(e, 0, bs, sizeof(bs)) != 0) goto fail;
    if (memcmp(bs + 3, "EXFAT   ", 8) != 0) goto fail;
    e->bps_shift = bs[108];
    e->spc_shift = bs[109];
    if (e->bps_shift < 9 || e->bps_shift > 12) goto fail;
    if (e->bps_shift + e->spc_shift > 25) goto fail;             /* cluster <= 32 MiB */
    e->cluster_size = 1ULL << (e->bps_shift + e->spc_shift);
    uint32_t fat_off_sec = rd32le(bs + 80), fat_len_sec = rd32le(bs + 84);
    uint32_t heap_off_sec = rd32le(bs + 88), cluster_count = rd32le(bs + 92);
    uint32_t root = rd32le(bs + 96);
    if (!fat_off_sec || !fat_len_sec || !heap_off_sec || !cluster_count || root < 2) goto fail;
    if (root >= cluster_count + 2) goto fail;
    e->fat_offset = (uint64_t)fat_off_sec << e->bps_shift;
    e->fat_length = (uint64_t)fat_len_sec << e->bps_shift;
    e->heap_offset = (uint64_t)heap_off_sec << e->bps_shift;
    e->cluster_count = cluster_count;
    e->root_cluster = root;
    if (e->heap_offset >= e->size) goto fail;
    return 0;
fail:
    fclose(e->f); e->f = NULL;
    return -1;
}

static void exfat_close(Exfat *e) {
    if (e->f) fclose(e->f);
    e->f = NULL;
}

/* callback: name is ASCII (non-ASCII chars become '?'); return >0 to stop, <0 for error */
typedef int (*exfat_entry_cb)(void *ctx, const char *name, int is_dir,
                              uint32_t first_cluster, uint64_t size, uint8_t stream_flags);

static int exfat_iter_dir(Exfat *e, uint32_t start_cluster, exfat_entry_cb cb, void *ctx) {
    if (e->cluster_size > (16ULL << 20)) return -1;
    unsigned char *cl = malloc((size_t)e->cluster_size);
    if (!cl) return -1;
    uint32_t cluster = start_cluster;
    uint32_t guard = 0;
    int rc = 0;
    int in_set = 0, have_stream = 0;
    unsigned sec_remaining = 0, attrs = 0, fc = 0, name_len = 0, name_pos = 0;
    uint64_t dsize = 0;
    uint8_t sflags = 0;
    char name[260];

    while (cluster >= 2 && cluster < e->cluster_count + 2 && guard++ < 2000000u) {
        uint64_t off;
        if (exfat_cluster_off(e, cluster, &off) != 0 || exfat_read_at(e, off, cl, (size_t)e->cluster_size) != 0) { rc = -1; break; }
        int stop = 0;
        for (uint64_t o = 0; o + 32 <= e->cluster_size; o += 32) {
            unsigned char *en = cl + o;
            if (en[0] == 0x00) { stop = 1; break; }
            if (!in_set) {
                if (en[0] != 0x85) continue;
                in_set = 1;
                sec_remaining = en[1];
                attrs = (unsigned)en[4] | ((unsigned)en[5] << 8);
                have_stream = 0; fc = 0; dsize = 0; sflags = 0;
                name_len = 0; name_pos = 0; name[0] = 0;
                if (sec_remaining == 0) in_set = 0;
                continue;
            }
            if (sec_remaining == 0) { in_set = 0; continue; }
            sec_remaining--;
            if (en[0] == 0xC0) {
                sflags = en[1];
                name_len = en[3];
                fc = rd32le(en + 20);
                dsize = rd64le(en + 24);
                have_stream = 1;
                if (name_len > 255) name_len = 255;
            } else if (en[0] == 0xC1) {
                for (int i = 0; i < 15; i++) {
                    unsigned ch = (unsigned)en[2 + i * 2] | ((unsigned)en[3 + i * 2] << 8);
                    if (name_pos + 1 < sizeof(name) && name_pos < name_len) {
                        if (ch == 0xFFFF) break;
                        name[name_pos++] = (ch < 0x80) ? (char)ch : '?';
                    }
                }
                name[name_pos] = 0;
            }
            if (sec_remaining == 0 || en[0] == 0x00) {
                if (in_set && have_stream && name_len > 0 && name[0]) {
                    int is_dir = (attrs & 0x10) != 0;
                    int r = cb(ctx, name, is_dir, fc, dsize, sflags);
                    if (r < 0) { rc = -1; stop = 1; }
                    else if (r > 0) { stop = 1; }
                }
                in_set = 0;
                if (stop) break;
            }
        }
        if (stop) break;
        cluster = exfat_next_cluster(e, cluster);
    }
    free(cl);
    return rc;
}

typedef int (*exfat_data_cb)(void *ctx, const void *buf, size_t n);

static int exfat_read_file(Exfat *e, uint32_t first_cluster, uint64_t size, uint8_t sflags,
                           exfat_data_cb cb, void *ctx) {
    if (size == 0) return 0;
    if (size > (1ULL << 62) || e->cluster_size > (16ULL << 20)) return -1;
    unsigned char *buf = malloc((size_t)e->cluster_size);
    if (!buf) return -1;
    int rc = 0;
    uint64_t remaining = size;
    uint32_t cluster = first_cluster, guard = 0;
    int nofat = (sflags & 0x02) != 0;
    while (remaining > 0 && guard++ < 4000000u) {
        uint64_t off;
        if (exfat_cluster_off(e, cluster, &off) != 0) { rc = -1; break; }
        size_t chunk = remaining > e->cluster_size ? (size_t)e->cluster_size : (size_t)remaining;
        if (exfat_read_at(e, off, buf, chunk) != 0) { rc = -1; break; }
        if (cb(ctx, buf, chunk) != 0) { rc = -1; break; }
        remaining -= chunk;
        if (remaining == 0) break;
        if (nofat) cluster++;
        else { cluster = exfat_next_cluster(e, cluster); if (cluster >= 0xFFFFFFF8u) { rc = -1; break; } }
    }
    free(buf);
    return rc;
}

typedef struct { int fd; } FdSink;
static int fd_sink_cb(void *ctx, const void *buf, size_t n) {
    int fd = ((FdSink *)ctx)->fd;
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int exfat_extract_file(Exfat *e, uint32_t fc, uint64_t size, uint8_t sflags, const char *dest) {
    if (size > MAX_INPUT_FILE) return -1;
    if (mkdir_parent(dest) != 0) return -1;
    int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    FdSink sink = { fd };
    int rc = exfat_read_file(e, fc, size, sflags, fd_sink_cb, &sink);
    if (rc == 0) fsync(fd);
    close(fd);
    if (rc != 0) unlink(dest);
    return rc;
}

typedef struct { unsigned char *buf; size_t len, cap; int oom; } MemSink;
static int mem_sink_cb(void *ctx, const void *buf, size_t n) {
    MemSink *m = (MemSink *)ctx;
    if (m->oom || m->len + n + 1 > MAX_PARAM_FILE) { m->oom = 1; return -1; }
    if (m->len + n + 1 > m->cap) {
        size_t cap = m->cap ? m->cap : 65536;
        while (cap < m->len + n + 1) cap *= 2;
        unsigned char *nb = realloc(m->buf, cap);
        if (!nb) { m->oom = 1; return -1; }
        m->buf = nb; m->cap = cap;
    }
    memcpy(m->buf + m->len, buf, n);
    m->len += n;
    return 0;
}

/* ------------------------------------------------------------------ */
/* sqlite helpers                                                      */
/* ------------------------------------------------------------------ */

static int db_exec_owned(sqlite3 *db, char *sql) {
    if (!sql) { LOG("out of memory building SQL\n"); return -1; }
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        LOG("SQL error: %s\n", err ? err : "?");
        sqlite3_free(err);
        sqlite3_free(sql);
        return -1;
    }
    sqlite3_free(sql);
    return 0;
}

static int db_exec(sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) { LOG("SQL exec failed: %s (%.100s)\n", err ? err : "?", sql); sqlite3_free(err); return -1; }
    return 0;
}

static int db_scalar(sqlite3 *db, const char *sql, long long *out) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        LOG("query failed: %s (%.120s)\n", sqlite3_errmsg(db), sql);
        return -1;
    }
    int rc = sqlite3_step(st);
    int ret = -1;
    if (rc == SQLITE_ROW) { *out = sqlite3_column_int64(st, 0); ret = 0; }
    else LOG("query step failed: %s (%.120s)\n", sqlite3_errmsg(db), sql);
    sqlite3_finalize(st);
    return ret;
}

static int table_has_column(sqlite3 *db, const char *schema, const char *table, const char *col) {
    return sqlite3_table_column_metadata(db, schema, table, col, NULL, NULL, NULL, NULL, NULL) == SQLITE_OK;
}

/* Official PS5 system software versions from 13.60 through 14.42. The CRT linked into the
 * payload has the matching kernel offsets for each of these; keep this list in sync with the
 * CRT's __kernel_init switch. */
static int firmware_supported(uint32_t fw) {
    switch (fw & 0xffff0000u) {
    case 0x13600000u: /* 13.60 */
    case 0x14000000u: /* 14.00 */
    case 0x14100000u: /* 14.10 */
    case 0x14200000u: /* 14.20 */
    case 0x14220000u: /* 14.22 */
    case 0x14230000u: /* 14.23 */
    case 0x14400000u: /* 14.40 */
    case 0x14420000u: /* 14.42 */
        return 1;
    default:
        return 0;
    }
}

static int db_integrity(sqlite3 *db, const char *pragma, char out[64]) {
    sqlite3_stmt *st = NULL;
    snprintf(out, 64, "(no result)");
    if (sqlite3_prepare_v2(db, pragma, -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        snprintf(out, 64, "%s", t ? t : "?");
    }
    int ok = !strcmp(out, "ok") && sqlite3_step(st) == SQLITE_DONE;
    return sqlite3_finalize(st) == SQLITE_OK && ok ? 0 : -1;
}

static int title_in_db(sqlite3 *db, const char *tid) {
    char *sql = sqlite3_mprintf("SELECT count(*) FROM tbl_contentinfo WHERE titleId=%Q", tid);
    long long n = 0;
    int ok = sql ? db_scalar(db, sql, &n) : -1;
    sqlite3_free(sql);
    if (ok != 0 || !n) return ok == 0 ? 0 : -1;
    sql = sqlite3_mprintf("SELECT count(*) FROM info.tbl_appinfo WHERE titleId=%Q", tid);
    ok = sql ? db_scalar(db, sql, &n) : -1;
    sqlite3_free(sql);
    if (ok != 0 || !n) {
        LOG("%s: existing entry has missing or unreadable appinfo; manual review required\n", tid);
        return -1;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* schema discovery                                                    */
/* ------------------------------------------------------------------ */

#define MAX_USERS 16   /* one tbl_iconinfo_/tbl_concepticoninfo_ pair exists per local user */

typedef struct {
    char icon_tbl[MAX_USERS][96];
    char cicon_tbl[MAX_USERS][96];
    unsigned uid[MAX_USERS];   /* table suffix (decimal) = local user id */
    int n_users;
    char group_tbl[96];
} Schema;

static int collect_tables(sqlite3 *db, const char *like, char out[][96], int max) {
    char *sql = sqlite3_mprintf("SELECT name FROM sqlite_master WHERE type='table' AND name LIKE %Q ORDER BY name", like);
    if (!sql) return -1;
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_free(sql); return -1; }
    while (sqlite3_step(st) == SQLITE_ROW && n < max) {
        const char *name = (const char *)sqlite3_column_text(st, 0);
        if (name) snprintf(out[n], 96, "%s", name), n++;
    }
    sqlite3_finalize(st);
    sqlite3_free(sql);
    return n;
}

static int discover_schema(sqlite3 *db, Schema *s) {
    memset(s, 0, sizeof(*s));
    /* collect one more than supported, so a longer list is refused and not cut */
    char names[MAX_USERS + 1][96];
    int n = collect_tables(db, "tbl_iconinfo_%", names, MAX_USERS + 1);
    if (n < 1 || n > MAX_USERS) { LOG("expected 1..%d tbl_iconinfo_* tables, found %d\n", MAX_USERS, n); return -1; }
    for (int i = 0; i < n; i++) {
        const char *suffix = names[i] + strlen("tbl_iconinfo_");
        char *end = NULL;
        errno = 0;
        unsigned long long uid = strtoull(suffix, &end, 10);
        if (*suffix < '0' || *suffix > '9' || *end || errno || uid > 0xffffffffULL) {
            LOG("unexpected user table name %s\n", names[i]);
            return -1;
        }
        s->uid[i] = (unsigned)uid;
        snprintf(s->icon_tbl[i], sizeof(s->icon_tbl[i]), "%s", names[i]);
        snprintf(s->cicon_tbl[i], sizeof(s->cicon_tbl[i]), "tbl_concepticoninfo_%s", suffix);
        char *sql = sqlite3_mprintf("SELECT count(*) FROM sqlite_master WHERE type='table' AND name=%Q", s->cicon_tbl[i]);
        long long c = 0;
        int q = sql ? db_scalar(db, sql, &c) : -1;
        sqlite3_free(sql);
        if (q != 0 || c != 1) { LOG("missing table %s\n", s->cicon_tbl[i]); return -1; }
    }
    long long n_concept = 0;
    if (db_scalar(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name LIKE 'tbl_concepticoninfo_%'", &n_concept) != 0) return -1;
    if (n_concept != n) { LOG("found %d tbl_iconinfo_* but %lld tbl_concepticoninfo_* tables\n", n, n_concept); return -1; }
    s->n_users = n;
    char groups[MAX_USERS + 1][96];
    int ng = collect_tables(db, "tbl_group_%", groups, MAX_USERS + 1);
    if (ng <= 0 || ng > MAX_USERS) { LOG("expected 1..%d tbl_group_* tables, found %d\n", MAX_USERS, ng); return -1; }
    for (int i = 0; i < ng; i++) {
        char *sql = sqlite3_mprintf("SELECT count(*) FROM \"%s\" WHERE groupName='MyHome'", groups[i]);
        long long c = -1;
        if (sql && db_scalar(db, sql, &c) == 0 && c > 0) snprintf(s->group_tbl, sizeof(s->group_tbl), "%s", groups[i]);
        sqlite3_free(sql);
        if (s->group_tbl[0]) break;
    }
    if (!s->group_tbl[0]) snprintf(s->group_tbl, sizeof(s->group_tbl), "%s", groups[0]);
    static const char *const appinfo_cols[] = {"titleId", "metaDataId", "key", "val"};
    for (unsigned i = 0; i < sizeof(appinfo_cols) / sizeof(appinfo_cols[0]); i++) {
        if (!table_has_column(db, "info", "tbl_appinfo", appinfo_cols[i])) {
            LOG("database layout missing info.tbl_appinfo.%s\n", appinfo_cols[i]);
            return -1;
        }
    }
    static const char *const concept_cols[] = {"local_concept_id", "metadata_id", "key", "val"};
    for (unsigned i = 0; i < sizeof(concept_cols) / sizeof(concept_cols[0]); i++) {
        if (!table_has_column(db, "info", "tbl_conceptinfo", concept_cols[i])) {
            LOG("database layout missing info.tbl_conceptinfo.%s\n", concept_cols[i]);
            return -1;
        }
    }
    for (int i = 0; i < s->n_users; i++) LOG("schema: user %08x icon=%s\n", s->uid[i], s->icon_tbl[i]);
    LOG("schema: users=%d group=%s\n", s->n_users, s->group_tbl);
    return 0;
}

/* ------------------------------------------------------------------ */
/* title context + JSON blobs                                          */
/* ------------------------------------------------------------------ */

static const char *const LANG[31] = {
    "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR",
    "zh-Hant", "zh-Hans", "fi-FI", "sv-SE", "da-DK", "no-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR",
    "es-419", "ar-AE", "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID", "uk-UA"
};

typedef struct {
    char tid[16];
    int folder;                 /* 0 = fPKG package (internal or M.2), 1 = folder / exFAT image */
    int image;                  /* folder==1: 1 = backed by .exfat image */
    int internal;               /* folder==0: 1 = internal SSD package (/user/app), 0 = M.2 (/mnt/ext1/user/app) */
    int ps4;                    /* 1 = PS4 fPKG (CNT at 0x00, param.sfo) */
    int has_changeinfo;         /* PS4: package ships changeinfo/changeinfo.xml */
    long long pt_param, rp_key; /* PS4 param.sfo PT_PARAM / REMOTE_PLAY_KEY_ASSIGN */
    char app_ver[32], version[32], category[16], format[16];
    char svc[7][64];            /* PS4 param.sfo SERVICE_ID_ADDCONT_ADD_1..7 */
    char source[512];           /* folder path or image path */
    unsigned long long size;    /* app.pkg size, or summed game size */
    char title[256];
    char content_id[160];
    char content_ver[64];
    char local_concept_id[40];
    char dl[64], hub[80];
    char metadata_path[128], org_path[128];
    char icon0[192], pic0[192];
    long long concept_id, attr, attr2, attr3, attr4, dds, parental, cat_type, badge, sysver;
    char pubtool[32], sdk[48];
    char age_json[1024];
    char game_intent[512];
    char *title_by_idx[31];
    long long size_other;
    long long now;
    char nows[32], mtime_s[32];
    long long icon_ts, pic_ts;
    long long new_access, new_sync, concept_sync;
    int n_users;
    unsigned uid[MAX_USERS];
    long long icon_idx[MAX_USERS];
    long long group_idx;
} TitleCtx;

static void fmt_time(long long t, char out[32]) {
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    snprintf(out, 32, "%04d-%02d-%02d %02d:%02d:%02d.000",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static const char *title_name_for_lang(const mj_val *lp, const char *lang, const char *def) {
    const char *langs[3] = { lang, def, "en-US" };
    for (int i = 0; i < 3; i++) {
        if (!langs[i] || !*langs[i]) continue;
        const mj_val *e = mj_get(lp, langs[i]);
        const char *n = e ? mj_str(mj_get(e, "titleName")) : NULL;
        if (n && *n) return n;
    }
    return NULL;
}

static char *json_dump_alloc(const mj_val *v) {
    sbuf b;
    sb_init(&b);
    mj_dump(&b, v);
    return sb_take(&b);
}

/* Fill everything that comes from param.json into the context. Returns 0 ok, 1 skip, -1 error. */
static int fill_ctx_from_param(TitleCtx *t, const char *ptext, mj_val **root_out) {
    mj_val *root = mj_parse(ptext);
    if (!root) { LOG("%s: param.json is not valid JSON\n", t->tid); return 1; }
    *root_out = root;
    const char *s_title_id = mj_str(mj_get(root, "titleId"));
    const char *s_content_id = mj_str(mj_get(root, "contentId"));
    const char *s_content_ver = mj_str(mj_get(root, "contentVersion"));
    if (!s_title_id || strcmp(s_title_id, t->tid) != 0 || !s_content_id || !*s_content_id || !s_content_ver) {
        LOG("%s: param.json titleId/contentId mismatch - skipped\n", t->tid);
        mj_free(root); *root_out = NULL;
        return 1;
    }
    snprintf(t->content_id, sizeof(t->content_id), "%s", s_content_id);
    snprintf(t->content_ver, sizeof(t->content_ver), "%s", s_content_ver);
    t->concept_id = mj_int(mj_get(root, "conceptId"), 0);
    if (t->concept_id <= 0) { LOG("%s: no usable conceptId - skipped\n", t->tid); mj_free(root); *root_out = NULL; return 1; }
    t->attr = mj_int(mj_get(root, "attribute"), 0);
    t->attr2 = mj_int(mj_get(root, "attribute2"), 0);
    t->attr3 = mj_int(mj_get(root, "attribute3"), 0) << 16;
    t->attr4 = mj_int(mj_get(root, "attribute4"), 0) << 16;
    t->dds = mj_int(mj_get(root, "downloadDataSize"), 0);
    t->cat_type = mj_int(mj_get(root, "applicationCategoryType"), 0);
    t->badge = mj_int(mj_get(root, "contentBadgeType"), 1);

    const mj_val *age = mj_get(root, "ageLevel");
    if (age && age->type == MJ_OBJ) {
        t->parental = mj_int(mj_get(age, "default"), 0);
        char *j = json_dump_alloc(age);
        snprintf(t->age_json, sizeof(t->age_json), "%s", j ? j : "{\"default\":0}");
        free(j);
    } else {
        t->parental = 0;
        snprintf(t->age_json, sizeof(t->age_json), "{\"default\":0}");
    }
    const mj_val *gi = mj_get(root, "gameIntent");
    if (gi && gi->type == MJ_OBJ) {
        char *j = json_dump_alloc(gi);
        snprintf(t->game_intent, sizeof(t->game_intent), "%s", j ? j : "{}");
        free(j);
    } else snprintf(t->game_intent, sizeof(t->game_intent), "{}");
    const mj_val *pt = mj_get(root, "pubtools");
    const char *tv = pt ? mj_str(mj_get(pt, "toolVersion")) : NULL;
    snprintf(t->pubtool, sizeof(t->pubtool), "%s", (tv && *tv) ? tv : "0.00");
    const char *sdk = mj_str(mj_get(root, "sdkVersion"));
    snprintf(t->sdk, sizeof(t->sdk), "%s", (sdk && *sdk) ? sdk : "0x0000000000000000");
    const char *req = mj_str(mj_get(root, "requiredSystemSoftwareVersion"));
    t->sysver = (long long)strtoull((req && *req) ? req : "0x0", NULL, 16);

    const mj_val *lp = mj_get(root, "localizedParameters");
    const char *def = lp ? mj_str(mj_get(lp, "defaultLanguage")) : NULL;
    if (!def || !*def) def = "en-US";
    const char *tn = lp ? title_name_for_lang(lp, def, def) : NULL;
    snprintf(t->title, sizeof(t->title), "%s", (tn && *tn) ? tn : t->tid);
    for (int i = 0; i < 31; i++) {
        if (i == 10 || i == 11) continue;
        const char *n = lp ? title_name_for_lang(lp, LANG[i], def) : NULL;
        t->title_by_idx[i] = strdup((n && *n) ? n : t->title);
    }

    snprintf(t->local_concept_id, sizeof(t->local_concept_id), "cid:scp:%016llx", (unsigned long long)t->concept_id);
    snprintf(t->dl, sizeof(t->dl), "psgm:play?id=%s", t->tid);
    snprintf(t->hub, sizeof(t->hub), "pshome:gamehub?titleId=%s", t->tid);
    if (t->folder) {
        snprintf(t->metadata_path, sizeof(t->metadata_path), "%s/%s/sce_sys", USER_APP_BASE, t->tid);
        snprintf(t->org_path, sizeof(t->org_path), "%s/%s", USER_APP_BASE, t->tid);
    } else {
        snprintf(t->metadata_path, sizeof(t->metadata_path), "%s/%s", APPMETA_BASE, t->tid);
        if (t->internal)
            snprintf(t->org_path, sizeof(t->org_path), "%s/%s", USER_APP_BASE, t->tid);
        else
            snprintf(t->org_path, sizeof(t->org_path), "%s/%s", APP_BASE, t->tid);
    }
    t->now = (long long)time(NULL);
    fmt_time(t->now, t->nows);
    fmt_time(t->now + 2, t->mtime_s);
    t->icon_ts = t->now;
    t->pic_ts = t->now + 1;
    snprintf(t->icon0, sizeof(t->icon0), "%s/icon0.png?ts=%lld", t->metadata_path, t->icon_ts);
    snprintf(t->pic0, sizeof(t->pic0), "%s/pic0.dds?ts=%lld", t->metadata_path, t->pic_ts);
    return 0;
}

/* Fill a PS4 package context from param.sfo (CATEGORY must be "gd", a base game). */
static int fill_ctx_from_sfo(TitleCtx *t, const Sfo *sfo) {
    const char *v;
    const char *tid = sfo_str(sfo, "TITLE_ID");
    if (!tid || strcmp(tid, t->tid) != 0) {
        LOG("%s: param.sfo TITLE_ID mismatch - skipped\n", t->tid);
        return 1;
    }
    const char *cid = sfo_str(sfo, "CONTENT_ID");
    if (!cid || !*cid || strlen(cid) >= sizeof(t->content_id)) {
        LOG("%s: param.sfo has no usable CONTENT_ID - skipped\n", t->tid);
        return 1;
    }
    const char *cat = sfo_str(sfo, "CATEGORY");
    if (!cat || strcmp(cat, "gd") != 0) {
        LOG("%s: skip PS4 package with CATEGORY '%s' (not a base game)\n", t->tid, cat ? cat : "?");
        return 1;
    }
    t->ps4 = 1;
    snprintf(t->content_id, sizeof(t->content_id), "%s", cid);
    snprintf(t->category, sizeof(t->category), "%s", cat);
    v = sfo_str(sfo, "TITLE");
    snprintf(t->title, sizeof(t->title), "%s", (v && *v) ? v : t->tid);
    v = sfo_str(sfo, "APP_VER");
    snprintf(t->app_ver, sizeof(t->app_ver), "%s", (v && *v) ? v : "01.00");
    v = sfo_str(sfo, "VERSION");
    snprintf(t->version, sizeof(t->version), "%s", (v && *v) ? v : t->app_ver);
    v = sfo_str(sfo, "FORMAT");
    snprintf(t->format, sizeof(t->format), "%s", (v && *v) ? v : "obs");
    t->attr = sfo_int(sfo, "ATTRIBUTE", 0);
    t->attr2 = sfo_int(sfo, "ATTRIBUTE2", 0);
    t->parental = sfo_int(sfo, "PARENTAL_LEVEL", 0);
    t->pt_param = sfo_int(sfo, "PT_PARAM", 0);
    t->dds = sfo_int(sfo, "DOWNLOAD_DATA_SIZE", 0);
    t->sysver = sfo_int(sfo, "SYSTEM_VER", 0);
    t->rp_key = sfo_int(sfo, "REMOTE_PLAY_KEY_ASSIGN", 0);
    for (int i = 0; i < 7; i++) {
        char key[32];
        snprintf(key, sizeof(key), "SERVICE_ID_ADDCONT_ADD_%d", i + 1);
        v = sfo_str(sfo, key);
        snprintf(t->svc[i], sizeof(t->svc[i]), "%s", v ? v : "");
    }
    /* localized titles: only the TITLE_xx keys actually present in param.sfo */
    for (int i = 0; i < 31; i++) {
        char key[16];
        snprintf(key, sizeof(key), "TITLE_%02d", i);
        v = sfo_str(sfo, key);
        if (v && *v) t->title_by_idx[i] = strdup(v);
    }
    snprintf(t->dl, sizeof(t->dl), "psgm:play?id=%s", t->tid);
    snprintf(t->hub, sizeof(t->hub), "pshome:gamehub?titleId=%s", t->tid);
    snprintf(t->metadata_path, sizeof(t->metadata_path), "%s/%s", APPMETA_BASE, t->tid);
    if (t->internal)
        snprintf(t->org_path, sizeof(t->org_path), "%s/%s", USER_APP_BASE, t->tid);
    else
        snprintf(t->org_path, sizeof(t->org_path), "%s/%s", APP_BASE, t->tid);
    t->now = (long long)time(NULL);
    fmt_time(t->now, t->nows);
    fmt_time(t->now + 2, t->mtime_s);
    t->icon_ts = t->now;
    t->pic_ts = t->now + 1;
    snprintf(t->icon0, sizeof(t->icon0), "%s/icon0.png?ts=%lld", t->metadata_path, t->icon_ts);
    snprintf(t->pic0, sizeof(t->pic0), "%s/pic0.dds?ts=%lld", t->metadata_path, t->pic_ts);
    return 0;
}

static void free_ctx_titles(TitleCtx *t) {
    for (int i = 0; i < 31; i++) { free(t->title_by_idx[i]); t->title_by_idx[i] = NULL; }
}

/* ------------------------------------------------------------------ */
/* key/value sets + JSON blob builders                                 */
/* ------------------------------------------------------------------ */

#define MAXKV 160
typedef struct { char key[40]; int is_str; long long i; char *s; } KV;
typedef struct { KV v[MAXKV]; int n; } KVS;

static void kv_i(KVS *k, const char *key, long long val) {
    if (k->n >= MAXKV) return;
    KV *e = &k->v[k->n++];
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->is_str = 0; e->i = val; e->s = NULL;
}
static void kv_s(KVS *k, const char *key, const char *val) {
    if (k->n >= MAXKV) return;
    KV *e = &k->v[k->n++];
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->is_str = 1; e->i = 0; e->s = strdup(val ? val : "");
}
static void kvs_free(KVS *k) {
    for (int i = 0; i < k->n; i++) free(k->v[i].s);
    k->n = 0;
}

/* 113 keys of the AppInfo blob; appinfo.db keeps 110 of them (minus the 3 'prior' keys). */
static void build_ai_kv(const TitleCtx *t, KVS *k) {
    char key[32];
    /* Folder/exFAT and internal-SSD packages use slot 0; M.2 packages use slot 1. */
    const char *md = (t->folder || t->internal) ? "prior:internal:0" : "prior:internal:1";
    kv_i(k, "#_access_index", t->new_access);
    for (int i = 0; i < t->n_users; i++) {
        snprintf(key, sizeof(key), "#_access_index_%08x", t->uid[i]);
        kv_i(k, key, t->new_access - (t->n_users - 1) + i);
    }
    kv_i(k, "#_contents_status", 0);
    kv_s(k, "#_ctime", t->nows);
    kv_s(k, "#_install_time", t->nows);
    kv_s(k, "#_last_access_time", t->nows);
    for (int i = 0; i < t->n_users; i++) {
        snprintf(key, sizeof(key), "#_last_access_time_%08x", t->uid[i]);
        kv_s(k, key, t->nows);
    }
    kv_s(k, "#_mtime", t->mtime_s);
    kv_s(k, "#_promote_time", t->nows);
    kv_i(k, "#_size", (long long)t->size);
    kv_i(k, "#_size_app_only", (long long)t->size);
    kv_i(k, "#exit_type", 0);
    kv_s(k, "AGE_LEVEL", t->age_json);
    kv_i(k, "APP_TYPE", 1);
    kv_i(k, "ATTRIBUTE", t->attr);
    kv_i(k, "ATTRIBUTE2", t->attr2);
    kv_i(k, "ATTRIBUTE3", t->attr3);
    kv_i(k, "ATTRIBUTE4", t->attr4);
    kv_i(k, "ATTRIBUTE_EXE", 0);
    kv_i(k, "ATTRIBUTE_INTERNAL", 0);
    kv_i(k, "CATEGORY_TYPE", t->cat_type);
    kv_i(k, "CONCEPT_ID", t->concept_id);
    kv_i(k, "CONTENT_BADGE_TYPE", t->badge);
    kv_s(k, "CONTENT_ID", t->content_id);
    kv_s(k, "CONTENT_VERSION", t->content_ver);
    kv_s(k, "DEEPLINK_URI", t->dl);
    kv_s(k, "HUBAPP_URI", t->hub);
    kv_i(k, "DISPLAYLOCATION", 138);
    kv_i(k, "DISP_LOCATION_1", 0);
    kv_i(k, "DISP_LOCATION_2", 0);
    kv_i(k, "DOWNLOAD_DATA_SIZE", t->dds);
    kv_i(k, "DOWNLOAD_DATA_SIZE_2", 0);
    kv_s(k, "GAME_INTENT", t->game_intent);
    kv_i(k, "MASS_SIZE", 0);
    kv_s(k, "METADATA_ID", md);
    kv_i(k, "NOTICE_SCREEN_VERSION", 0);
    kv_i(k, "PARENTAL_LEVEL", t->parental);
    kv_s(k, "PUBTOOL_VERSION", t->pubtool);
    kv_s(k, "SDK_VERSION", t->sdk);
    kv_i(k, "SERVICE_LAUNCH_BUTTON_KEY_CODE", 0);
    kv_i(k, "SYSTEM_VER_PPR", t->sysver);
    kv_s(k, "TITLE", t->title);
    for (int i = 0; i < 31; i++) {
        if (i == 10 || i == 11 || !t->title_by_idx[i]) continue;
        snprintf(key, sizeof(key), "TITLE_%02d", i);
        kv_s(k, key, t->title_by_idx[i]);
    }
    kv_s(k, "TITLE_ID", t->tid);
    kv_i(k, "USER_DEFINED_PARAM_1", 0);
    kv_i(k, "USER_DEFINED_PARAM_2", 0);
    kv_i(k, "USER_DEFINED_PARAM_3", 0);
    kv_i(k, "USER_DEFINED_PARAM_4", 0);
    kv_i(k, "_app_format_type", 1);
    kv_i(k, "_contents_ext_type", 0);
    kv_i(k, "_contents_location", t->folder ? 2 : 0);
    kv_i(k, "_current_slot", 0);
    kv_i(k, "_disable_live_detail", 0);
    kv_i(k, "_external_hdd_app_status", 0);
    kv_i(k, "_hdd_location", 0);
    kv_i(k, "_install_status", 0);
    kv_i(k, "_install_sub_status", 1);
    kv_i(k, "_install_version", 1459729233516429313LL);
    kv_i(k, "_is_need_calculation_size", 0);
    kv_i(k, "_large_pkg_type", 0);
    kv_s(k, "_local_concept_id", t->local_concept_id);
    kv_i(k, "_m2_device_id", (t->folder || t->internal) ? 0 : 1);
    kv_s(k, "_metadata_path", t->metadata_path);
    kv_i(k, "_not_install_sub_status", 0);
    kv_s(k, "_org_path", t->org_path);
    kv_i(k, "_path_changeinfo_info", 0);
    kv_i(k, "_path_icon0_info", -8070450532247928832LL);
    kv_i(k, "_path_icon0_info_time_stamp", t->icon_ts);
    kv_i(k, "_path_info", 0);
    kv_i(k, "_path_info_2", 0);
    kv_i(k, "_path_pic0_info", -6917529027641081856LL);
    kv_i(k, "_path_pic0_info_time_stamp", t->pic_ts);
    kv_i(k, "_path_promotion0_info", 0);
    kv_i(k, "_primary_title_sort", 197637);
    kv_i(k, "_ps_platform", 0);
    kv_i(k, "_size_other_hdd", (t->folder || t->internal) ? 0 : t->size_other);
    kv_i(k, "_sort_priority", 100);
    kv_s(k, "_uninstall_recommend_atime", t->mtime_s);
    kv_i(k, "_uninstallable", 1);
    kv_i(k, "_view_category", 0);
    kv_i(k, "sync_index", t->new_sync);
}

/* PS4 AppInfo: 82..84 keys from param.sfo (85..87 with the 3 'prior' keys). */
static void build_ai_kv_ps4(const TitleCtx *t, KVS *k) {
    char key[32];
    kv_i(k, "#_access_index", t->new_access);
    for (int i = 0; i < t->n_users; i++) {
        snprintf(key, sizeof(key), "#_access_index_%08x", t->uid[i]);
        kv_i(k, key, t->new_access - (t->n_users - 1) + i);
    }
    kv_i(k, "#_contents_status", 0);
    kv_s(k, "#_ctime", t->nows);
    kv_s(k, "#_install_time", t->nows);
    kv_s(k, "#_last_access_time", t->nows);
    for (int i = 0; i < t->n_users; i++) {
        snprintf(key, sizeof(key), "#_last_access_time_%08x", t->uid[i]);
        kv_s(k, key, t->nows);
    }
    kv_s(k, "#_mtime", t->mtime_s);
    kv_s(k, "#_promote_time", t->nows);
    kv_i(k, "#_size", (long long)t->size);
    kv_i(k, "#_size_app_only", (long long)t->size);
    kv_i(k, "#exit_type", 0);
    kv_i(k, "APP_TYPE", 1);
    kv_s(k, "APP_VER", t->app_ver);
    kv_i(k, "ATTRIBUTE", t->attr);
    kv_i(k, "ATTRIBUTE2", t->attr2);
    kv_i(k, "ATTRIBUTE_INTERNAL", 0);
    kv_s(k, "CATEGORY", t->category);
    kv_i(k, "CATEGORY_TYPE", 61440);
    kv_i(k, "CONCEPT_ID", t->concept_id);
    kv_s(k, "CONTENT_ID", t->content_id);
    kv_s(k, "DEEPLINK_URI", t->dl);
    kv_i(k, "DISPLAYLOCATION", 138);
    kv_i(k, "DISP_LOCATION_1", 0);
    kv_i(k, "DISP_LOCATION_2", 0);
    kv_i(k, "DOWNLOAD_DATA_SIZE", t->dds);
    kv_s(k, "FORMAT", t->format);
    kv_s(k, "HUBAPP_URI", t->hub);
    kv_s(k, "METADATA_ID", t->internal ? "prior:internal:0" : "prior:internal:1");
    kv_i(k, "PARENTAL_LEVEL", t->parental);
    kv_i(k, "PT_PARAM", t->pt_param);
    kv_i(k, "PUBTOOL_VERSION", 0);
    kv_i(k, "REMOTE_PLAY_KEY_ASSIGN", t->rp_key);
    for (int i = 0; i < 7; i++) {
        snprintf(key, sizeof(key), "SERVICE_ID_ADDCONT_ADD_%d", i + 1);
        if (t->svc[i][0]) kv_s(k, key, t->svc[i]);
        else kv_i(k, key, 0);
    }
    kv_i(k, "SYSTEM_VER", t->sysver);
    kv_s(k, "TITLE", t->title);
    for (int i = 0; i < 31; i++) {
        if (!t->title_by_idx[i]) continue;
        snprintf(key, sizeof(key), "TITLE_%02d", i);
        kv_s(k, key, t->title_by_idx[i]);
    }
    kv_s(k, "TITLE_ID", t->tid);
    kv_i(k, "USER_DEFINED_PARAM_1", 0);
    kv_i(k, "USER_DEFINED_PARAM_2", 0);
    kv_i(k, "USER_DEFINED_PARAM_3", 0);
    kv_i(k, "USER_DEFINED_PARAM_4", 0);
    kv_s(k, "VERSION", t->version);
    kv_i(k, "_app_format_type", 0);
    kv_i(k, "_contents_ext_type", 0);
    kv_i(k, "_contents_location", 0);
    kv_i(k, "_current_slot", 0);
    kv_i(k, "_disable_live_detail", 0);
    kv_i(k, "_external_hdd_app_status", 0);
    kv_i(k, "_hdd_location", 0);
    kv_i(k, "_install_status", 0);
    kv_i(k, "_install_sub_status", 1);
    kv_i(k, "_install_version", 1459729233516429313LL);
    kv_i(k, "_is_need_calculation_size", 0);
    kv_i(k, "_large_pkg_type", 0);
    kv_s(k, "_local_concept_id", t->local_concept_id);
    kv_i(k, "_m2_device_id", t->internal ? 0 : 1);
    kv_s(k, "_metadata_path", t->metadata_path);
    kv_i(k, "_not_install_sub_status", 0);
    kv_s(k, "_org_path", t->org_path);
    kv_i(k, "_path_changeinfo_info", t->has_changeinfo ? (-9223372036854775807LL - 1) : 0);
    kv_i(k, "_path_icon0_info", -8070450532247928832LL);
    kv_i(k, "_path_icon0_info_time_stamp", t->icon_ts);
    kv_i(k, "_path_info", 0);
    kv_i(k, "_path_info_2", 0);
    kv_i(k, "_path_pic0_info", -6917529027641081856LL);
    kv_i(k, "_path_pic0_info_time_stamp", t->pic_ts);
    kv_i(k, "_path_promotion0_info", 0);
    kv_i(k, "_primary_title_sort", 132101);
    kv_i(k, "_ps_platform", 1);
    kv_i(k, "_size_other_hdd", t->internal ? 0 : t->size_other);
    kv_i(k, "_sort_priority", 100);
    kv_s(k, "_uninstall_recommend_atime", t->mtime_s);
    kv_i(k, "_uninstallable", 1);
    kv_i(k, "_view_category", 0);
    kv_i(k, "sync_index", t->new_sync);
}

static char *ai_to_json(const KVS *k) {
    sbuf b;
    sb_init(&b);
    sb_putc(&b, '{');
    for (int i = 0; i < k->n; i++) {
        if (i) sb_putc(&b, ',');
        mj_dump_string(&b, k->v[i].key);
        sb_putc(&b, ':');
        if (k->v[i].is_str) mj_dump_string(&b, k->v[i].s);
        else sb_printf(&b, "%lld", k->v[i].i);
    }
    sb_putc(&b, '}');
    return sb_take(&b);
}

/* 56 fields of the ConceptInfo blob (also the tbl_conceptinfo rows). */
static void build_cf_kv(const TitleCtx *t, KVS *k) {
    char key[40];
    kv_i(k, "concept_id", t->concept_id);
    kv_s(k, "concept_name", t->title_by_idx[1] ? t->title_by_idx[1] : t->title);
    for (int i = 0; i < 31; i++) {
        if (i == 10 || i == 11 || !t->title_by_idx[i]) continue;
        snprintf(key, sizeof(key), "concept_name_%02d", i);
        kv_s(k, key, t->title_by_idx[i]);
    }
    kv_i(k, "content_type", 2);
    kv_i(k, "contents_location", t->folder ? 4 : 1);
    kv_i(k, "contents_status", 1);
    kv_s(k, "deeplink_uri", t->dl);
    kv_i(k, "display_location", 138);
    kv_i(k, "external_hdd_app_status", 1);
    kv_i(k, "hdd_location", 1);
    kv_s(k, "hubapp_uri", t->hub);
    kv_i(k, "install_status", 66049);
    kv_s(k, "install_time", t->nows);
    kv_s(k, "last_access_date", t->nows);
    kv_i(k, "last_access_index", t->new_access);
    kv_s(k, "metadata_path", t->metadata_path);
    kv_i(k, "operation_capability", 2);
    kv_i(k, "path_icon0_info", -8070450532247928832LL);
    kv_i(k, "path_icon0_info_time_stamp", t->icon_ts);
    kv_i(k, "path_info", 0);
    kv_i(k, "path_info_2", 0);
    kv_i(k, "path_pic0_info", -6917529027641081856LL);
    kv_i(k, "path_pic0_info_time_stamp", t->pic_ts);
    kv_s(k, "primary_title_id", t->tid);
    kv_s(k, "promote_time", t->nows);
    kv_i(k, "sort_priority", 100);
    kv_i(k, "sync_index", t->concept_sync);
    kv_i(k, "total_size", (long long)t->size);
}

/* PS4 ConceptInfo (26 fields + the concept_name_xx keys present in param.sfo). */
static void build_cf_kv_ps4(const TitleCtx *t, KVS *k) {
    char key[40];
    kv_i(k, "concept_id", t->concept_id);
    kv_s(k, "concept_name", t->title);
    for (int i = 0; i < 31; i++) {
        if (!t->title_by_idx[i]) continue;
        snprintf(key, sizeof(key), "concept_name_%02d", i);
        kv_s(k, key, t->title_by_idx[i]);
    }
    kv_i(k, "content_type", 2);
    kv_i(k, "contents_location", 1);
    kv_i(k, "contents_status", 1);
    kv_s(k, "deeplink_uri", t->dl);
    kv_i(k, "display_location", 138);
    kv_i(k, "external_hdd_app_status", 1);
    kv_i(k, "hdd_location", 1);
    kv_s(k, "hubapp_uri", t->hub);
    kv_i(k, "install_status", 66049);
    kv_s(k, "install_time", t->nows);
    kv_s(k, "last_access_date", t->nows);
    kv_i(k, "last_access_index", t->new_access);
    kv_s(k, "metadata_path", t->metadata_path);
    kv_i(k, "operation_capability", 2);
    kv_i(k, "path_icon0_info", -8070450532247928832LL);
    kv_i(k, "path_icon0_info_time_stamp", t->icon_ts);
    kv_i(k, "path_info", 0);
    kv_i(k, "path_info_2", 0);
    kv_i(k, "path_pic0_info", -6917529027641081856LL);
    kv_i(k, "path_pic0_info_time_stamp", t->pic_ts);
    kv_s(k, "primary_title_id", t->tid);
    kv_s(k, "promote_time", t->nows);
    kv_i(k, "sort_priority", 100);
    kv_i(k, "sync_index", t->concept_sync);
    kv_i(k, "total_size", (long long)t->size);
}

static char *cf_to_json(const KVS *k) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"field_list\":[");
    for (int i = 0; i < k->n; i++) {
        if (i) sb_putc(&b, ',');
        sb_puts(&b, "{\"data\":");
        if (k->v[i].is_str) mj_dump_string(&b, k->v[i].s);
        else sb_printf(&b, "%lld", k->v[i].i);
        sb_puts(&b, ",\"key\":");
        mj_dump_string(&b, k->v[i].key);
        sb_printf(&b, ",\"size\":%d,\"type\":%d}",
                  k->v[i].is_str ? (int)strlen(k->v[i].s) : 8, k->v[i].is_str ? 2 : 0);
    }
    sb_puts(&b, "],\"mimeType\":0,\"mimeTypeFormatVersion\":0,\"parserId\":0,\"promoterFormatVersion\":0}");
    return sb_take(&b);
}

/* ------------------------------------------------------------------ */
/* SQL row writer (adapts to the columns the running firmware has)     */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *col;
    int is_str;
    int required;
    long long i;
    const char *s;      /* for strings: NULL writes SQL NULL */
} SqlField;

/* Insert the columns that exist on this console. Optional columns missing on another firmware
 * (14.10, future versions) are left at SQLite's default instead of failing the whole title. */
static int insert_row(sqlite3 *db, const char *table, const SqlField *f, int n) {
    if (n <= 0 || n > 64) return -1;
    unsigned char present[64];
    int cols = 0;
    for (int i = 0; i < n; i++) {
        present[i] = (unsigned char)table_has_column(db, NULL, table, f[i].col);
        if (!present[i]) {
            if (f[i].required) {
                LOG("database layout missing required column %s.%s\n", table, f[i].col);
                return -1;
            }
            continue;
        }
        cols++;
    }
    if (!cols) return -1;
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "INSERT INTO ");
    sb_puts(&b, table);
    sb_puts(&b, " (");
    int first = 1;
    for (int i = 0; i < n; i++) {
        if (!present[i]) continue;
        if (!first) sb_putc(&b, ',');
        first = 0;
        sb_puts(&b, f[i].col);
    }
    sb_puts(&b, ") VALUES (");
    first = 1;
    for (int i = 0; i < n; i++) {
        if (!present[i]) continue;
        if (!first) sb_putc(&b, ',');
        first = 0;
        if (f[i].is_str) {
            if (!f[i].s) { sb_puts(&b, "NULL"); continue; }
            char *q = sqlite3_mprintf("%Q", f[i].s);
            if (!q) { free(sb_take(&b)); return -1; }
            sb_puts(&b, q);
            sqlite3_free(q);
        } else {
            sb_printf(&b, "%lld", f[i].i);
        }
    }
    sb_putc(&b, ')');
    char *sql = sb_take(&b);
    if (!sql) return -1;
    int rc = db_exec(db, sql);
    free(sql);
    return rc;
}

static int insert_contentinfo(sqlite3 *db, const TitleCtx *t, const char *ai_json) {
    if (t->ps4) {
        SqlField f[] = {
            {"titleId", 1, 1, 0, t->tid},
            {"contentId", 1, 1, 0, t->content_id},
            {"titleName", 1, 1, 0, t->title},
            {"metaDataPath", 1, 1, 0, t->metadata_path},
            {"lastAccessTime", 1, 1, 0, t->nows},
            {"contentStatus", 0, 0, 0, NULL},
            {"contentLocation", 0, 0, 0, NULL},
            {"ps4parentalLevel", 0, 0, t->parental, NULL},
            {"sortPriority", 0, 0, 100, NULL},
            {"pathInfo", 0, 0, 0, NULL},
            {"lastAccessIndex", 0, 1, t->new_access, NULL},
            {"dispLocation", 0, 1, 138, NULL},
            {"uninstallable", 0, 0, 1, NULL},
            {"ps4contentType", 0, 0, 0, NULL},
            {"pathInfo2", 0, 0, 0, NULL},
            {"size", 0, 0, (long long)t->size, NULL},
            {"promoteTime", 1, 0, 0, t->nows},
            {"installTime", 1, 0, 0, t->nows},
            {"viewCategory", 1, 1, 0, "game"},
            {"ps4disableLiveDetail", 0, 0, 0, NULL},
            {"ps4serviceIdAddCont1", 1, 0, 0, t->svc[0][0] ? t->svc[0] : NULL},
            {"ps4serviceIdAddCont2", 1, 0, 0, t->svc[1][0] ? t->svc[1] : NULL},
            {"ps4serviceIdAddCont3", 1, 0, 0, t->svc[2][0] ? t->svc[2] : NULL},
            {"ps4serviceIdAddCont4", 1, 0, 0, t->svc[3][0] ? t->svc[3] : NULL},
            {"ps4serviceIdAddCont5", 1, 0, 0, t->svc[4][0] ? t->svc[4] : NULL},
            {"ps4serviceIdAddCont6", 1, 0, 0, t->svc[5][0] ? t->svc[5] : NULL},
            {"ps4serviceIdAddCont7", 1, 0, 0, t->svc[6][0] ? t->svc[6] : NULL},
            {"hddLocation", 0, 0, 0, NULL},
            {"externalHddAppStatus", 0, 0, 0, NULL},
            {"mTime", 1, 0, 0, t->mtime_s},
            {"sizeOtherHdd", 0, 0, t->internal ? 0 : t->size_other, NULL},
            {"appFormatType", 0, 0, 0, NULL},
            {"categoryType", 0, 0, 61440, NULL},
            {"ps4Attribute", 0, 0, t->attr, NULL},
            {"attributeInternal", 0, 0, 0, NULL},
            {"conceptId", 0, 1, t->concept_id, NULL},
            {"localConceptId", 1, 1, 0, t->local_concept_id},
            {"pprDeeplinkUri", 1, 0, 0, t->dl},
            {"pprHubAppUri", 1, 0, 0, t->hub},
            {"platform", 0, 1, 1, NULL},
            {"installStatus", 0, 0, 0, NULL},
            {"icon0Info", 1, 1, 0, t->icon0},
            {"pic0Info", 1, 0, 0, t->pic0},
            {"discStatus", 0, 0, 0, NULL},
            {"isTitleDiscInserted", 0, 0, 0, NULL},
            {"appType", 0, 0, 1, NULL},
            {"primaryTitleSort", 0, 0, 132101, NULL},
            {"appinfoContentType", 0, 0, 1, NULL},
            {"contentBadgeType", 0, 0, 0, NULL},
            {"is3rdPartyVideoApp", 0, 0, 0, NULL},
            {"packageLocation", 0, 0, 1, NULL},
            {"AppInfoJson", 1, 1, 0, ai_json},
        };
        return insert_row(db, "tbl_contentinfo", f, (int)(sizeof(f) / sizeof(f[0])));
    }
    SqlField f[] = {
        {"titleId", 1, 1, 0, t->tid},
        {"contentId", 1, 1, 0, t->content_id},
        {"titleName", 1, 1, 0, t->title},
        {"metaDataPath", 1, 1, 0, t->metadata_path},
        {"lastAccessTime", 1, 1, 0, t->nows},
        {"contentStatus", 0, 0, 0, NULL},
        {"contentLocation", 0, 1, t->folder ? 2 : 0, NULL},
        {"sortPriority", 0, 0, 100, NULL},
        {"pathInfo", 0, 0, 0, NULL},
        {"lastAccessIndex", 0, 1, t->new_access, NULL},
        {"dispLocation", 0, 1, 138, NULL},
        {"uninstallable", 0, 0, 1, NULL},
        {"pathInfo2", 0, 0, 0, NULL},
        {"size", 0, 0, (long long)t->size, NULL},
        {"promoteTime", 1, 0, 0, t->nows},
        {"installTime", 1, 0, 0, t->nows},
        {"viewCategory", 1, 1, 0, "game"},
        {"hddLocation", 0, 0, 0, NULL},
        {"externalHddAppStatus", 0, 0, 0, NULL},
        {"mTime", 1, 0, 0, t->mtime_s},
        {"sizeOtherHdd", 0, 0, (t->folder || t->internal) ? 0 : t->size_other, NULL},
        {"appFormatType", 0, 0, 1, NULL},
        {"categoryType", 0, 0, t->cat_type, NULL},
        {"pprAttribute3", 0, 0, t->attr3, NULL},
        {"pprAttribute4", 0, 0, t->attr4, NULL},
        {"attributeInternal", 0, 0, 0, NULL},
        {"conceptId", 0, 1, t->concept_id, NULL},
        {"localConceptId", 1, 1, 0, t->local_concept_id},
        {"pprDeeplinkUri", 1, 0, 0, t->dl},
        {"pprHubAppUri", 1, 0, 0, t->hub},
        {"platform", 0, 1, 0, NULL},
        {"installStatus", 0, 0, 0, NULL},
        {"icon0Info", 1, 1, 0, t->icon0},
        {"pic0Info", 1, 0, 0, t->pic0},
        {"discStatus", 0, 0, 0, NULL},
        {"isTitleDiscInserted", 0, 0, 0, NULL},
        {"pprAgeLevel", 1, 0, 0, t->age_json},
        {"appType", 0, 0, 1, NULL},
        {"primaryTitleSort", 0, 0, 197637, NULL},
        {"appinfoContentType", 0, 0, 1, NULL},
        {"contentBadgeType", 0, 0, t->badge, NULL},
        {"is3rdPartyVideoApp", 0, 0, 0, NULL},
        {"packageLocation", 0, 0, 1, NULL},
        {"AppInfoJson", 1, 1, 0, ai_json},
    };
    return insert_row(db, "tbl_contentinfo", f, (int)(sizeof(f) / sizeof(f[0])));
}

static int insert_conceptmeta(sqlite3 *db, const TitleCtx *t, const char *cf_json) {
    SqlField f[] = {
        {"localConceptId", 1, 1, 0, t->local_concept_id},
        {"conceptId", 0, 1, t->concept_id, NULL},
        {"conceptName", 1, 1, 0, t->title},
        {"metaDataPath", 1, 1, 0, t->metadata_path},
        {"lastAccessTime", 1, 0, 0, t->nows},
        {"lastAccessIndex", 0, 1, t->new_access, NULL},
        {"sortPriority", 0, 0, 100, NULL},
        {"pathInfo", 0, 0, 0, NULL},
        {"pathInfo2", 0, 0, 0, NULL},
        {"dispLocation", 0, 0, 138, NULL},
        {"totalSize", 0, 0, (long long)t->size, NULL},
        {"hddLocation", 0, 0, 1, NULL},
        {"externalHddAppStatus", 0, 0, 1, NULL},
        {"contentLocation", 0, 0, t->folder ? 4 : 1, NULL},
        {"installStatus", 0, 0, 66049, NULL},
        {"pprDeeplinkUri", 1, 0, 0, t->dl},
        {"pprHubAppUri", 1, 0, 0, t->hub},
        {"icon0Info", 1, 0, 0, t->icon0},
        {"pic0Info", 1, 0, 0, t->pic0},
        {"minimumAge", 0, 0, 0, NULL},
        {"spaceType", 0, 0, 0, NULL},
        {"classicGamePlatform", 0, 0, 0, NULL},
        {"scpDataStored", 0, 0, 0, NULL},
        {"mergedOperationCapability", 0, 0, 2, NULL},
        {"mergedContentsStatus", 0, 0, 1, NULL},
        {"mergedPromoteTime", 1, 0, 0, t->nows},
        {"mergedInstallTime", 1, 0, 0, t->nows},
        {"mergedAppInfoContentType", 0, 0, 2, NULL},
        {"ConceptInfoJson", 1, 1, 0, cf_json},
    };
    return insert_row(db, "tbl_conceptmetadata", f, (int)(sizeof(f) / sizeof(f[0])));
}

static int insert_iconinfo(sqlite3 *db, const char *table, const TitleCtx *t, long long idx, int extflag) {
    SqlField f[] = {
        {"titleId", 1, 1, 0, t->tid},
        {"titleName", 1, 1, 0, t->title},
        {"localConceptId", 1, 1, 0, t->local_concept_id},
        {"conceptId", 0, 1, t->concept_id, NULL},
        {"lastAccessTime", 1, 0, 0, t->nows},
        {"lastAccessIndex", 0, 1, idx, NULL},
        {"recentActivityDatePlayedOrInstalled", 1, 0, 0, t->nows},
        {"installedDate", 1, 0, 0, t->nows},
        {"installStatus", 0, 0, 2, NULL},
        {"dispLocation", 0, 1, 138, NULL},
        {"visible", 0, 1, 1, NULL},
        {"externalLaunchFlag", 0, 0, extflag, NULL},
        {"psNowFlag", 0, 0, 0, NULL},
        {"deeplinkUri", 1, 0, 0, t->dl},
        {"hubAppUri", 1, 0, 0, t->hub},
        {"platform", 0, 0, t->ps4 ? 1 : 0, NULL},
        {"appDrmType", 0, 0, 5, NULL},
        {"betaFlag", 0, 0, 0, NULL},
        {"contentBadgeType", 0, 0, t->ps4 ? 0 : t->badge, NULL},
        {"isVr", 0, 0, 0, NULL},
        {"primaryTitleSort", 0, 0, t->ps4 ? 4295099397LL : 4295164933LL, NULL},
        {"discStatus", 0, 0, 0, NULL},
        {"lastLaunchMethod", 0, 0, 0, NULL},
        {"contentId", 1, 0, 0, t->content_id},
        {"entEntitlement", 0, 0, 0, NULL},
        {"entFreePsPlusContent", 0, 0, 0, NULL},
        {"entActiveFlag", 0, 0, 0, NULL},
        {"entHidden", 0, 0, 0, NULL},
    };
    return insert_row(db, table, f, (int)(sizeof(f) / sizeof(f[0])));
}

static int insert_concepticoninfo(sqlite3 *db, const char *table, const TitleCtx *t, long long idx) {
    SqlField f[] = {
        {"localConceptId", 1, 1, 0, t->local_concept_id},
        {"validFlag", 0, 0, 1, NULL},
        {"conceptId", 0, 1, t->concept_id, NULL},
        {"conceptName", 1, 0, 0, t->title},
        {"lastAccessIndex", 0, 1, idx, NULL},
        {"totalPlayedTime", 0, 0, 0, NULL},
        {"primaryTitleId", 1, 1, 0, t->tid},
        {"primaryTitleName", 1, 0, 0, t->title},
        {"primaryTitlePlatform", 0, 0, t->ps4 ? 1 : 0, NULL},
        {"lastInteractedTime", 1, 0, 0, t->nows},
        {"dispLocation", 0, 0, 1162, NULL},
        {"filterTypeEntitlement", 0, 0, 0, NULL},
        {"totalEstimatedSize", 0, 0, 0, NULL},
        {"promoteTime", 1, 0, 0, t->nows},
        {"psNowFlag", 0, 0, 0, NULL},
        {"deeplinkUri", 1, 0, 0, t->dl},
        {"hubAppUri", 1, 0, 0, t->hub},
        {"metaDataPath", 1, 0, 0, t->metadata_path},
        {"icon0Info", 1, 0, 0, t->icon0},
        {"pic0Info", 1, 0, 0, t->pic0},
        {"classicGamePlatform", 0, 0, 0, NULL},
        {"minimumAge", 0, 0, 0, NULL},
        {"genreFlags", 0, 0, 0, NULL},
        {"spaceType", 0, 0, 0, NULL},
    };
    return insert_row(db, table, f, (int)(sizeof(f) / sizeof(f[0])));
}

static int insert_group_row(sqlite3 *db, const char *table, const TitleCtx *t) {
    SqlField f[] = {
        {"itemId", 1, 1, 0, t->tid},
        {"groupName", 1, 1, 0, "MyHome"},
        {"type", 1, 1, 0, "title"},
        {"idx", 0, 1, t->group_idx, NULL},
        {"lastModifiedDate", 1, 0, 0, NULL},
    };
    return insert_row(db, table, f, (int)(sizeof(f) / sizeof(f[0])));
}

/* ------------------------------------------------------------------ */
/* staging metadata files                                              */
/* ------------------------------------------------------------------ */

static int copy_ucp_dir(const char *src_dir, const char *dst_dir) {
    DIR *d = opendir(src_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!ends_with_ci(de->d_name, ".ucp") && strcmp(de->d_name, "npbind.dat") != 0) continue;
        char src[1024], dst[1024];
        snprintf(src, sizeof(src), "%s/%s", src_dir, de->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", dst_dir, de->d_name);
        struct stat sb;
        if (stat(src, &sb) == 0 && S_ISREG(sb.st_mode)) copy_file(src, dst);
    }
    closedir(d);
    return 0;
}

/* stage metadata from an fPKG package into /user/appmeta + /system_data/priv/appmeta */
static int stage_pkg(TitleCtx *t, Package *p) {
    char dest[768];
    long long size_other = 0;
    int n_appmeta = 0;
    for (unsigned i = 0; i < p->count; i++) {
        PkgItem *it = &p->items[i];
        if (appmeta_item(it->name)) {
            snprintf(dest, sizeof(dest), "%s/%s/%s", APPMETA_BASE, t->tid, it->name);
            if (write_pkg_item(dest, p, it) == 0) {
                size_other += (long long)(((it->size + 65535ULL) / 65536ULL) * 65536ULL);
                n_appmeta++;
            }
        }
        if (sysmeta_item(it->name)) {
            snprintf(dest, sizeof(dest), "%s/%s/%s", SYSMETA_BASE, t->tid, it->name);
            (void)write_pkg_item(dest, p, it);
        }
    }
    t->size_other = size_other + 65536;
    LOG("%s: extracted %d metadata files (sizeOtherHdd=%lld)\n", t->tid, n_appmeta,
        t->internal ? 0LL : t->size_other);
    return 0;
}

/* recursive sum of regular file sizes (folder games), capped */
static void sum_dir(const char *path, int depth, unsigned *count, unsigned long long *sum) {
    if (depth > 3 || *count > 20000) return;
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (*count > 20000) break;
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
        struct stat sb;
        if (lstat(p, &sb) != 0) continue;
        if (S_ISREG(sb.st_mode)) { (*count)++; *sum += (unsigned long long)sb.st_size; }
        else if (S_ISDIR(sb.st_mode)) sum_dir(p, depth + 1, count, sum);
    }
    closedir(d);
}

/* stage metadata from a folder game (dir/sce_sys) */
static int stage_folder(TitleCtx *t, const char *dir) {
    char sdir[640];
    snprintf(sdir, sizeof(sdir), "%s/sce_sys", dir);
    DIR *d = opendir(sdir);
    if (!d) return -1;
    struct dirent *de;
    int n_appmeta = 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!appmeta_item(de->d_name) && !sysmeta_item(de->d_name)) continue;
        char src[1024];
        snprintf(src, sizeof(src), "%s/%s", sdir, de->d_name);
        struct stat sb;
        if (stat(src, &sb) != 0 || !S_ISREG(sb.st_mode)) continue;
        if (appmeta_item(de->d_name)) {
            char dst[768];
            snprintf(dst, sizeof(dst), "%s/%s/%s", APPMETA_BASE, t->tid, de->d_name);
            if (copy_file(src, dst) == 0) n_appmeta++;
            snprintf(dst, sizeof(dst), "%s/%s/sce_sys/%s", USER_APP_BASE, t->tid, de->d_name);
            copy_file(src, dst);
        }
        if (sysmeta_item(de->d_name)) {
            char dst[768];
            snprintf(dst, sizeof(dst), "%s/%s/%s", SYSMETA_BASE, t->tid, de->d_name);
            copy_file(src, dst);
        }
    }
    closedir(d);
    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s/trophy2", sdir);
    char dst[768];
    snprintf(dst, sizeof(dst), "%s/%s/trophy2", SYSMETA_BASE, t->tid);
    copy_ucp_dir(tmp, dst);
    snprintf(tmp, sizeof(tmp), "%s/uds", sdir);
    snprintf(dst, sizeof(dst), "%s/%s/uds", SYSMETA_BASE, t->tid);
    copy_ucp_dir(tmp, dst);
    /* top-level icon next to sce_sys */
    snprintf(tmp, sizeof(tmp), "%s/%s/icon0.png", APPMETA_BASE, t->tid);
    snprintf(dst, sizeof(dst), "%s/%s/icon0.png", USER_APP_BASE, t->tid);
    copy_file(tmp, dst);
    LOG("%s: staged %d metadata files from folder\n", t->tid, n_appmeta);
    return 0;
}

/* ---- exFAT image staging ---- */

#define MAX_EXENT 256
typedef struct { char name[128]; int is_dir; uint32_t fc; unsigned long long size; uint8_t flags; } ExEnt;

typedef struct { ExEnt *ents; int n, cap; } ExList;

static int ex_list_cb(void *ctx, const char *name, int is_dir, uint32_t fc, uint64_t size, uint8_t flags) {
    ExList *l = (ExList *)ctx;
    if (l->n >= l->cap) return 0;
    ExEnt *e = &l->ents[l->n];
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->is_dir = is_dir; e->fc = fc; e->size = size; e->flags = flags;
    l->n++;
    return 0;
}

static void exfat_sum_dir(Exfat *e, uint32_t cluster, int depth, unsigned *count, unsigned long long *sum) {
    if (depth > 3 || *count > 20000) return;
    ExList l = { NULL, 0, 0 };
    l.ents = malloc(sizeof(ExEnt) * MAX_EXENT);
    l.cap = MAX_EXENT;
    if (!l.ents) return;
    l.n = 0;
    if (exfat_iter_dir(e, cluster, ex_list_cb, &l) == 0) {
        for (int i = 0; i < l.n && *count <= 20000; i++) {
            if (l.ents[i].is_dir) exfat_sum_dir(e, l.ents[i].fc, depth + 1, count, sum);
            else { (*count)++; *sum += l.ents[i].size; }
        }
    }
    free(l.ents);
}

static int ex_stage_entries(Exfat *e, uint32_t sce_cluster, TitleCtx *t) {
    ExList l = { NULL, 0, 0 };
    l.ents = malloc(sizeof(ExEnt) * MAX_EXENT);
    l.cap = MAX_EXENT;
    if (!l.ents) return -1;
    l.n = 0;
    if (exfat_iter_dir(e, sce_cluster, ex_list_cb, &l) != 0) { free(l.ents); return -1; }
    int n_appmeta = 0;
    for (int i = 0; i < l.n; i++) {
        ExEnt *en = &l.ents[i];
        if (en->is_dir) {
            if (strcmp(en->name, "trophy2") == 0 || strcmp(en->name, "uds") == 0) {
                ExList sub = { NULL, 0, 0 };
                sub.ents = malloc(sizeof(ExEnt) * MAX_EXENT);
                sub.cap = MAX_EXENT;
                if (!sub.ents) continue;
                sub.n = 0;
                if (exfat_iter_dir(e, en->fc, ex_list_cb, &sub) == 0) {
                    for (int j = 0; j < sub.n; j++) {
                        ExEnt *se = &sub.ents[j];
                        if (se->is_dir) continue;
                        if (!ends_with_ci(se->name, ".ucp") && strcmp(se->name, "npbind.dat") != 0) continue;
                        char dst[768];
                        snprintf(dst, sizeof(dst), "%s/%s/%s/%s", SYSMETA_BASE, t->tid, en->name, se->name);
                        if (exfat_extract_file(e, se->fc, se->size, se->flags, dst) == 0) { /* ok */ }
                    }
                }
                free(sub.ents);
            }
            continue;
        }
        if (appmeta_item(en->name)) {
            char dst[768];
            snprintf(dst, sizeof(dst), "%s/%s/%s", APPMETA_BASE, t->tid, en->name);
            if (exfat_extract_file(e, en->fc, en->size, en->flags, dst) == 0) n_appmeta++;
            snprintf(dst, sizeof(dst), "%s/%s/sce_sys/%s", USER_APP_BASE, t->tid, en->name);
            (void)exfat_extract_file(e, en->fc, en->size, en->flags, dst);
        }
        if (sysmeta_item(en->name)) {
            char dst[768];
            snprintf(dst, sizeof(dst), "%s/%s/%s", SYSMETA_BASE, t->tid, en->name);
            (void)exfat_extract_file(e, en->fc, en->size, en->flags, dst);
        }
    }
    free(l.ents);
    char tmp[768], dst[768];
    snprintf(tmp, sizeof(tmp), "%s/%s/icon0.png", APPMETA_BASE, t->tid);
    snprintf(dst, sizeof(dst), "%s/%s/icon0.png", USER_APP_BASE, t->tid);
    copy_file(tmp, dst);
    return n_appmeta;
}

/* ------------------------------------------------------------------ */
/* mount link helpers (ShadowMount+ compatible)                        */
/* ------------------------------------------------------------------ */

static uint32_t fnv1a32(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

static void write_mount_links(TitleCtx *t) {
    char path[256];
    if (!t->image) {
        snprintf(path, sizeof(path), "%s/%s/mount.lnk", USER_APP_BASE, t->tid);
        if (write_text_file(path, t->source) == 0) LOG("%s: mount.lnk -> source folder\n", t->tid);
        else LOG("%s: warning: cannot write mount.lnk\n", t->tid);
        return;
    }
    const char *fname = strrchr(t->source, '/');
    fname = fname ? fname + 1 : t->source;
    const char *dot = strrchr(fname, '.');
    size_t flen = dot ? (size_t)(dot - fname) : strlen(fname);
    if (flen > 63) flen = 63;
    char base[80];
    memcpy(base, fname, flen);
    base[flen] = 0;
    char runtime[256];
    snprintf(runtime, sizeof(runtime), "/mnt/shadowmnt/%s_%08x", base, (unsigned)fnv1a32(t->source));
    snprintf(path, sizeof(path), "%s/%s/mount.lnk", USER_APP_BASE, t->tid);
    if (write_text_file(path, runtime) == 0) LOG("%s: mount.lnk -> %s\n", t->tid, runtime);
    else LOG("%s: warning: cannot write mount.lnk\n", t->tid);
    snprintf(path, sizeof(path), "%s/%s/mount_img.lnk", USER_APP_BASE, t->tid);
    if (write_text_file(path, t->source) == 0) LOG("%s: mount_img.lnk -> image\n", t->tid);
    else LOG("%s: warning: cannot write mount_img.lnk\n", t->tid);
}

static int commit_title(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, TitleCtx *t) {
    /* KVS is ~8 KiB each: keep it off the payload's (small) stack */
    KVS *ai = calloc(1, sizeof(KVS));
    KVS *cf = calloc(1, sizeof(KVS));
    char *ai_json = NULL, *cf_json = NULL;
    int rc = -1;
    const char *md = (t->folder || t->internal) ? "prior:internal:0" : "prior:internal:1";
    if (!ai || !cf) { LOG("%s: out of memory\n", t->tid); goto out; }

    if (db_exec(appdb, "BEGIN IMMEDIATE") != 0) goto out;
    if (title_in_db(appdb, t->tid) != 0) goto rollback_app;
    {
        long long max_sync = 0;
        if (db_scalar(infodb, "SELECT COALESCE(MAX(CAST(val AS INTEGER)),0) FROM info.tbl_appinfo WHERE key='sync_index'", &max_sync) != 0) {
            LOG("%s: cannot read sync_index\n", t->tid);
            goto rollback_app;
        }
        if (t->ps4) {
            /* genuine PS4 rows: concept sync_index = AppInfo sync_index - 16 */
            long long max_csync = 0;
            if (db_scalar(infodb, "SELECT COALESCE(MAX(CAST(val AS INTEGER)),0) FROM info.tbl_conceptinfo WHERE key='sync_index'", &max_csync) != 0) {
                LOG("%s: cannot read concept sync_index\n", t->tid);
                goto rollback_app;
            }
            if (max_csync + 16 > max_sync) max_sync = max_csync + 16;
            t->new_sync = max_sync + 3;
            t->concept_sync = t->new_sync - 16;
        } else {
            t->new_sync = max_sync + 3;
            t->concept_sync = t->new_sync - 1;
        }
    }

    {
        long long max_content = 0;
        if (db_scalar(appdb, "SELECT COALESCE(MAX(lastAccessIndex),0) FROM tbl_contentinfo", &max_content) != 0) goto rollback_app;
        t->new_access = max_content + (schema->n_users > 3 ? schema->n_users : 3);
        t->n_users = schema->n_users;
        memcpy(t->uid, schema->uid, sizeof(t->uid));
        for (int i = 0; i < schema->n_users; i++) {
            char *sql = sqlite3_mprintf("SELECT COALESCE(MAX(lastAccessIndex),0) FROM %s", schema->icon_tbl[i]);
            long long mx = 0;
            int q = sql ? db_scalar(appdb, sql, &mx) : -1;
            sqlite3_free(sql);
            if (q != 0) goto rollback_app;
            t->icon_idx[i] = mx + 3;
        }
        char *sql = sqlite3_mprintf("SELECT COALESCE(MAX(idx),0) FROM %s", schema->group_tbl);
        long long gmax = 0;
        int q = sql ? db_scalar(appdb, sql, &gmax) : -1;
        sqlite3_free(sql);
        if (q != 0) goto rollback_app;
        t->group_idx = gmax + 1;

        if (t->ps4) { build_ai_kv_ps4(t, ai); build_cf_kv_ps4(t, cf); }
        else { build_ai_kv(t, ai); build_cf_kv(t, cf); }
        ai_json = ai_to_json(ai);
        cf_json = cf_to_json(cf);
        if (!ai_json || !cf_json) { LOG("%s: out of memory\n", t->tid); goto rollback_app; }

        if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM tbl_contentinfo WHERE titleId=%Q", t->tid)) != 0) goto rollback_app;
        if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM tbl_conceptmetadata WHERE localConceptId=%Q", t->local_concept_id)) != 0) goto rollback_app;
        for (int i = 0; i < schema->n_users; i++) {
            if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE titleId=%Q", schema->icon_tbl[i], t->tid)) != 0) goto rollback_app;
            if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE localConceptId=%Q", schema->cicon_tbl[i], t->local_concept_id)) != 0) goto rollback_app;
        }
        if (!t->ps4) {
            if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE itemId=%Q", schema->group_tbl, t->tid)) != 0) goto rollback_app;
        }

        if (insert_contentinfo(appdb, t, ai_json) != 0) goto rollback_app;
        if (insert_conceptmeta(appdb, t, cf_json) != 0) goto rollback_app;

        for (int i = 0; i < schema->n_users; i++) {
            int extflag = (!t->ps4 && !t->folder && !t->internal && i == 0) ? 1 : 0;
            if (insert_iconinfo(appdb, schema->icon_tbl[i], t, t->icon_idx[i], extflag) != 0) goto rollback_app;
            if (insert_concepticoninfo(appdb, schema->cicon_tbl[i], t, t->icon_idx[i]) != 0) goto rollback_app;
        }
        if (!t->ps4) {
            /* PS4 titles live in the library only: the genuine installer writes no MyHome group row */
            if (insert_group_row(appdb, schema->group_tbl, t) != 0) goto rollback_app;
        }
    }
    /* Both schemas share one transaction. */
    {
        if (db_exec_owned(infodb, sqlite3_mprintf("DELETE FROM info.tbl_appinfo WHERE titleId=%Q", t->tid)) != 0) goto rollback_app;
        if (db_exec_owned(infodb, sqlite3_mprintf("DELETE FROM info.tbl_conceptinfo WHERE local_concept_id=%Q", t->local_concept_id)) != 0) goto rollback_app;

        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO info.tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','#_access_index',%lld)", t->tid, t->new_access)) != 0) goto rollback_app;
        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO info.tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','#_last_access_time',%Q)", t->tid, t->nows)) != 0) goto rollback_app;
        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO info.tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','_sort_priority',100)", t->tid)) != 0) goto rollback_app;

        for (int i = 0; i < ai->n; i++) {
            const KV *e = &ai->v[i];
            if (!strcmp(e->key, "#_access_index") || !strcmp(e->key, "#_last_access_time") || !strcmp(e->key, "_sort_priority")) continue;
            char *sql = e->is_str
                ? sqlite3_mprintf("INSERT INTO info.tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,%Q,%Q,%Q)", t->tid, md, e->key, e->s)
                : sqlite3_mprintf("INSERT INTO info.tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,%Q,%Q,%lld)", t->tid, md, e->key, e->i);
            if (db_exec_owned(infodb, sql) != 0) goto rollback_app;
        }
        for (int i = 0; i < cf->n; i++) {
            const KV *e = &cf->v[i];
            char *sql = e->is_str
                ? sqlite3_mprintf("INSERT INTO info.tbl_conceptinfo(local_concept_id,metadata_id,key,val) VALUES (%Q,NULL,%Q,%Q)", t->local_concept_id, e->key, e->s)
                : sqlite3_mprintf("INSERT INTO info.tbl_conceptinfo(local_concept_id,metadata_id,key,val) VALUES (%Q,NULL,%Q,%lld)", t->local_concept_id, e->key, e->i);
            if (db_exec_owned(infodb, sql) != 0) goto rollback_app;
        }
    }
    {
        char oka[64], oki[64];
        if (db_integrity(appdb, "PRAGMA main.integrity_check", oka) ||
            db_integrity(appdb, "PRAGMA info.integrity_check", oki)) {
            LOG("%s: integrity check failed; rolling back both databases\n", t->tid);
            goto rollback_app;
        }
        if (db_exec(appdb, "COMMIT") != 0) goto rollback_app;
        LOG("%s: RESTORED (%s) db=%s/%s\n", t->tid,
            t->ps4 ? (t->internal ? "ps4-internal-pkg" : "ps4-pkg")
                   : (t->folder ? (t->image ? "exfat-image" : "folder")
                                : (t->internal ? "internal-pkg" : "m2-pkg")), oka, oki);
    }
    rc = 0;
    goto out;

rollback_app:
    db_exec(appdb, "ROLLBACK");
    goto out;

out:
    free(ai_json); free(cf_json);
    if (ai) { kvs_free(ai); free(ai); }
    if (cf) { kvs_free(cf); free(cf); }
    return rc;
}

static int allowlist_has(const char *tid);

/* ------------------------------------------------------------------ */
/* per-kind processing                                                 */
/* ------------------------------------------------------------------ */

enum { R_SKIPPED = 0, R_RESTORED = 1, R_FAILED = -1 };

/* ---- PS4 fPKG support (app.pkg = PS4 CNT package, metadata in param.sfo) ---- */

static int copy_ps4_entry(const char *dest, Ps4Pkg *p, const Ps4Entry *e) {
    if (e->size > MAX_INPUT_FILE) return -1;
    if (mkdir_parent(dest) != 0) return -1;
    int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { LOG("open %s failed errno=%d\n", dest, errno); return -1; }
    unsigned char *buf = malloc(65536);
    if (!buf) { close(fd); unlink(dest); return -1; }
    int ok = 1;
    for (uint32_t off = 0; off < e->size; ) {
        uint32_t n = (e->size - off > 65536) ? 65536 : (e->size - off);
        if (ps4_read_entry_off(p, e, off, buf, n) != 0) { ok = 0; break; }
        size_t pos = 0;
        while (pos < n) {
            ssize_t w = write(fd, buf + pos, n - pos);
            if (w <= 0) { ok = 0; break; }
            pos += (size_t)w;
        }
        if (!ok) break;
        off += n;
    }
    free(buf);
    if (ok) fsync(fd);
    close(fd);
    if (!ok) { LOG("write %s failed\n", dest); unlink(dest); return -1; }
    return 0;
}

/* Stage the same appmeta files the PS5 installer copies for a PS4 package, plus
 * /system_data/priv/appmeta/<T>/param.sfo. Returns 0 ok. */
static int stage_ps4(TitleCtx *t, Ps4Pkg *p) {
    static const uint32_t appmeta_ids[] = {
        0x1004, /* pronunciation.xml */
        0x1006, /* pic1.png        */
        0x100b, /* shareparam.json */
        0x100d, /* save_data.png   */
        0x1200, /* icon0.png       */
        0x1220, /* pic0.png        */
        0x1240, /* snd0.at9        */
        0x1280, /* icon0.dds       */
        0x12a0, /* pic0.dds        */
        0x1260, /* changeinfo/changeinfo.xml (stored in a subdirectory) */
    };
    long long blocks = 0;
    int n_files = 0, subdirs = 0;
    for (int i = 0; i < p->nent; i++) {
        Ps4Entry *e = &p->ent[i];
        if (!e->size || (e->flags1 & 0x80000000u) != 0) continue;   /* encrypted entries are not readable */
        int wanted = 0;
        for (unsigned k = 0; k < sizeof(appmeta_ids) / sizeof(appmeta_ids[0]); k++) if (e->id == appmeta_ids[k]) { wanted = 1; break; }
        if (!wanted) continue;
        const char *rel = NULL;
        if (e->id == 0x1260) rel = "changeinfo/changeinfo.xml";
        else if (e->name[0] && !strchr(e->name, '/') && !strstr(e->name, "..")) rel = e->name;
        if (!rel) continue;
        char dest[768];
        snprintf(dest, sizeof(dest), "%s/%s/%s", APPMETA_BASE, t->tid, rel);
        if (copy_ps4_entry(dest, p, e) == 0) {
            blocks += (long long)((e->size + 65535u) / 65536u);
            n_files++;
            if (strchr(rel, '/')) subdirs = 1;
        } else {
            LOG("%s: warning: cannot write %s to appmeta\n", t->tid, rel);
        }
    }
    t->size_other = (blocks + 1 + subdirs) * 65536LL;
    const Ps4Entry *sfo = ps4_find(p, 0x1000);
    if (sfo && sfo->size && sfo->size <= 65536 && (sfo->flags1 & 0x80000000u) == 0) {
        char dst[768];
        snprintf(dst, sizeof(dst), "%s/%s/param.sfo", SYSMETA_BASE, t->tid);
        if (copy_ps4_entry(dst, p, sfo) != 0) LOG("%s: warning: cannot write system param.sfo\n", t->tid);
    }
    LOG("%s: staged %d metadata files from PS4 package (sizeOtherHdd=%lld)\n", t->tid, n_files,
        t->internal ? 0LL : t->size_other);
    return 0;
}

/* PS4 param.sfo carries no conceptId (Sony's installer resolves it from PSN). Generate a
 * stable, collision-free local concept id so all rows reference the same localConceptId. */
static long long gen_ps4_concept_id(sqlite3 *appdb, const char *tid) {
    unsigned long long c = 0x40000000ULL | ((unsigned long long)fnv1a32(tid) & 0x3FFFFFFFULL);
    for (int tries = 0; tries < 4096; tries++, c++) {
        char *sql = sqlite3_mprintf(
            "SELECT (SELECT count(*) FROM tbl_contentinfo WHERE conceptId=%lld)+(SELECT count(*) FROM tbl_conceptmetadata WHERE conceptId=%lld)",
            (long long)c, (long long)c);
        long long n = -1;
        int q = sql ? db_scalar(appdb, sql, &n) : -1;
        sqlite3_free(sql);
        if (q == 0 && n == 0) return (long long)c;
    }
    return -1;
}

static int process_ps4_pkg(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *tid,
                           const char *pkgpath, int internal) {
    Ps4Pkg p;
    if (ps4_pkg_open(&p, pkgpath) != 0) {
        LOG("%s: not a supported PS4 fPKG (%s) - skipped\n", tid, p.error);
        return R_SKIPPED;
    }
    int rc = R_SKIPPED;
    Sfo sfo;
    memset(&sfo, 0, sizeof(sfo));
    unsigned char *sfo_buf = NULL;
    TitleCtx t;
    memset(&t, 0, sizeof(t));
    snprintf(t.tid, sizeof(t.tid), "%s", tid);
    t.ps4 = 1; t.folder = 0; t.image = 0; t.internal = internal;
    t.size = (p.pkg_size > 0 && p.pkg_size < (1ULL << 50)) ? p.pkg_size : p.size;
    snprintf(t.source, sizeof(t.source), "%s/%s", internal ? USER_APP_BASE : APP_BASE, tid);
    if (p.content_type != 0x1a) {
        LOG("%s: skip PS4 content type 0x%x (not a PS4 game package)\n", tid, p.content_type);
        goto done;
    }
    const Ps4Entry *sfo_e = ps4_find(&p, 0x1000);
    if (!sfo_e || !sfo_e->size || sfo_e->size > 65536 || (sfo_e->flags1 & 0x80000000u) != 0) {
        LOG("%s: param.sfo missing, encrypted or too large\n", tid);
        goto done;
    }
    sfo_buf = malloc(sfo_e->size);
    if (!sfo_buf || ps4_read_entry(&p, sfo_e, sfo_buf, sfo_e->size) != 0) {
        LOG("%s: cannot read param.sfo\n", tid);
        rc = R_FAILED;
        goto done;
    }
    if (sfo_parse(sfo_buf, sfo_e->size, &sfo) != 0) {
        LOG("%s: param.sfo is not a valid PSF file\n", tid);
        goto done;
    }
    {
        const char *s_tid = sfo_str(&sfo, "TITLE_ID");
        const char *s_cid = sfo_str(&sfo, "CONTENT_ID");
        if (!s_tid || strcmp(s_tid, tid) != 0) {
            LOG("%s: param.sfo TITLE_ID mismatch - skipped\n", tid);
            goto done;
        }
        if (!s_cid || strncmp(s_cid, p.content_id, 36) != 0) {
            LOG("%s: param.sfo CONTENT_ID does not match the package header - skipped\n", tid);
            goto done;
        }
    }
    if (fill_ctx_from_sfo(&t, &sfo) != 0) goto done;
    int exists = title_in_db(appdb, tid);
    if (exists < 0) { rc = R_FAILED; goto done; }
    if (exists) {
        LOG("%s: already registered - skipped\n", tid);
        goto done;
    }
    t.concept_id = gen_ps4_concept_id(appdb, tid);
    if (t.concept_id <= 0) { LOG("%s: cannot allocate a concept id\n", tid); rc = R_FAILED; goto done; }
    snprintf(t.local_concept_id, sizeof(t.local_concept_id), "cid:scp:%016llx", (unsigned long long)t.concept_id);
    {
        const Ps4Entry *ci = ps4_find(&p, 0x1260);
        t.has_changeinfo = (ci && ci->size && (ci->flags1 & 0x80000000u) == 0) ? 1 : 0;
    }
    LOG("%s: restoring %s PS4 package from %s (%llu bytes)\n", tid, internal ? "internal" : "M.2",
        pkgpath, (unsigned long long)t.size);
    stage_ps4(&t, &p);
    rc = (commit_title(appdb, infodb, schema, &t) == 0) ? R_RESTORED : R_FAILED;
done:
    free_ctx_titles(&t);
    free(sfo_buf);
    ps4_pkg_close(&p);
    return rc;
}

static int process_pkg(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *tid, int internal) {
    char pkgpath[512];
    snprintf(pkgpath, sizeof(pkgpath), "%s/%s/app.pkg", internal ? USER_APP_BASE : APP_BASE, tid);
    struct stat sb;
    if (stat(pkgpath, &sb) != 0 || sb.st_size <= 0) return R_SKIPPED;

    /* PS4 packages start with \x7fCNT at 0x00, PS5 fPKGs with \x7fFIH */
    {
        unsigned char magic[4];
        FILE *mf = fopen(pkgpath, "rb");
        if (!mf) { LOG("%s: cannot open app.pkg\n", tid); return R_FAILED; }
        size_t mn = fread(magic, 1, 4, mf);
        fclose(mf);
        if (mn == 4 && !memcmp(magic, "\x7f" "CNT", 4))
            return process_ps4_pkg(appdb, infodb, schema, tid, pkgpath, internal);
    }

    Package p;
    memset(&p, 0, sizeof(p));
    p.file = fopen(pkgpath, "rb");
    if (!p.file) { LOG("%s: cannot open app.pkg\n", tid); return R_FAILED; }
    fseeko(p.file, 0, SEEK_END);
    p.size = (uint64_t)ftello(p.file);
    if (!pkg_parse(&p)) {
        LOG("%s: not a supported PS5 fPKG (%s) - skipped\n", tid, p.error);
        fclose(p.file);
        return R_SKIPPED;
    }
    /* FIH header at 0x00 -> CNT header at base (0x58, LE64); content_type/flags at 0x74/0x78 (BE) */
    unsigned char fih[256], cnt[0x80];
    uint64_t cnt_base = 0;
    if (!pkg_read(&p, 0, fih, sizeof(fih))) { fclose(p.file); return R_FAILED; }
    cnt_base = le64(fih + 0x58);
    if (cnt_base < sizeof(fih) || cnt_base > p.size || !pkg_read(&p, cnt_base, cnt, sizeof(cnt))) {
        LOG("%s: cannot read CNT header\n", tid);
        fclose(p.file);
        return R_SKIPPED;
    }
    uint32_t ctype = be32(cnt + 0x74);
    uint32_t cflags = be32(cnt + 0x78);
    if (ctype != 0x20 && ctype != 0x26) {
        LOG("%s: skip content type 0x%x (not a PS5 application)\n", tid, ctype);
        fclose(p.file);
        return R_SKIPPED;
    }
    if (cflags & 0x40100000u) {
        LOG("%s: skip patch package (gp) - no base game\n", tid);
        fclose(p.file);
        return R_SKIPPED;
    }
    PkgItem *param_item = NULL;
    for (unsigned i = 0; i < p.count; i++) if (!strcmp(p.items[i].name, "param.json")) { param_item = &p.items[i]; break; }
    if (!param_item || !param_item->size || param_item->size > MAX_PARAM_FILE) {
        LOG("%s: param.json missing or too large\n", tid);
        fclose(p.file);
        return R_SKIPPED;
    }
    char *ptext = malloc((size_t)param_item->size + 1);
    if (!ptext || !pkg_read(&p, param_item->offset, ptext, param_item->size)) {
        LOG("%s: cannot read param.json\n", tid);
        free(ptext); fclose(p.file);
        return R_FAILED;
    }
    ptext[param_item->size] = 0;

    TitleCtx t;
    memset(&t, 0, sizeof(t));
    snprintf(t.tid, sizeof(t.tid), "%s", tid);
    t.folder = 0; t.image = 0; t.internal = internal; t.size = p.size;
    snprintf(t.source, sizeof(t.source), "%s/%s", internal ? USER_APP_BASE : APP_BASE, tid);
    mj_val *root = NULL;
    int fill = fill_ctx_from_param(&t, ptext, &root);
    free(ptext);
    if (fill != 0) { free_ctx_titles(&t); if (root) mj_free(root); fclose(p.file); return fill > 0 ? R_SKIPPED : R_FAILED; }

    int exists = title_in_db(appdb, tid);
    if (exists < 0) { free_ctx_titles(&t); mj_free(root); fclose(p.file); return R_FAILED; }
    if (exists) {
        LOG("%s: already registered - skipped\n", tid);
        free_ctx_titles(&t); mj_free(root); fclose(p.file);
        return R_SKIPPED;
    }
    LOG("%s: restoring %s PS5 package from %s (%llu bytes)\n", tid, internal ? "internal" : "M.2",
        pkgpath, (unsigned long long)t.size);
    stage_pkg(&t, &p);
    fclose(p.file); p.file = NULL;
    int rc = commit_title(appdb, infodb, schema, &t);
    free_ctx_titles(&t);
    mj_free(root);
    return rc == 0 ? R_RESTORED : R_FAILED;
}

/* returns 1 if param.json was read+filled, 0 if not a game / skipped, -1 error */
static int try_folder(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *dir, int *restored) {
    char ppath[1024];
    snprintf(ppath, sizeof(ppath), "%s/sce_sys/param.json", dir);
    size_t plen = 0;
    char *ptext = read_whole_file(ppath, &plen);
    if (!ptext) return 0;
    /* folder games must have an executable */
    {
        char ebin[1024]; struct stat sb;
        snprintf(ebin, sizeof(ebin), "%s/eboot.bin", dir);
        if (stat(ebin, &sb) != 0 || sb.st_size <= 0) { free(ptext); return 0; }
    }
    TitleCtx t;
    memset(&t, 0, sizeof(t));
    t.folder = 1; t.image = 0;
    snprintf(t.source, sizeof(t.source), "%s", dir);
    /* the folder name does not have to be the title id - read it from param.json */
    {
        mj_val *r0 = mj_parse(ptext);
        if (!r0) { free(ptext); return 0; }
        const char *tid0 = mj_str(mj_get(r0, "titleId"));
        if (!tid0 || !title_valid(tid0)) {
            LOG("folder %.100s: no valid titleId in param.json - skipped\n", dir);
            mj_free(r0); free(ptext); return 0;
        }
        snprintf(t.tid, sizeof(t.tid), "%s", tid0);
        mj_free(r0);
    }
    mj_val *root = NULL;
    int fill = fill_ctx_from_param(&t, ptext, &root);
    free(ptext);
    if (fill != 0) { free_ctx_titles(&t); if (root) mj_free(root); return fill > 0 ? 0 : -1; }
    if (!allowlist_has(t.tid)) { free_ctx_titles(&t); mj_free(root); return 0; }

    int exists = title_in_db(appdb, t.tid);
    if (exists < 0) { free_ctx_titles(&t); mj_free(root); return -1; }
    if (exists) {
        LOG("%s: already registered - skipped (folder %s)\n", t.tid, dir);
        free_ctx_titles(&t); mj_free(root);
        return 0;
    }
    unsigned cnt = 0; unsigned long long sum = 0;
    sum_dir(dir, 0, &cnt, &sum);
    t.size = sum;
    LOG("%s: restoring folder game from %s (%llu bytes)\n", t.tid, dir, sum);
    if (stage_folder(&t, dir) != 0) {
        LOG("%s: cannot stage files from %s\n", t.tid, dir);
        free_ctx_titles(&t); mj_free(root);
        return -1;
    }
    int rc = commit_title(appdb, infodb, schema, &t);
    if (rc == 0) { write_mount_links(&t); *restored = 1; }
    free_ctx_titles(&t);
    mj_free(root);
    return rc == 0 ? 1 : -1;
}

static int try_image(Exfat *e, sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *imgpath, int *restored) {
    /* find sce_sys directory in the image root */
    ExList rootl = { NULL, 0, 0 };
    rootl.ents = malloc(sizeof(ExEnt) * MAX_EXENT);
    rootl.cap = MAX_EXENT;
    if (!rootl.ents) return -1;
    rootl.n = 0;
    if (exfat_iter_dir(e, e->root_cluster, ex_list_cb, &rootl) != 0) { free(rootl.ents); return -1; }
    ExEnt *sce = NULL;
    for (int i = 0; i < rootl.n; i++) {
        if (rootl.ents[i].is_dir && name_ieq(rootl.ents[i].name, "sce_sys")) { sce = &rootl.ents[i]; break; }
    }
    if (!sce) { LOG("image %.120s: no /sce_sys at root - skipped\n", imgpath); free(rootl.ents); return 0; }

    ExList l = { NULL, 0, 0 };
    l.ents = malloc(sizeof(ExEnt) * MAX_EXENT);
    l.cap = MAX_EXENT;
    if (!l.ents) { free(rootl.ents); return -1; }
    l.n = 0;
    if (exfat_iter_dir(e, sce->fc, ex_list_cb, &l) != 0) { free(l.ents); free(rootl.ents); return -1; }
    ExEnt *pi = NULL;
    for (int i = 0; i < l.n; i++) if (!l.ents[i].is_dir && name_ieq(l.ents[i].name, "param.json")) { pi = &l.ents[i]; break; }
    if (!pi || pi->size == 0 || pi->size > MAX_PARAM_FILE) {
        LOG("image %.120s: no param.json in sce_sys - skipped\n", imgpath);
        free(l.ents); free(rootl.ents);
        return 0;
    }
    MemSink ms;
    memset(&ms, 0, sizeof(ms));
    if (exfat_read_file(e, pi->fc, pi->size, pi->flags, mem_sink_cb, &ms) != 0 || !ms.buf) {
        LOG("image %.120s: cannot read param.json\n", imgpath);
        free(ms.buf); free(l.ents); free(rootl.ents);
        return -1;
    }
    ms.buf[ms.len] = 0;

    mj_val *root = mj_parse((const char *)ms.buf);
    free(ms.buf);
    if (!root) { LOG("image %.120s: param.json invalid\n", imgpath); free(l.ents); free(rootl.ents); return 0; }
    const char *tid = mj_str(mj_get(root, "titleId"));
    if (!tid || !title_valid(tid)) {
        LOG("image %.120s: param.json has no valid titleId - skipped\n", imgpath);
        mj_free(root); free(l.ents); free(rootl.ents);
        return 0;
    }
    if (!allowlist_has(tid)) { mj_free(root); free(l.ents); free(rootl.ents); return 0; }

    TitleCtx t;
    memset(&t, 0, sizeof(t));
    snprintf(t.tid, sizeof(t.tid), "%s", tid);
    t.folder = 1; t.image = 1;
    snprintf(t.source, sizeof(t.source), "%s", imgpath);
    {   /* reuse fill_ctx_from_param with a synthetic text: need param text again; dump root */
        char *pt = json_dump_alloc(root);
        mj_free(root);
        root = NULL;
        if (!pt) { free(l.ents); free(rootl.ents); return -1; }
        int fill = fill_ctx_from_param(&t, pt, &root);
        free(pt);
        if (fill != 0) { free_ctx_titles(&t); if (root) mj_free(root); free(l.ents); free(rootl.ents); return fill > 0 ? 0 : -1; }
    }

    int exists = title_in_db(appdb, t.tid);
    if (exists < 0) { free_ctx_titles(&t); mj_free(root); free(l.ents); free(rootl.ents); return -1; }
    if (exists) {
        LOG("%s: already registered - skipped (image %.100s)\n", t.tid, imgpath);
        free_ctx_titles(&t); mj_free(root); free(l.ents); free(rootl.ents);
        return 0;
    }
    unsigned cnt = 0; unsigned long long sum = 0;
    exfat_sum_dir(e, e->root_cluster, 0, &cnt, &sum);
    t.size = sum;
    LOG("%s: restoring exFAT image %.120s (%llu bytes, %u files)\n", t.tid, imgpath, sum, cnt);
    int nmeta = ex_stage_entries(e, sce->fc, &t);
    if (nmeta < 0) {
        LOG("%s: cannot extract metadata from image\n", t.tid);
        free_ctx_titles(&t); mj_free(root); free(l.ents); free(rootl.ents);
        return -1;
    }
    LOG("%s: staged %d metadata files from image\n", t.tid, nmeta);
    int rc = commit_title(appdb, infodb, schema, &t);
    if (rc == 0) { write_mount_links(&t); *restored = 1; }
    free_ctx_titles(&t);
    mj_free(root); free(l.ents); free(rootl.ents);
    return rc == 0 ? 1 : -1;
}

/* ------------------------------------------------------------------ */
/* folder / image scan                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    sqlite3 *appdb, *infodb;
    const Schema *schema;
    int restored, skipped, failed;
} ScanState;

static int allowlist_has(const char *tid);

/* Walk a directory up to 2 levels deep: folder games (dir/sce_sys/param.json + eboot.bin)
 * and .exfat images are detected and restored. */
static void scan_entries(ScanState *s, const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    /* collect names first so we can call try_folder/… safely while iterating */
    char (*names)[256] = NULL;
    int n = 0, cap = 64;
    names = malloc(sizeof(*names) * cap);
    if (!names) { closedir(d); return; }
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (n >= 4096) break;
        if (n >= cap) {
            int ncap = cap * 2;
            char (*nn)[256] = realloc(names, sizeof(*names) * ncap);
            if (!nn) break;
            names = nn; cap = ncap;
        }
        snprintf(names[n], 256, "%s", de->d_name);
        n++;
    }
    closedir(d);

    for (int i = 0; i < n; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        struct stat sb;
        if (lstat(path, &sb) != 0) continue;
        if (S_ISREG(sb.st_mode)) {
            if (ends_with_ci(names[i], ".exfat")) {
                Exfat e;
                if (exfat_open(&e, path) != 0) { continue; }
                /* check param title id early to use allowlist / dedupe */
                int r = try_image(&e, s->appdb, s->infodb, s->schema, path, &(int){0});
                exfat_close(&e);
                if (r > 0) s->restored++;
                else if (r < 0) s->failed++;
            }
        }
    }
    /* folder games: check subdirectories at this level (depth 0..2) */
    if (depth < 2) {
        for (int i = 0; i < n; i++) {
            char path[1024];
            snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
            struct stat sb;
            if (lstat(path, &sb) != 0 || !S_ISDIR(sb.st_mode)) continue;
            if (!strcmp(names[i], "ps5upload") || !strcmp(names[i], "lost+found") ||
                !strcmp(names[i], "System Volume Information") || !strcmp(names[i], "$RECYCLE.BIN")) continue;
            char pj[1024];
            snprintf(pj, sizeof(pj), "%s/sce_sys/param.json", path);
            struct stat ps;
            int is_game = (stat(pj, &ps) == 0 && S_ISREG(ps.st_mode));
            if (is_game) {
                /* need title id for allowlist; try_folder handles registry & dedupe */
                int restored = 0;
                int r = try_folder(s->appdb, s->infodb, s->schema, path, &restored);
                if (restored) { s->restored++; continue; }
                if (r < 0) s->failed++;
                else s->skipped++;
                continue; /* don't descend into a game folder */
            }
            /* folder named as title id with pkg? that's handled separately; descend */
            scan_entries(s, path, depth + 1);
        }
    }
    free(names);
}

/* ------------------------------------------------------------------ */
/* allowlist                                                           */
/* ------------------------------------------------------------------ */

#define MAX_ALLOW 256
static char g_allow[MAX_ALLOW][16];
static int g_allow_n = 0;

static int load_allowlist(void) {
    g_allow_n = 0;
    FILE *f = fopen(ALLOWLIST, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[128];
    int bad = 0;
    for (;;) {
        int c;
        size_t n = 0;
        while ((c = fgetc(f)) != EOF && c != '\n') {
            if (!c || n >= sizeof(line)-1) { bad = 1; break; }
            line[n++] = (char)c;
        }
        if (bad || (!n && c == EOF)) break;
        line[n] = 0;
        char *p = line + strspn(line, " \t");
        while (n && strchr(" \t\r", line[n-1])) line[--n] = 0;
        if (!*p || *p == '#') continue;
        if (g_allow_n >= MAX_ALLOW || strlen(p) != 9 || !title_valid(p)) {
            bad = 1;
            break;
        }
        memcpy(g_allow[g_allow_n++], p, 10);
    }
    if (ferror(f)) bad = 1;
    if (fclose(f) || bad || !g_allow_n) return -1;
    LOG("allowlist: %d title(s)\n", g_allow_n);
    return 0;
}

static int allowlist_has(const char *tid) {
    if (g_allow_n == 0) return 1;
    for (int i = 0; i < g_allow_n; i++) if (!strcmp(g_allow[i], tid)) return 1;
    return 0;
}

/* Scan a user/app directory for <TITLE>/app.pkg packages. Internal SSD first: /user/app also
 * holds folder/exFAT registrations (no app.pkg), which are skipped here and left to the folder
 * scan, and legacy read-only nullfs aliases, which are left to the M.2 scan. */
static void scan_pkg_dir(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *base,
                         int internal, int *restored, int *skipped, int *failed) {
    DIR *d = opendir(base);
    if (!d) {
        LOG("note: %s not present (no %s fPKGs scanned)\n", base, internal ? "internal SSD" : "M.2");
        return;
    }
    int candidates = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.' || !title_valid(name) || !allowlist_has(name)) continue;
        if (internal) {
            char dir[512], pkg[600];
            struct stat dsb, psb;
            snprintf(dir, sizeof(dir), "%s/%s", base, name);
            if (lstat(dir, &dsb) != 0 || !S_ISDIR(dsb.st_mode)) continue;
            if (is_nullfs_mount(dir)) continue;
            snprintf(pkg, sizeof(pkg), "%s/app.pkg", dir);
            if (stat(pkg, &psb) != 0 || !S_ISREG(psb.st_mode) || psb.st_size <= 0) continue;
            candidates++;
        }
        int r = process_pkg(appdb, infodb, schema, name, internal);
        if (r == R_RESTORED) (*restored)++;
        else if (r == R_FAILED) (*failed)++;
        else (*skipped)++;
    }
    closedir(d);
    if (internal) LOG("internal SSD: scanned %s (%d package folder(s))\n", base, candidates);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(void) {
    kernel_set_ucred_authid(-1, 0x4800000000000006ULL);
    LOG("ps5-db-restore: scanning internal SSD %s + M.2 %s + folders + .exfat images\n",
        USER_APP_BASE, APP_BASE);

    char bdir[256], bapp[320], binf[320];
    long long now = (long long)time(NULL);
    snprintf(bdir, sizeof(bdir), "%s/backup-dbr-%lld", BACKUP_BASE, now);
    if (mkpath(bdir) != 0) { LOG("cannot create backup dir %s\n", bdir); return 1; }
    g_logf = fopen(BACKUP_BASE "/dbr_last_run.log", "w");
    LOG("ps5-db-restore: run log -> %s/dbr_last_run.log\n", BACKUP_BASE);
    {
        uint32_t fw = kernel_get_fw_version();
        unsigned major = (((fw >> 28) & 0xf) * 10) + ((fw >> 24) & 0xf);
        unsigned minor = (((fw >> 20) & 0xf) * 10) + ((fw >> 16) & 0xf);
        int supported = firmware_supported(fw);
        LOG("ps5-db-restore: firmware %u.%02u (0x%08x) - %s\n", major, minor, (unsigned)fw,
            supported ? "supported (13.60-14.42)" : "UNSUPPORTED");
        if (!supported) {
            LOG("unsupported firmware; supported range is 13.60-14.42 - aborting before changes\n");
            if (g_logf) fclose(g_logf);
            return 1;
        }
    }
    if (load_allowlist() != 0) {
        LOG("Cannot use title list (empty, malformed, too long or unreadable); aborting before changes\n");
        if (g_logf) fclose(g_logf);
        return 1;
    }
    snprintf(bapp, sizeof(bapp), "%s/app.db", bdir);
    snprintf(binf, sizeof(binf), "%s/appinfo.db", bdir);
    if (copy_file(APP_DB, bapp) != 0 || copy_file(APPINFO_DB, binf) != 0) {
        LOG("backup failed - nothing changed\n");
        return 1;
    }
    LOG("backup -> %s\n", bdir);

    sqlite3 *appdb = NULL, *infodb = NULL;
    if (sqlite3_open_v2(APP_DB, &appdb, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        LOG("cannot open app.db: %s\n", appdb ? sqlite3_errmsg(appdb) : "?");
        if (appdb) sqlite3_close(appdb);
        return 1;
    }
    sqlite3_busy_timeout(appdb, 8000);
    if (db_exec(appdb, "ATTACH DATABASE '" APPINFO_DB "' AS info") != 0) {
        sqlite3_close(appdb);
        return 1;
    }
    infodb = appdb; /* alias, never close separately */

    Schema schema;
    if (discover_schema(appdb, &schema) != 0) {
        LOG("unexpected database layout - aborting\n");
        sqlite3_close(appdb); 
        return 1;
    }

    int restored = 0, skipped = 0, failed = 0;

    /* ---- 1) fPKGs: internal SSD first (wins if a title exists in both places), then M.2 ---- */
    scan_pkg_dir(appdb, infodb, &schema, USER_APP_BASE, 1, &restored, &skipped, &failed);
    scan_pkg_dir(appdb, infodb, &schema, APP_BASE, 0, &restored, &skipped, &failed);

    /* ---- 2) folder games + .exfat images ---- */
    static const char *const SCAN_ROOTS[] = {
        "/mnt/ext1/homebrew", "/mnt/ext1/etaHEN/games", "/mnt/ext1",
        "/data/homebrew", "/data/etaHEN/games",
        "/mnt/ext0/homebrew", "/mnt/ext0/etaHEN/games", "/mnt/ext0",
        "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3",
        "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    };
    ScanState st;
    memset(&st, 0, sizeof(st));
    st.appdb = appdb; st.infodb = infodb; st.schema = &schema;
    for (unsigned i = 0; i < sizeof(SCAN_ROOTS) / sizeof(SCAN_ROOTS[0]); i++) {
        struct stat sb;
        if (stat(SCAN_ROOTS[i], &sb) != 0 || !S_ISDIR(sb.st_mode)) continue;
        scan_entries(&st, SCAN_ROOTS[i], 0);
    }
    restored += st.restored;
    skipped += st.skipped;
    failed += st.failed;

    sqlite3_close(appdb);
    
    LOG("done: restored=%d skipped=%d failed=%d (backup: %s)\n", restored, skipped, failed, bdir);
    if (g_logf) { fclose(g_logf); g_logf = NULL; }
    return failed ? 2 : 0;
}
