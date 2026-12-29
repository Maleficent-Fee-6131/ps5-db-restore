/* fpkg-db-restore — rebuild missing PS5 fPKG entries in app.db / appinfo.db.
 *
 * Scans /mnt/ext1/user/app/<TITLE>/app.pkg (M.2 extended-storage fPKGs), extracts the
 * XMB metadata from the package header (param.json, icons, PlayGo/trophy files) into
 *   /user/appmeta/<TITLE>/ and /system_data/priv/appmeta/<TITLE>/
 * and inserts the rows Sony's launcher expects for a title installed as a package on
 * M.2 extended storage (contentLocation=0, metaDataPath=/user/appmeta/<TITLE>,
 * appinfo metaDataId 'prior:internal:1', conceptmetadata contentLocation=1, ...).
 *
 * Backups of both databases are written to /data/ps5upload/dbcopy/backup-fdbr-<epoch>/
 * before anything is changed. Existing titles are never touched (idempotent).
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>
#include <ps5/kernel.h>

#include "pkg_reader.h"
#include "mini_json.h"

extern int klog_printf(const char *fmt, ...);
#define LOG(...) klog_printf("[FDBR] " __VA_ARGS__)

#define APP_BASE      "/mnt/ext1/user/app"
#define APPMETA_BASE  "/user/appmeta"
#define SYSMETA_BASE  "/system_data/priv/appmeta"
#define APP_DB        "/system_data/priv/mms/app.db"
#define APPINFO_DB    "/system_data/priv/mms/appinfo.db"
#define BACKUP_BASE   "/data/ps5upload/dbcopy"
#define ALLOWLIST     "/data/ps5upload/fpkg_db_restore_titles.txt"

/* ------------------------------------------------------------------ */
/* file helpers                                                        */
/* ------------------------------------------------------------------ */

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

/* Write one package item (metadata file) to dest. Returns 0 on success. */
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
/* sqlite helpers                                                      */
/* ------------------------------------------------------------------ */

static void db_err(sqlite3 *db, const char *what, const char *sql) {
    LOG("%s failed: %s\n", what, db ? sqlite3_errmsg(db) : "?");
    if (sql) {
        char tmp[160];
        snprintf(tmp, sizeof(tmp), "  sql: %.150s\n", sql);
        klog_printf("[FDBR] %s", tmp);
    }
}

/* Exec a sqlite3_mprintf()'d string; frees it. Returns 0 on success. */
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
    if (rc != SQLITE_OK) { db_err(db, "exec", sql); sqlite3_free(err); return -1; }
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

static int db_integrity(sqlite3 *db, char out[64]) {
    sqlite3_stmt *st = NULL;
    snprintf(out, 64, "(no result)");
    if (sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        snprintf(out, 64, "%s", t ? t : "?");
    } else snprintf(out, 64, "(no row)");
    sqlite3_finalize(st);
    return 0;
}

/* ------------------------------------------------------------------ */
/* schema discovery (table suffixes are per-console hashes)            */
/* ------------------------------------------------------------------ */

typedef struct {
    char icon_tbl[3][96];   int n_icon;
    char cicon_tbl[3][96];  int n_cicon;
    char group_tbl[96];
} Schema;

