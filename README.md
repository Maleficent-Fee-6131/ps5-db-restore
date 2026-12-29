# fpkg-db-restore

A PS5 payload that puts **fPKG games stored on M.2 extended storage back on the home screen**
after `app.db` / `appinfo.db` lost their entries (e.g. after a database rebuild / "DB neu
aufbauen"), **without re-downloading or reinstalling anything**.

It scans `/mnt/ext1/user/app/<TITLE>/app.pkg`, extracts the box metadata from the package
header, and writes the exact database rows a genuine M.2 package installation has:
`app.db` + `appinfo.db` entries in the **M.2 package pattern** (`contentLocation = 0`,
`metaDataPath = /user/appmeta/<TITLE>`, appinfo slot `prior:internal:1`, …).

> Tested on **PS5 firmware 14.42** with games installed as fPKG folders on the M.2 drive
> (`/mnt/ext1/user/app/PPSA#####/app.pkg`). Other firmware versions may have a slightly
> different table layout – backups are always written first.

---

## What it can do

- Restore missing `app.db` entries for **PS5 fPKG full games** in `/mnt/ext1/user/app/<TITLE>/app.pkg`:
  - `tbl_contentinfo`, `tbl_conceptmetadata`
  - `tbl_iconinfo_*` (3 profile tables), `tbl_concepticoninfo_*` (3 profile tables)
  - `tbl_group_*` (MyHome row so the tile shows on the home screen)
  - `AppInfoJson` and `ConceptInfoJson` blobs
- Restore missing `appinfo.db` entries:
  - `tbl_appinfo` (`prior` rows + `prior:internal:1` rows)
  - `tbl_conceptinfo`
- Extract the XMB metadata from the package header into:
  - `/user/appmeta/<TITLE>/` – `param.json`, `playgo-scenario.json`, `icon0.png/dds`, `pic*.dds/png`, `snd0.at9`
  - `/system_data/priv/appmeta/<TITLE>/` – `param.json`, `trophy2/*`, `uds/*`
- Work **idempotently**: titles already present in `app.db` are skipped, never modified.
- Automatically detect the per-console table suffixes (`tbl_iconinfo_0459611846`, …).
- Back up `app.db` and `appinfo.db` to `/data/ps5upload/dbcopy/backup-fdbr-<epoch>/` before
  changing anything, run each database change in a transaction and print
  `PRAGMA integrity_check` results to the kernel log.
- Optional allowlist: put title IDs (one per line) into
  `/data/ps5upload/fpkg_db_restore_titles.txt` to restore only those titles.

## What it cannot do

- **No downloads, no copying, no unpacking.** The `app.pkg` must already be on the M.2 at
  `/mnt/ext1/user/app/<TITLE>/app.pkg`. Data stays where it is.
- **No exFAT images / folder games.** `.exfat` images and plain game folders (e.g. games on a
  USB drive or under `/mnt/ext1/homebrew`) need a mounter/registrar like **ShadowMount+**;
  this payload does not register them.
- **No PS4 packages.** Only PS5 application content types (0x20 / 0x26) are handled; PS4
  packages (0x1A/0x1B/0x1C/0x1E) are skipped.
- **No standalone patch packages** (`gp`, patch flag `0x40100000` in the package header) and
  **no DLC** (0x21). A patch without its base game cannot be launched; they are logged as skipped.
- **No signature bypass, no PlayGo repair, no license handling.** To actually *launch* fPKGs
  you still need a kernel patch such as kstuff (kernel RW / fake package support).
- **Does not use Sony's installer API** (`sceAppInstUtil…`). That is on purpose: on FW 14.42
  `AppInstallTitleDir` is gone and `AppInstallAll` re-registers *everything* staged under
  `/user/app` — which can overwrite correctly restored M.2 package entries with folder-style
  entries and break them ("corrupted" launch error). This payload writes the databases
  directly instead.
- **No automatic rollback.** If you want to undo a run, copy the backup files back (see below).
- **Not for the internal SSD** (`/user/app`) – M.2 path `/mnt/ext1` is hard-coded.
- No guarantee for other firmware versions / other table schemas.
- `sizeOtherHdd` is an estimate (64 KiB block sum of the extracted appmeta files + one block),
  good enough for display/storage statistics.

---

## Requirements

1. **Jailbroken PS5** on a firmware that allows payload execution, with a payload loader
   (e.g. Payload Manager `pldmgr`, `elfldr`).
2. A **kernel patch for fPKG launching** (e.g. kstuff / kstuff-ng, tested with
   `kstuff-ng 1.06.3` / `ElKerninoStuff 0.1.8`) – otherwise restored titles are listed but
   will not start.
3. **M.2 (extended) storage mounted at `/mnt/ext1`** with fPKG games at
   `/mnt/ext1/user/app/<TITLE>/app.pkg` (plus the PlayGo files `app.pbm`, `app.json`, `app.xml`, `app.crc`).
   The games must have been installed there before (valid `app.pkg` in M.2 layout).
4. Write access via payload authid to `app.db` / `appinfo.db`
   (`/system_data/priv/mms/`) and `/data` – payloads launched through a payload loader have this.
5. Some free space under `/user/appmeta` / `/system_data` for the extracted metadata
   (a few 10–100 MB per game).
6. **No game running** while the payload runs (it retries database locks for 8 s, but an idle
   console is safest).
7. Optional: a directory `/data/ps5upload/dbcopy/` is created for backups (the payload
   creates it with `mkdir -p`).

It does **not** need the internet, doesn't uninstall anything and doesn't touch your save data.

---

## Usage

1. Copy `dist/fpkg_db_restore.elf` to the console with your payload loader
   (Payload Manager upload / web UI / `nc` etc.).
2. (Optional) Restrict to certain titles:
   ```
   /data/ps5upload/fpkg_db_restore_titles.txt
   PPSA21567
   PPSA02100
   ```
   One title ID per line; `#` comments and empty lines are ignored. Delete the file to process all.
3. Load/run the payload. Watch the kernel log – every step is logged with `[FDBR]`:
   ```
   [FDBR] fpkg-db-restore by ps5-fpkg-db-restore: scanning /mnt/ext1/user/app
   [FDBR] backup -> /data/ps5upload/dbcopy/backup-fdbr-1798578366
   [FDBR] schema: icon=tbl_iconinfo_0459611846,tbl_iconinfo_0459611847,tbl_iconinfo_0459611848 group=tbl_group_0459611846
   [FDBR] PPSA01325: skip patch package (gp) - no base game
   [FDBR] PPSA90505: already registered - skipped
   [FDBR] PPSA21567: extracted 11 appmeta files (sizeOtherHdd=48037888)
   [FDBR] PPSA21567: app.db ok (integrity=ok)
   [FDBR] PPSA21567: appinfo.db ok (integrity=ok) - RESTORED
   ...
   [FDBR] done: scanned=38 restored=1 skipped=37 failed=0 (backup: /data/ps5upload/dbcopy/backup-fdbr-1798578366)
   ```
4. Restart the Shell UI or reboot (or simply open the Game Library) so the home screen picks up
   the restored rows. The games then appear like a normal M.2 package install:

Verified on FW 14.42: restored ASTRO BOT (`PPSA21567`) from `app.pkg`, DB rows identical to the
ones previously written by the offline generator (fresh-install state), launch via
`sceSystemServiceLaunchApp` succeeds (`createApp`, `/app0/eboot.bin` native, `GAME RUNNING`).
Other titles restored the same way and tested on hardware: Stray, DuckTales, etc.

### Undo

Backups are plain copies of both databases:

```
/data/ps5upload/dbcopy/backup-fdbr-<epoch>/app.db
/data/ps5upload/dbcopy/backup-fdbr-<epoch>/appinfo.db
```

To undo, stop the shell/db writers (or use a small payload to copy them back over
`/system_data/priv/mms/app.db` and `/system_data/priv/mms/appinfo.db`) and reboot.

---

## How it works

For every directory `/mnt/ext1/user/app/PPSA#####` containing a non-empty `app.pkg`:

1. **Package header parse** (`src/pkg_reader.h`, derived from PS5-Storage-Restore's FIH/CNT reader):
   reads the FIH header at 0, the CNT header at offset from `0x58`, the entry table and the name
   table, and collects only safe, plaintext metadata entries: `param.json`,
   `playgo-scenario.json`, `playgo-*.dat`, `*.png`, `*.dds`, `*.at9`, `trophy2/*.ucp`, `uds/*.ucp`, …
   Zero-size entries (seen in some fPKGs) are skipped, duplicates replaced.
2. **Kind check:** the CNT header field at `0x74` (big endian) must be `0x20` or `0x26`
   (PS5 application); the flags at `0x78` must not contain `0x40100000` (patch bits) → otherwise
   the title is skipped with a log line. This keeps PS4 packages, DLC and standalone patch
   packages out.
3. **Identity:** `param.json` is read from the package (bounded, ≤ 2 MB) and parsed with the tiny
   JSON parser in `src/mini_json.h`. Needed values: `titleId` (must match the folder name),
   `contentId`, `contentVersion`, `conceptId`, `attribute*`, `downloadDataSize`,
   `applicationCategoryType`, `contentBadgeType`, `ageLevel`, `gameIntent`, `pubtools.toolVersion`,
   `sdkVersion`, `requiredSystemSoftwareVersion`, `localizedParameters` (title names per language).
4. **Already registered?** `SELECT count(*) FROM tbl_contentinfo WHERE titleId=?` – if > 0 the
   title is skipped and its files are not touched.
5. **Metadata files:** top-level appmeta items go to `/user/appmeta/<TITLE>/`, system meta items
   (`param.json`, `trophy2/…`, `uds/…`) to `/system_data/priv/appmeta/<TITLE>/`.
   `sizeOtherHdd` = sum of 64 KiB-rounded appmeta file sizes + 64 KiB.
6. **Value calculation** (same as a genuine M.2 install):
   - `localConceptId = "cid:scp:" + %016x(conceptId)`
   - `pprAttribute3 = attribute3 << 16`, `pprAttribute4 = attribute4 << 16`
   - `deeplinkUri = psgm:play?id=<TITLE>`, `hubAppUri = pshome:gamehub?titleId=<TITLE>`
   - `icon0Info = /user/appmeta/<TITLE>/icon0.png?ts=<now>`, `pic0Info = .../pic0.dds?ts=<now+1>`
   - timestamps `now` / `now+2s` (UTC, format `YYYY-MM-DD HH:MM:SS.000`)
   - `AppInfoJson`: 113 keys built from the values above (title names for 29 languages in
     `TITLE_00…TITLE_30` except `TITLE_10/11`, M.2 location fields `_m2_device_id=1`,
     `_org_path=/mnt/ext1/user/app/<TITLE>`, `_contents_location=0`, `METADATA_ID=prior:internal:1`, …)
   - `ConceptInfoJson`: `field_list` with 56 entries (`concept_id`, `concept_name`,
     `concept_name_XX`, `contents_location=1`, `metadata_path=/user/appmeta/<TITLE>`, …)
7. **app.db transaction** (schema discovered at start):
   - counters: `lastAccessIndex = max+3` (+1/+2 for the three profile columns),
     per-table icon index `max+3`, MyHome `idx = max+1`
   - removes any stale rows of this title (none in normal operation), inserts into
     `tbl_contentinfo` (44 columns, contentLocation 0, metaDataPath `/user/appmeta/<TITLE>`,
     packageLocation 1, pprAgeLevel = JSON of `ageLevel`, AppInfoJson),
     `tbl_conceptmetadata` (contentLocation 1, mergedOperationCapability 2, …),
     the 3 `tbl_iconinfo_*` (installStatus 2, visible 1, externalLaunchFlag 1/0/0, appDrmType 5,
     primaryTitleSort 4295164933) and 3 `tbl_concepticoninfo_*` (dispLocation 1162) tables and
     the MyHome row (`groupName='MyHome'`, `type='title'`).
   - `COMMIT` then `PRAGMA integrity_check`.
8. **appinfo.db transaction:**
   - `sync_index = max(cast(val as int)) + 3`, concept `sync_index = sync_index - 1`
   - `tbl_appinfo`: 3 `prior` rows (`#_access_index`, `#_last_access_time`, `_sort_priority=100`)
     and 110 `prior:internal:1` rows (all AppInfo keys except the three prior ones, typed:
     text vs integer exactly like Sony stores them)
   - `tbl_conceptinfo`: 56 rows (from the ConceptInfo field list; `metadata_id` NULL; strings
     and integers typed by type 2 / 0 of the field)
   - `COMMIT` then `PRAGMA integrity_check`.

All SQL is built with `sqlite3_mprintf` (`%Q` escaping) so apostrophes and UTF-8 in titles
(`Marvel's Wolverine`, `ELDEN RING™`, `Ghost of Yōtei`) are safe. Table names are read from
`sqlite_master` (`tbl_iconinfo_%`, `tbl_concepticoninfo_%`, `tbl_group_%` with `MyHome` rows),
never hard-coded.

### Why these values?

They were derived from a **genuine M.2 fPKG installation** (Sony's own installer created the rows)
and compared field-by-field against working and non-working hand-built entries. The key
difference between a launchable and a broken hand-built entry is the *M.2 package pattern*:

| table / field | folder game (internal) | broken mix | M.2 package (this tool) |
|---|---|---|---|
| `tbl_contentinfo.contentLocation` | 2 | 2 | **0** |
| `tbl_contentinfo.metaDataPath` | `/user/app/<id>/sce_sys` | mix | **`/user/appmeta/<id>`** |
| `tbl_conceptmetadata.contentLocation` | 4 | 4 | **1** |
| `tbl_appinfo` metaDataId | `prior:internal:0` | `prior:internal:1` w/ wrong data | **`prior:internal:1`** |
| appinfo `_org_path` / `_m2_device_id` | `/user/app/<id>` / 0 | M.2 path / 1 | **`/mnt/ext1/user/app/<id>` / 1** |
| appinfo `_contents_location` | 2 | 2 | **0** |

The mixed state made `SceLncService` reject launches with `0x80940033` ("`m_is_pkg` value is
false"). With the pattern above, Sony's launcher mounts the PlayGo package from the M.2 and
starts `eboot.bin` directly.

---

## Files

```
src/fpkg_db_restore.c   payload source (scan, extract, SQL, backups, allowlist)
src/pkg_reader.h        FIH/CNT package header reader (from PS5-Storage-Restore, GPL-3.0, adapted)
src/mini_json.h         minimal JSON parser/serializer + string buffer
dist/fpkg_db_restore.elf  prebuilt payload (FW 14.42)
build.py / Makefile     build scripts
docs/db-layout.md       row/column summary of the databases touched
```

## Building

Requirements:

- [LLVM](https://llvm.org/) (`clang` + `ld.lld`)
- the **ps5-payload-dev** SDK (`ps5-payload-sdk`, contains `target/`, `ldscripts/` and
  `libsqlite3.a`; target `x86_64-sie-ps5`), including a `crt1.o` for your firmware
  (the prebuilt payload uses one built for FW 14.42)

```bash
python build.py
# or
make PS5_SDK=/path/to/ps5-payload-sdk PS5_CRT1=/path/to/crt1.o
```

Environment variables: `LLVM_BIN` (default `C:\Program Files\LLVM\bin` on Windows, `/usr/bin`
elsewhere), `PS5_SDK`, `PS5_CRT1` (defaults to `$PS5_SDK/target/user/homebrew/lib/crt1.o`).

## Credits & License

- **License:** GPL-3.0-only (`LICENSE`).
- `src/pkg_reader.h` is based on `pkg_reader.h` from
  [PS5-Storage-Restore](https://github.com/…/PS5-Storage-Restore) (© NGÔ PHI PHƯƠNG x PSVIETHOA.COM,
  GPL-3.0-only); the only change: zero-size metadata entries are skipped and duplicate names replaced.
- Built with the ps5-payload-dev SDK and SQLite.
- Ideas/verification: ShadowMount+ (drkmor) and ps5upload for comparing genuine installer rows;
  thanks to the PS5 homebrew community.

*Use at your own risk. This tool modifies system databases – keep the backups, and don't run it
on a console you cannot recover with a payload loader.*