static int collect_tables(sqlite3 *db, const char *like, char out[][96], int max) {
    char *sql = sqlite3_mprintf(
        "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE %Q ORDER BY name", like);
    if (!sql) return -1;
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        LOG("schema query failed: %s\n", sqlite3_errmsg(db));
        sqlite3_free(sql);
        return -1;
    }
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
    s->n_icon = collect_tables(db, "tbl_iconinfo_%", s->icon_tbl, 3);
    if (s->n_icon != 3) { LOG("expected 3 tbl_iconinfo_* tables, found %d\n", s->n_icon); return -1; }
    s->n_cicon = collect_tables(db, "tbl_concepticoninfo_%", s->cicon_tbl, 3);
    if (s->n_cicon != 3) { LOG("expected 3 tbl_concepticoninfo_* tables, found %d\n", s->n_cicon); return -1; }
    char groups[8][96];
    int ng = collect_tables(db, "tbl_group_%", groups, 8);
    if (ng <= 0) { LOG("no tbl_group_* table found\n"); return -1; }
    s->group_tbl[0] = 0;
    for (int i = 0; i < ng; i++) {
        char *sql = sqlite3_mprintf("SELECT count(*) FROM \"%s\" WHERE groupName='MyHome'", groups[i]);
        long long c = -1;
        if (sql && db_scalar(db, sql, &c) == 0 && c > 0) {
            snprintf(s->group_tbl, sizeof(s->group_tbl), "%s", groups[i]);
        }
        sqlite3_free(sql);
        if (s->group_tbl[0]) break;
    }
    if (!s->group_tbl[0]) snprintf(s->group_tbl, sizeof(s->group_tbl), "%s", groups[0]);
    LOG("schema: icon=%s,%s,%s group=%s\n", s->icon_tbl[0], s->icon_tbl[1], s->icon_tbl[2], s->group_tbl);
    return 0;
}

/* ------------------------------------------------------------------ */
/* title context                                                       */
/* ------------------------------------------------------------------ */

static const char *const LANG[31] = {
    "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR",
    "zh-Hant", "zh-Hans", "fi-FI", "sv-SE", "da-DK", "no-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR",
    "es-419", "ar-AE", "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID", "uk-UA"
};

typedef struct {
    char tid[16];
    char pkgpath[512];
    unsigned long long pkg_size;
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
    long long new_access, app_u1, app_u2, app_u3, new_sync, concept_sync;
    long long icon_idx[3];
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

/* ------------------------------------------------------------------ */
/* key/value sets + JSON blob builders                                 */
/* ------------------------------------------------------------------ */

#define MAXKV 130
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
    kv_i(k, "#_access_index", t->new_access);
    kv_i(k, "#_access_index_1b651ec6", t->app_u1);
    kv_i(k, "#_access_index_1b651ec7", t->app_u2);
    kv_i(k, "#_access_index_1b651ec8", t->app_u3);
    kv_i(k, "#_contents_status", 0);
    kv_s(k, "#_ctime", t->nows);
    kv_s(k, "#_install_time", t->nows);
    kv_s(k, "#_last_access_time", t->nows);
    kv_s(k, "#_last_access_time_1b651ec6", t->nows);
    kv_s(k, "#_last_access_time_1b651ec7", t->nows);
    kv_s(k, "#_last_access_time_1b651ec8", t->nows);
    kv_s(k, "#_mtime", t->mtime_s);
    kv_s(k, "#_promote_time", t->nows);
    kv_i(k, "#_size", (long long)t->pkg_size);
    kv_i(k, "#_size_app_only", (long long)t->pkg_size);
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
    kv_s(k, "METADATA_ID", "prior:internal:1");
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
    kv_i(k, "_m2_device_id", 1);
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
    kv_i(k, "_size_other_hdd", t->size_other);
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
    kv_i(k, "total_size", (long long)t->pkg_size);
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
/* SQL templates (M.2 package install pattern, verified on FW 14.42)   */
/* ------------------------------------------------------------------ */

static const char *SQL_CONTENTINFO =
    "INSERT INTO tbl_contentinfo (titleId,contentId,titleName,metaDataPath,lastAccessTime,contentStatus,"
    "contentLocation,sortPriority,pathInfo,lastAccessIndex,dispLocation,uninstallable,pathInfo2,size,"
    "promoteTime,installTime,viewCategory,hddLocation,externalHddAppStatus,mTime,sizeOtherHdd,appFormatType,"
    "categoryType,pprAttribute3,pprAttribute4,attributeInternal,conceptId,localConceptId,pprDeeplinkUri,"
    "pprHubAppUri,platform,installStatus,icon0Info,pic0Info,discStatus,isTitleDiscInserted,pprAgeLevel,appType,"
    "primaryTitleSort,appinfoContentType,contentBadgeType,is3rdPartyVideoApp,packageLocation,AppInfoJson) "
    "VALUES (%Q,%Q,%Q,%Q,%Q,0,0,100,0,%lld,138,1,0,%lld,%Q,%Q,'game',0,0,%Q,%lld,1,%d,%lld,%lld,0,%lld,%Q,"
    "%Q,%Q,0,0,%Q,%Q,0,0,%Q,1,197637,1,%d,0,1,%Q)";

static const char *SQL_CONCEPTMETA =
    "INSERT INTO tbl_conceptmetadata (localConceptId,conceptId,conceptName,metaDataPath,lastAccessTime,"
    "lastAccessIndex,sortPriority,pathInfo,pathInfo2,dispLocation,totalSize,hddLocation,externalHddAppStatus,"
    "contentLocation,installStatus,pprDeeplinkUri,pprHubAppUri,icon0Info,pic0Info,minimumAge,spaceType,"
    "classicGamePlatform,scpDataStored,mergedOperationCapability,mergedContentsStatus,mergedPromoteTime,"
    "mergedInstallTime,mergedAppInfoContentType,ConceptInfoJson) "
    "VALUES (%Q,%lld,%Q,%Q,%Q,%lld,100,0,0,138,%lld,1,1,1,66049,%Q,%Q,%Q,%Q,0,0,0,0,2,1,%Q,%Q,2,%Q)";

static const char *SQL_ICONINFO =
    "INSERT INTO %s (titleId,titleName,localConceptId,conceptId,lastAccessTime,lastAccessIndex,"
    "recentActivityDatePlayedOrInstalled,installedDate,installStatus,dispLocation,visible,externalLaunchFlag,"
    "psNowFlag,deeplinkUri,hubAppUri,platform,appDrmType,betaFlag,contentBadgeType,isVr,primaryTitleSort,"
    "discStatus,lastLaunchMethod,contentId,entEntitlement,entFreePsPlusContent,entActiveFlag,entHidden) "
    "VALUES (%Q,%Q,%Q,%lld,%Q,%lld,%Q,%Q,2,138,1,%d,0,%Q,%Q,0,5,0,%d,0,4295164933,0,0,%Q,0,0,0,0)";

static const char *SQL_CONCEPTICONINFO =
    "INSERT INTO %s (localConceptId,validFlag,conceptId,conceptName,lastAccessIndex,totalPlayedTime,"
    "primaryTitleId,primaryTitleName,primaryTitlePlatform,lastInteractedTime,dispLocation,filterTypeEntitlement,"
    "totalEstimatedSize,promoteTime,psNowFlag,deeplinkUri,hubAppUri,metaDataPath,icon0Info,pic0Info,"
    "classicGamePlatform,minimumAge,genreFlags,spaceType) "
    "VALUES (%Q,1,%lld,%Q,%lld,0,%Q,%Q,0,%Q,1162,0,0,%Q,0,%Q,%Q,%Q,%Q,%Q,0,0,0,0)";

/* ------------------------------------------------------------------ */
/* per-title restore                                                   */
/* ------------------------------------------------------------------ */

enum { R_RESTORED = 1, R_SKIPPED = 0, R_FAILED = -1 };

static int process_title(sqlite3 *appdb, sqlite3 *infodb, const Schema *schema, const char *tid) {
    TitleCtx t;
    memset(&t, 0, sizeof(t));
    snprintf(t.tid, sizeof(t.tid), "%s", tid);
    snprintf(t.pkgpath, sizeof(t.pkgpath), "%s/%s/app.pkg", APP_BASE, tid);

    struct stat sb;
    if (stat(t.pkgpath, &sb) != 0 || sb.st_size <= 0) return R_SKIPPED; /* no package here */

    Package p;
    memset(&p, 0, sizeof(p));
    p.file = fopen(t.pkgpath, "rb");
    if (!p.file) { LOG("%s: cannot open app.pkg\n", tid); return R_FAILED; }
    fseeko(p.file, 0, SEEK_END);
    t.pkg_size = (unsigned long long)ftello(p.file);
    p.size = t.pkg_size;
    if (!pkg_parse(&p)) {
        LOG("%s: not a supported PS5 fPKG (%s) - skipped\n", tid, p.error);
        fclose(p.file);
        return R_SKIPPED;
    }

    /* FIH header at 0x00 -> CNT ("container") header at base (0x58, LE64).
     * content_type / content_flags live at 0x74 / 0x78 of the CNT header (big endian). */
    unsigned char fih[256], cnt[0x80];
    if (!pkg_read(&p, 0, fih, sizeof(fih))) { fclose(p.file); return R_FAILED; }
    uint64_t cnt_base = le64(fih + 0x58);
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
    for (unsigned i = 0; i < p.count; i++) {
        if (!strcmp(p.items[i].name, "param.json")) { param_item = &p.items[i]; break; }
    }
    if (!param_item || !param_item->size || param_item->size > 2u * 1024u * 1024u) {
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
    mj_val *root = mj_parse(ptext);
    free(ptext);
    if (!root) { LOG("%s: param.json is not valid JSON\n", tid); fclose(p.file); return R_SKIPPED; }

    /* already registered? */
    {
        char *sql = sqlite3_mprintf("SELECT count(*) FROM tbl_contentinfo WHERE titleId=%Q", tid);
        long long n = 0;
        int ok = sql ? db_scalar(appdb, sql, &n) : -1;
        sqlite3_free(sql);
        if (ok != 0) { mj_free(root); fclose(p.file); return R_FAILED; }
        if (n > 0) {
            LOG("%s: already registered - skipped\n", tid);
            mj_free(root); fclose(p.file);
            return R_SKIPPED;
        }
    }

    /* ---- read values from param.json ---- */
    const char *s_title_id = mj_str(mj_get(root, "titleId"));
    const char *s_content_id = mj_str(mj_get(root, "contentId"));
    const char *s_content_ver = mj_str(mj_get(root, "contentVersion"));
    if (!s_title_id || strcmp(s_title_id, tid) != 0 || !s_content_id || !*s_content_id || !s_content_ver) {
        LOG("%s: param.json titleId/contentId mismatch - skipped\n", tid);
        mj_free(root); fclose(p.file);
        return R_SKIPPED;
    }
    snprintf(t.content_id, sizeof(t.content_id), "%s", s_content_id);
    snprintf(t.content_ver, sizeof(t.content_ver), "%s", s_content_ver);
    t.concept_id = mj_int(mj_get(root, "conceptId"), 0);
    t.attr = mj_int(mj_get(root, "attribute"), 0);
    t.attr2 = mj_int(mj_get(root, "attribute2"), 0);
    t.attr3 = mj_int(mj_get(root, "attribute3"), 0) << 16;
    t.attr4 = mj_int(mj_get(root, "attribute4"), 0) << 16;
    t.dds = mj_int(mj_get(root, "downloadDataSize"), 0);
    t.cat_type = mj_int(mj_get(root, "applicationCategoryType"), 0);
    t.badge = mj_int(mj_get(root, "contentBadgeType"), 1);
    if (t.concept_id <= 0) { LOG("%s: no usable conceptId - skipped\n", tid); mj_free(root); fclose(p.file); return R_SKIPPED; }

    const mj_val *age = mj_get(root, "ageLevel");
    if (age && age->type == MJ_OBJ) {
        t.parental = mj_int(mj_get(age, "default"), 0);
        char *j = json_dump_alloc(age);
        snprintf(t.age_json, sizeof(t.age_json), "%s", j ? j : "{\"default\":0}");
        free(j);
    } else {
        t.parental = 0;
        snprintf(t.age_json, sizeof(t.age_json), "{\"default\":0}");
    }
    const mj_val *gi = mj_get(root, "gameIntent");
    if (gi && gi->type == MJ_OBJ) {
        char *j = json_dump_alloc(gi);
        snprintf(t.game_intent, sizeof(t.game_intent), "%s", j ? j : "{}");
        free(j);
    } else snprintf(t.game_intent, sizeof(t.game_intent), "{}");
    const mj_val *pt = mj_get(root, "pubtools");
    const char *tv = pt ? mj_str(mj_get(pt, "toolVersion")) : NULL;
    snprintf(t.pubtool, sizeof(t.pubtool), "%s", (tv && *tv) ? tv : "0.00");
    const char *sdk = mj_str(mj_get(root, "sdkVersion"));
    snprintf(t.sdk, sizeof(t.sdk), "%s", (sdk && *sdk) ? sdk : "0x0000000000000000");
    const char *req = mj_str(mj_get(root, "requiredSystemSoftwareVersion"));
    t.sysver = (long long)strtoull((req && *req) ? req : "0x0", NULL, 16);

    const mj_val *lp = mj_get(root, "localizedParameters");
    const char *def = lp ? mj_str(mj_get(lp, "defaultLanguage")) : NULL;
    if (!def || !*def) def = "en-US";
    const char *tn = lp ? title_name_for_lang(lp, def, def) : NULL;
    snprintf(t.title, sizeof(t.title), "%s", (tn && *tn) ? tn : tid);
    for (int i = 0; i < 31; i++) {
        if (i == 10 || i == 11) continue;
        const char *n = lp ? title_name_for_lang(lp, LANG[i], def) : NULL;
        t.title_by_idx[i] = strdup((n && *n) ? n : t.title);
    }

    snprintf(t.local_concept_id, sizeof(t.local_concept_id), "cid:scp:%016llx", (unsigned long long)t.concept_id);
    snprintf(t.dl, sizeof(t.dl), "psgm:play?id=%s", tid);
    snprintf(t.hub, sizeof(t.hub), "pshome:gamehub?titleId=%s", tid);
    snprintf(t.metadata_path, sizeof(t.metadata_path), "%s/%s", APPMETA_BASE, tid);
    snprintf(t.org_path, sizeof(t.org_path), "/mnt/ext1/user/app/%s", tid);

    t.now = (long long)time(NULL);
    fmt_time(t.now, t.nows);
    fmt_time(t.now + 2, t.mtime_s);
    t.icon_ts = t.now;
    t.pic_ts = t.now + 1;
    snprintf(t.icon0, sizeof(t.icon0), "%s/icon0.png?ts=%lld", t.metadata_path, t.icon_ts);
    snprintf(t.pic0, sizeof(t.pic0), "%s/pic0.dds?ts=%lld", t.metadata_path, t.pic_ts);

    /* ---- extract metadata files ---- */
    {
        long long size_other = 0;
        int n_appmeta = 0;
        for (unsigned i = 0; i < p.count; i++) {
            PkgItem *it = &p.items[i];
            char dest[768];
            if (appmeta_item(it->name)) {
                snprintf(dest, sizeof(dest), "%s/%s/%s", APPMETA_BASE, tid, it->name);
                if (write_pkg_item(dest, &p, it) == 0) {
                    size_other += (long long)(((it->size + 65535ULL) / 65536ULL) * 65536ULL);
                    n_appmeta++;
                }
            }
            if (sysmeta_item(it->name)) {
                snprintf(dest, sizeof(dest), "%s/%s/%s", SYSMETA_BASE, tid, it->name);
                (void)write_pkg_item(dest, &p, it);
            }
        }
        size_other += 65536;
        t.size_other = size_other;
        LOG("%s: extracted %d appmeta files (sizeOtherHdd=%lld)\n", tid, n_appmeta, size_other);
    }
    fclose(p.file);
    p.file = NULL;

    /* ---- compute indexes + JSON blobs ---- */
    KVS ai, cf;
    memset(&ai, 0, sizeof(ai));
    memset(&cf, 0, sizeof(cf));
    char *ai_json = NULL, *cf_json = NULL;
    int rc = R_FAILED;

    {
        long long max_sync = 0;
        if (db_scalar(infodb, "SELECT COALESCE(MAX(CAST(val AS INTEGER)),0) FROM tbl_appinfo WHERE key='sync_index'", &max_sync) != 0) {
            LOG("%s: cannot read sync_index\n", tid);
            goto out_free;
        }
        t.new_sync = max_sync + 3;
        t.concept_sync = t.new_sync - 1;
    }

    /* ---- app.db ---- */
    if (db_exec(appdb, "BEGIN IMMEDIATE") != 0) goto out_free;

    {
        long long max_content = 0;
        if (db_scalar(appdb, "SELECT COALESCE(MAX(lastAccessIndex),0) FROM tbl_contentinfo", &max_content) != 0) goto rollback_app;
        t.new_access = max_content + 3;
        t.app_u1 = t.new_access - 2; t.app_u2 = t.new_access - 1; t.app_u3 = t.new_access;
        for (int i = 0; i < 3; i++) {
            char *sql = sqlite3_mprintf("SELECT COALESCE(MAX(lastAccessIndex),0) FROM %s", schema->icon_tbl[i]);
            long long mx = 0;
            int q = sql ? db_scalar(appdb, sql, &mx) : -1;
            sqlite3_free(sql);
            if (q != 0) goto rollback_app;
            t.icon_idx[i] = mx + 3;
        }
        char *sql = sqlite3_mprintf("SELECT COALESCE(MAX(idx),0) FROM %s", schema->group_tbl);
        long long gmax = 0;
        int q = sql ? db_scalar(appdb, sql, &gmax) : -1;
        sqlite3_free(sql);
        if (q != 0) goto rollback_app;
        t.group_idx = gmax + 1;

        build_ai_kv(&t, &ai);
        build_cf_kv(&t, &cf);
        ai_json = ai_to_json(&ai);
        cf_json = cf_to_json(&cf);
        if (!ai_json || !cf_json) { LOG("%s: out of memory\n", tid); goto rollback_app; }

        /* stale leftovers for this title (e.g. from an interrupted earlier run) */
        if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM tbl_contentinfo WHERE titleId=%Q", tid)) != 0) goto rollback_app;
        if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM tbl_conceptmetadata WHERE localConceptId=%Q", t.local_concept_id)) != 0) goto rollback_app;
        for (int i = 0; i < 3; i++) {
            if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE titleId=%Q", schema->icon_tbl[i], tid)) != 0) goto rollback_app;
            if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE localConceptId=%Q", schema->cicon_tbl[i], t.local_concept_id)) != 0) goto rollback_app;
        }
        if (db_exec_owned(appdb, sqlite3_mprintf("DELETE FROM %s WHERE itemId=%Q", schema->group_tbl, tid)) != 0) goto rollback_app;

        if (db_exec_owned(appdb, sqlite3_mprintf(SQL_CONTENTINFO,
                tid, t.content_id, t.title, t.metadata_path, t.nows,
                t.new_access, (long long)t.pkg_size, t.nows, t.nows, t.mtime_s,
                t.size_other, (int)t.cat_type, t.attr3, t.attr4, t.concept_id,
                t.local_concept_id, t.dl, t.hub, t.icon0, t.pic0,
                t.age_json, (int)t.badge, ai_json)) != 0) goto rollback_app;

        if (db_exec_owned(appdb, sqlite3_mprintf(SQL_CONCEPTMETA,
                t.local_concept_id, t.concept_id, t.title, t.metadata_path, t.nows,
                t.new_access, (long long)t.pkg_size, t.dl, t.hub, t.icon0, t.pic0, t.nows, t.nows, cf_json)) != 0) goto rollback_app;

        for (int i = 0; i < 3; i++) {
            if (db_exec_owned(appdb, sqlite3_mprintf(SQL_ICONINFO,
                    schema->icon_tbl[i], tid, t.title, t.local_concept_id, t.concept_id, t.nows, t.icon_idx[i],
                    t.nows, t.nows, (i == 0) ? 1 : 0, t.dl, t.hub, (int)t.badge, t.content_id)) != 0) goto rollback_app;
            if (db_exec_owned(appdb, sqlite3_mprintf(SQL_CONCEPTICONINFO,
                    schema->cicon_tbl[i], t.local_concept_id, t.concept_id, t.title, t.icon_idx[i],
                    tid, t.title, t.nows, t.nows, t.dl, t.hub, t.metadata_path, t.icon0, t.pic0)) != 0) goto rollback_app;
        }
        if (db_exec_owned(appdb, sqlite3_mprintf(
                "INSERT INTO %s (itemId,groupName,type,idx,lastModifiedDate) VALUES (%Q,'MyHome','title',%lld,NULL)",
                schema->group_tbl, tid, t.group_idx)) != 0) goto rollback_app;
    }
    if (db_exec(appdb, "COMMIT") != 0) goto rollback_app;
    {
        char ok[64];
        db_integrity(appdb, ok);
        LOG("%s: app.db ok (integrity=%s)\n", tid, ok);
    }
    goto appinfo_phase;

rollback_app:
    db_exec(appdb, "ROLLBACK");
    goto out_free;

appinfo_phase:
    if (db_exec(infodb, "BEGIN IMMEDIATE") != 0) goto out_free;
    {
        if (db_exec_owned(infodb, sqlite3_mprintf("DELETE FROM tbl_appinfo WHERE titleId=%Q", tid)) != 0) goto rollback_info;
        if (db_exec_owned(infodb, sqlite3_mprintf("DELETE FROM tbl_conceptinfo WHERE local_concept_id=%Q", t.local_concept_id)) != 0) goto rollback_info;

        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','#_access_index',%lld)", tid, t.new_access)) != 0) goto rollback_info;
        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','#_last_access_time',%Q)", tid, t.nows)) != 0) goto rollback_info;
        if (db_exec_owned(infodb, sqlite3_mprintf(
                "INSERT INTO tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior','_sort_priority',100)", tid)) != 0) goto rollback_info;

        for (int i = 0; i < ai.n; i++) {
            const KV *e = &ai.v[i];
            if (!strcmp(e->key, "#_access_index") || !strcmp(e->key, "#_last_access_time") || !strcmp(e->key, "_sort_priority")) continue;
            char *sql = e->is_str
                ? sqlite3_mprintf("INSERT INTO tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior:internal:1',%Q,%Q)", tid, e->key, e->s)
                : sqlite3_mprintf("INSERT INTO tbl_appinfo(titleId,metaDataId,key,val) VALUES (%Q,'prior:internal:1',%Q,%lld)", tid, e->key, e->i);
            if (db_exec_owned(infodb, sql) != 0) goto rollback_info;
        }
        for (int i = 0; i < cf.n; i++) {
            const KV *e = &cf.v[i];
            char *sql = e->is_str
                ? sqlite3_mprintf("INSERT INTO tbl_conceptinfo(local_concept_id,metadata_id,key,val) VALUES (%Q,NULL,%Q,%Q)", t.local_concept_id, e->key, e->s)
                : sqlite3_mprintf("INSERT INTO tbl_conceptinfo(local_concept_id,metadata_id,key,val) VALUES (%Q,NULL,%Q,%lld)", t.local_concept_id, e->key, e->i);
            if (db_exec_owned(infodb, sql) != 0) goto rollback_info;
        }
    }
    if (db_exec(infodb, "COMMIT") != 0) goto rollback_info;
    {
        char ok[64];
        db_integrity(infodb, ok);
        LOG("%s: appinfo.db ok (integrity=%s) - RESTORED\n", tid, ok);
    }
    rc = R_RESTORED;
    goto out_free;

rollback_info:
    db_exec(infodb, "ROLLBACK");
    goto out_free;

out_free:
    free(ai_json); free(cf_json);
    kvs_free(&ai); kvs_free(&cf);
    for (int i = 0; i < 31; i++) free(t.title_by_idx[i]);
    mj_free(root);
    if (p.file) fclose(p.file);
    return rc;
}

/* ------------------------------------------------------------------ */
/* allowlist (optional /data/ps5upload/fpkg_db_restore_titles.txt)     */
/* ------------------------------------------------------------------ */

#define MAX_ALLOW 256
static char g_allow[MAX_ALLOW][16];
static int g_allow_n = 0;

static void load_allowlist(void) {
    FILE *f = fopen(ALLOWLIST, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f) && g_allow_n < MAX_ALLOW) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        char *e = p + strlen(p);
        while (e > p && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (!*p || *p == '#') continue;
        if (strlen(p) >= 16) continue;
        snprintf(g_allow[g_allow_n++], 16, "%s", p);
    }
    fclose(f);
    if (g_allow_n) LOG("allowlist: %d title(s) from %s\n", g_allow_n, ALLOWLIST);
}

static int allowlist_has(const char *tid) {
    if (g_allow_n == 0) return 1;
    for (int i = 0; i < g_allow_n; i++) if (!strcmp(g_allow[i], tid)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(void) {
    kernel_set_ucred_authid(-1, 0x4800000000000006ULL);
    LOG("fpkg-db-restore by ps5-fpkg-db-restore: scanning %s\n", APP_BASE);

    load_allowlist();

    /* backup both databases before touching anything */
    char bdir[256], bapp[320], binf[320];
    long long now = (long long)time(NULL);
    snprintf(bdir, sizeof(bdir), "%s/backup-fdbr-%lld", BACKUP_BASE, now);
    if (mkpath(bdir) != 0) { LOG("cannot create backup dir %s\n", bdir); return 1; }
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
    if (sqlite3_open_v2(APPINFO_DB, &infodb, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        LOG("cannot open appinfo.db: %s\n", infodb ? sqlite3_errmsg(infodb) : "?");
        sqlite3_close(appdb);
        if (infodb) sqlite3_close(infodb);
        return 1;
    }
    sqlite3_busy_timeout(appdb, 8000);
    sqlite3_busy_timeout(infodb, 8000);

    Schema schema;
    if (discover_schema(appdb, &schema) != 0) {
        LOG("unexpected database layout - aborting\n");
        sqlite3_close(appdb); sqlite3_close(infodb);
        return 1;
    }

    DIR *d = opendir(APP_BASE);
    if (!d) { LOG("cannot open %s errno=%d\n", APP_BASE, errno); sqlite3_close(appdb); sqlite3_close(infodb); return 1; }

    int restored = 0, skipped = 0, failed = 0, seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.') continue;
        if (!title_valid(name)) continue;
        seen++;
        if (!allowlist_has(name)) continue;
        int r = process_title(appdb, infodb, &schema, name);
        if (r == R_RESTORED) restored++;
        else if (r == R_FAILED) failed++;
        else skipped++;
    }
    closedir(d);
    sqlite3_close(appdb);
    sqlite3_close(infodb);

    LOG("done: scanned=%d restored=%d skipped=%d failed=%d (backup: %s)\n", seen, restored, skipped, failed, bdir);
    return failed ? 2 : 0;
}
