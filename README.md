# ps5-db-restore

A PS5 payload that puts **PS5 and PS4 games** back on the home screen after `app.db` /
`appinfo.db` lost their entries (e.g. after a factory reset or database rebuild), **without
re-downloading or reinstalling anything**.

On start it scans for **four kinds of game sources**, detects each title from its metadata
(`param.json` for PS5, `param.sfo` for PS4), extracts the icons and XMB metadata and writes the
database rows matching that kind:

| source | where it is found | DB pattern written |
|---|---|---|
| **PS5 fPKG on M.2** | `/mnt/ext1/user/app/PPSA#####/app.pkg` (FIH + CNT, `param.json`) | M.2 package pattern (`contentLocation=0`, `metaDataPath=/user/appmeta/<TITLE>`, appinfo slot `prior:internal:1`) |
| **PS4 fPKG on M.2** | `/mnt/ext1/user/app/CUSA#####/app.pkg` (CNT at 0x00, `param.sfo`) | PS4 package pattern (`platform=1`, `ps4*` columns, PS4 `AppInfo`/`ConceptInfo` key sets, `prior:internal:1`) |
| **folder game** | any folder containing `sce_sys/param.json` + `eboot.bin` under the scan roots (`/mnt/ext1`, `/mnt/ext1/homebrew`, `/data/homebrew`, `/mnt/ext0`, `/mnt/usb0…7`, up to 2 subfolder levels) | folder pattern (`contentLocation=2`, `metaDataPath=/user/app/<TITLE>/sce_sys`, appinfo slot `prior:internal:0`) + staging in `/user/app/<TITLE>` + `mount.lnk` |
| **exFAT image** | any `*.exfat` under the same roots (up to 2 subfolder levels, e.g. `/mnt/usb0/ROMS/*.exfat`) | read **directly from the image** (built-in read-only exFAT reader, no mounting), then folder pattern + `mount.lnk` / `mount_img.lnk` (ShadowMount+ layout) |

Existing titles (already in `tbl_contentinfo`) are never modified. Both databases are backed up
first; every change runs in a transaction and is checked with `PRAGMA integrity_check`. Every log
line is also written to `/data/ps5upload/dbcopy/dbr_last_run.log` while the payload runs (the
kernel log ring buffer drops lines quickly).

> **Verification status (all paths verified on hardware, FW 14.42):**
> - **PS5 fPKG on M.2**: rows are identical to a genuine M.2 package install and the restored
>   title (ASTRO BOT, `PPSA21567`) launched from the restored rows.
> - **PS4 fPKG on M.2**: a PS4 package on the M.2 with no database rows and no `/user/appmeta`
>   folder (The Crew 2, `CUSA09665`) was restored from scratch and launched (`eboot.bin` running
>   as `CUSA09665`).
> - **folder games**: `PPSA16527` (SpongeBob SquarePants: The Cosmic Shake) was uninstalled via
>   Sony's uninstall (all DB rows plus `/user/app`, `/user/appmeta` and
>   `/system_data/priv/appmeta` removed; the game folder on `/mnt/ext1` stayed). The payload
>   staged 17 metadata files, wrote the folder rows (`db=ok/ok`) and `mount.lnk`, and the game
>   launched from the restored entry.
> - **exFAT images**: same procedure for `PPSA04159` (Goat Simulator 3, 14.9 GB `.exfat` on
>   `/mnt/ext1`): staged 7 metadata files, wrote the folder rows plus `mount.lnk` to
>   `/mnt/shadowmnt/..._dc8e3742` and `mount_img.lnk` (`db=ok/ok`), and the game launched through
>   ShadowMount+.
>
> Every title is processed in its own transaction; a failure rolls that title back and is
> logged, other titles are not affected. Keep the backups.

---

## What it can do

- **PS5 fPKG on M.2**: restore missing `app.db` + `appinfo.db` entries for PS5 full games at
  `/mnt/ext1/user/app/<TITLE>/app.pkg` and extract `param.json`, icons, `playgo-scenario.json` etc.
  into `/user/appmeta/<TITLE>/` and `/system_data/priv/appmeta/<TITLE>/`.
- **PS4 fPKG on M.2**: restore missing entries for PS4 full games (`CATEGORY gd`) at
  `/mnt/ext1/user/app/CUSA#####/app.pkg`. Reads the PS4 CNT header, the entry table and
  `param.sfo`, copies the plaintext icons/pics (`icon0.png`, `icon0.dds`, `pic0.png`, `pic0.dds`,
  `pic1.png`, `snd0.at9`, `pronunciation.xml`, `shareparam.json`, `save_data.png`,
  `changeinfo/changeinfo.xml`) into `/user/appmeta/<TITLE>/`, writes `param.sfo` to
  `/system_data/priv/appmeta/<TITLE>/`, and writes the PS4 database rows
  (`platform=1`, `ps4parentalLevel`/`ps4Attribute`/`ps4serviceIdAddCont1..7`, `appFormatType=0`,
  `primaryTitleSort=132101`, PS4 `AppInfoJson`, 82–84 `tbl_appinfo` keys, PS4 `ConceptInfoJson`).
  PS4 titles live in the library only (no MyHome group row, exactly like Sony's installer).
  The `conceptId` is generated locally (`0x40000000 | fnv1a32(titleId)`, collision-checked)
  because `param.sfo` has none; all rows use the matching `cid:scp:%016x` local concept id.
- **folder games**: find folders with `sce_sys/param.json` + `eboot.bin` (any folder name, the
  title id comes from `param.json`), stage the metadata files into `/user/app/<TITLE>/sce_sys/`,
  `/user/app/<TITLE>/icon0.png`, `/user/appmeta/<TITLE>/`, `/system_data/priv/appmeta/<TITLE>/`,
  write the folder-pattern DB rows and `/user/app/<TITLE>/mount.lnk` → source folder.
- **exFAT images**: detect `*.exfat` files by their boot sector (`EXFAT   `), read `sce_sys/param.json`
  and the metadata files inside the image with a minimal read-only exFAT driver (FAT chain, directory
  entries, 64 KiB clusters and other cluster sizes), then stage them like a folder game and write
  `mount.lnk` → `/mnt/shadowmnt/<name>_<fnv1a32(image path)>` and `mount_img.lnk` → image path
  (exactly what ShadowMount+ writes, so its launch hook can mount the image on demand).
- Idempotent: titles already in `app.db` are skipped and their files untouched.
- Table names with per-console suffixes (`tbl_iconinfo_0459611846`, …) are discovered dynamically.
- Backup of `app.db` and `appinfo.db` to `/data/ps5upload/dbcopy/backup-dbr-<epoch>/` before
  anything is written; transactions + `PRAGMA integrity_check` per title; progress in the kernel
  log with prefix `[DBR]`.
- Optional allowlist: `/data/ps5upload/ps5_db_restore_titles.txt`, one title id per line
  (`#` comments allowed). If the file exists and lists titles, only those are processed.

## What it cannot do

- **No downloads, no copying of game data, no unpacking.** Everything stays where it is.
  The `app.pkg` / folder / `.exfat` must already exist.
- **No mounting.** fPKG titles need only a kernel patch (kstuff / kstuff-ng) to launch.
  Folder and exFAT-image titles still need a mounter at launch time – **ShadowMount+** (or a
  similar payload that honours `mount.lnk` / `mount_img.lnk`) must be running, because Sony's
  launcher expects the title mounted at `/system_ex/app/<TITLE>`. This payload prepares the
  database, staging folders and link files that ShadowMount+ uses.
- **No DLC, add-ons, or standalone patch packages.** For PS5 fPKGs the CNT content type must be
  `0x20`/`0x26` (PS5 application) and the patch bit `0x40100000` must not be set. For PS4
  packages the CNT content type must be `0x1A` and `param.sfo` `CATEGORY` must be `gd`; PS4
  updates (`gp`), add-ons (`ac`) and licence-only packages are logged and skipped.
- **PS4 games only as M.2 fPKG packages.** PS4 folder installations, PS4 `.exfat` images and
  PS4 packages on the internal SSD are not scanned/restored (unchanged: `/mnt/ext1/user/app` is
  the only package location). A PS4 package needs its encrypted PFS image to stay untouched –
  only header/SFO metadata is read.
- **No `.ffpkg` / UFS / PFS images, no ZIP/RAR, no compressed images.** Only plain `.exfat`.
- **No signature bypass, no license/PlayGo repair, no activation.** fPKG launching needs a
  kernel patch; PSN content/entitlements are not touched.
- **No automatic rollback.** Restore the backup files manually if needed.
- **Not for internal SSD titles** (`/user/app` sources registered by Sony's installer are left
  alone) and `/mnt/ext1` is assumed to be the M.2 mount point.
- No guarantee for other firmware versions / table schemas. Column sets follow the FW 14.42
  schema.
- Folder/exFAT `size` is the summed file size of the source (estimate for storage statistics);
  `pprAttribute3/4` use the `attribute3/4 << 16` convention of the verified fPKG rows.
- Folder/exFAT entries use the same 113-key AppInfo / 56-field ConceptInfo layout as the verified
  fPKG entries (Sony's own folder registration stores a smaller key subset; the superset is
  accepted by the database and launcher on the tested firmware).
- PS4 rows follow the exact field set of genuine PS4 installs on FW 14.42 (85 to 87 AppInfo keys
  depending on the localized `TITLE_xx` entries in `param.sfo`; 26 to 29 ConceptInfo fields).
  The `conceptId` is synthetic (see above) – PS4 fPKGs are offline packages and launch with the
  local concept id; nothing PSN-related is touched. `size` = package `pkg_size` from the CNT
  header; `sizeOtherHdd` = Σ 64 KiB-rounded `/user/appmeta` files + 64 KiB for the folder and
  for each subfolder (e.g. `changeinfo/`), which matches the genuine installer's values.
  `param.sfo` has an ms part in real timestamps; the restored rows use `.000` like the
  PS5 path. `_path_changeinfo_info` is `INT64_MIN` when the package ships `changeinfo/changeinfo.xml`
  (matching genuine rows), else 0. PS4 encrypted header entries (`nptitle.dat`, `npbind.dat`,
  licence files) cannot be read without keys and are not staged.

---

## Requirements

1. **Jailbroken PS5** with payload execution (payload loader such as Payload Manager `pldmgr` /
   `elfldr` / ElNino+autoloader) on a firmware with a compatible schema – tested target **FW 14.42**.
2. **Kernel patch** for fPKG launching (`kstuff` / `kstuff-ng`, tested with
   `kstuff-ng 1.06.3` / `ElKerninoStuff 0.1.8`).
3. **For folder and exFAT-image titles:** a mounter that handles `/user/app/<TITLE>/mount.lnk`
   (and `mount_img.lnk` for images) – e.g. **ShadowMount+** – running in the background. Its
   default scan roots cover `/mnt/ext1`, `/mnt/ext1/homebrew`, `/data/homebrew`, `/mnt/ext0`,
   `/mnt/usb0…7` (top level). Images/folders deeper than those roots need a scan path / manual
   source in the mounter once so it remounts them (or call the payload and start the title while
   the mounter hook is active – it also reads `mount.lnk`/`mount_img.lnk`).
4. **Game data already present**:
   - PS5 fPKGs: `/mnt/ext1/user/app/PPSA#####/app.pkg` (plus PlayGo files `app.pbm/app.json/app.xml/app.crc`)
   - PS4 fPKGs: `/mnt/ext1/user/app/CUSA#####/app.pkg` (a PS4 fake package with `CATEGORY gd`; the
     optional `app.pbm/app.json/app.xml` created by the installer are not required by this payload)
   - folders: `…/sce_sys/param.json`, `…/sce_sys/` metadata, `…/eboot.bin`
   - images: `.exfat` with `sce_sys/param.json` at the image root and `eboot.bin`
5. Payload authid (the payload elevates itself to `0x4800000000000006` like other payloads) so
   `/system_data/priv/mms/app.db`, `appinfo.db`, `/user/appmeta`, `/user/app`, `/data` are writable.
6. No game running while it runs (database busy timeout is 8 s; run it idle).
7. Free space for extracted metadata (~10–100 MB per title) under `/user` and `/system_data`,
   and a writable `/data/ps5upload/dbcopy/` (created if missing).
8. exFAT images: plain exFAT (not compressed, not PFS/UFS), metadata files ≤ 64 MB each.

---

## Usage

1. Put `dist/ps5_db_restore.elf` on the console and run it with your payload loader.
2. Optionally create `/data/ps5upload/ps5_db_restore_titles.txt` with title ids to limit the run.
3. Read the log (`dmesg`/klog, prefix `[DBR]`):

```
[DBR] ps5-db-restore: scanning /mnt/ext1/user/app + folders + .exfat images
[DBR] backup -> /data/ps5upload/dbcopy/backup-dbr-1798578366
[DBR] ps5-db-restore: run log -> /data/ps5upload/dbcopy/dbr_last_run.log
[DBR] schema: icon=tbl_iconinfo_0459611846,tbl_iconinfo_0459611847,tbl_iconinfo_0459611848 group=tbl_group_0459611846
[DBR] PPSA01325: skip patch package (gp) - no base game
[DBR] PPSA90505: already registered - skipped
[DBR] PPSA21567: extracted 11 metadata files (sizeOtherHdd=48037888)
[DBR] PPSA21567: RESTORED (m2-pkg) db=ok/ok
[DBR] CUSA09665: staged 8 metadata files from PS4 package (sizeOtherHdd=9502720)
[DBR] CUSA09665: RESTORED (ps4-pkg) db=ok/ok
[DBR] CUSA10866: already registered - skipped
...
[DBR] PPSA01289: already registered - skipped (image /mnt/ext1/[SPSX]-Sackboy…exfat)
[DBR] PPSA16527: staged 9 metadata files from folder
[DBR] PPSA16527: RESTORED (folder) db=ok/ok
[DBR] PPSA16527: mount.lnk -> source folder
...
[DBR] done: restored=1 skipped=6 failed=0 (backup: …)
```

4. Restart the Shell UI or reboot (or open the Game Library) so the tiles appear.
5. Folder / image titles: start them with ShadowMount+ active (see Requirements 3).

### Undo

Copy the two files from `/data/ps5upload/dbcopy/backup-dbr-<epoch>/` back over
`/system_data/priv/mms/app.db` and `appinfo.db` (e.g. with a small payload), then reboot.

---

## How it works

### 1. fPKG on M.2 (verified on hardware)

For each `/mnt/ext1/user/app/PPSA#####` with `app.pkg`:

1. Parse the FIH header at 0 → CNT header at `LE64(0x58)` → entry table + name table
   (`src/pkg_reader.h`, from PS5-Storage-Restore; zero-size entries skipped). Only plaintext
   metadata entries are collected (`param.json`, `playgo-scenario.json`, `*.png/dds/at9`,
   `trophy2/*.ucp`, `uds/*.ucp`).
2. CNT header `content_type` at `0x74` (BE) must be `0x20`/`0x26`; flags at `0x78` must not
   contain `0x40100000` (patch) → otherwise skipped. This filters PS4 packages, DLC and gp patches.
3. Read `param.json` (≤ 2 MB) from the package with the tiny JSON parser in `src/mini_json.h`.
4. Skip if `titleId` already in `tbl_contentinfo`.
5. Write metadata files to `/user/appmeta/<T>/` (top-level appmeta items) and
   `/system_data/priv/appmeta/<T>/` (`param.json`, `trophy2/…`, `uds/…`).
   `sizeOtherHdd = Σ ceil(file/64 KiB)·64 KiB + 64 KiB`.
6. Compute values (see `docs/db-layout.md`) and insert inside transactions:
   - **app.db**: `tbl_contentinfo` (`contentLocation=0`, `metaDataPath=/user/appmeta/<T>`,
     `packageLocation=1`, `AppInfoJson`), `tbl_conceptmetadata` (`contentLocation=1`,
     `ConceptInfoJson`), 3× `tbl_iconinfo_*` (`externalLaunchFlag` 1/0/0), 3× `tbl_concepticoninfo_*`,
     MyHome row in `tbl_group_*`.
   - **appinfo.db**: `tbl_appinfo` 3 `prior` rows + 110 `prior:internal:1` rows =
     113-key AppInfo set minus the 3 prior keys; `tbl_conceptinfo` 56 rows.
   - Counters: `lastAccessIndex = max+3` (+1/+2 for the three profile columns), per-table icon
     counter `max+3`, `sync_index = max+3` (concept = −1), MyHome `idx = max+1`.
   - Commits, then `PRAGMA integrity_check` on both databases.

These are the exact rows a genuine M.2 package installation has. The critical difference to a
broken hand-built entry:

| table / field | folder game | broken mix | M.2 package (this tool) |
|---|---|---|---|
| `tbl_contentinfo.contentLocation` | 2 | 2 | **0** |
| `tbl_contentinfo.metaDataPath` | `/user/app/<id>/sce_sys` | mix | **`/user/appmeta/<id>`** |
| `tbl_conceptmetadata.contentLocation` | 4 | 4 | **1** |
| `tbl_appinfo` metaDataId | `prior:internal:0` | `prior:internal:1` + wrong data | **`prior:internal:1`** |
| appinfo `_org_path` / `_m2_device_id` | `/user/app/<id>` / 0 | M.2 path / 1 | **`/mnt/ext1/user/app/<id>` / 1** |
| appinfo `_contents_location` | 2 | 2 | **0** |

A mixed state makes `SceLncService` refuse the launch with `0x80940033` (`m_is_pkg` false).

### 2. Folder games and exFAT images

Detection:

- **Folders**: scan roots `/mnt/ext1`, `/mnt/ext1/homebrew`, `/mnt/ext1/etaHEN/games`,
  `/data/homebrew`, `/data/etaHEN/games`, `/mnt/ext0`, `/mnt/ext0/homebrew`,
  `/mnt/ext0/etaHEN/games`, `/mnt/usb0…7` – up to two subfolder levels. A directory is a game if
  `sce_sys/param.json` and a non-empty `eboot.bin` exist. The title id is read from `param.json`
  (the folder name does not matter).
- **Images**: regular files ending in `.exfat` in the same roots (up to 2 levels). The image is
  opened read-only; boot sector check `EXFAT   ` at offset 3; `bytes_per_sector_shift` (108),
  `sectors_per_cluster_shift` (109), FAT offset/length (80/84), cluster heap offset (88),
  cluster count (92), root cluster (96).

For an image the minimal exFAT driver walks directory entries (`0x85` file, `0xC0` stream
extension → first cluster / data length / NoFatChain flag, `0xC1` file name), follows FAT chains
and reads files cluster-wise. It looks for `sce_sys` in the image root, reads
`sce_sys/param.json`, and extracts the metadata files (`param.json`, `playgo-scenario.json`,
`*.png`, `*.dds`, `*.at9`, `sce_sys/trophy2/*.ucp`, `sce_sys/uds/*.ucp`). It never mounts or writes
the image.

Staging (both kinds):

- `/user/app/<T>/sce_sys/` – metadata files (param.json, playgo-scenario.json, icons, pics, snd0)
- `/user/app/<T>/icon0.png` – copy of the icon
- `/user/appmeta/<T>/` – same metadata files
- `/system_data/priv/appmeta/<T>/` – `param.json`, `trophy2/…`, `uds/…`
- `/user/app/<T>/mount.lnk` – folder game: source folder path;
  image: `/mnt/shadowmnt/<image base name, ≤ 63 chars>_<fnv1a32(image path) %08x>` (ShadowMount+
  runtime mount point, same FNV-1a 32 bit hash ShadowMount+ uses)
- `/user/app/<T>/mount_img.lnk` – image path (only for images; ShadowMount+ image chain format)

Database rows (folder pattern):

- `tbl_contentinfo`: `contentLocation=2`, `metaDataPath=/user/app/<T>/sce_sys`,
  `icon0Info=/user/app/<T>/sce_sys/icon0.png?ts=…`, `pic0Info=…/pic0.dds?ts=…`, `sizeOtherHdd=0`,
  `size = summed file size of the folder (image: of all files in the image)`, `AppInfoJson`
- `tbl_conceptmetadata`: `contentLocation=4`, same metadata path, `ConceptInfoJson` with
  `contents_location=4`
- 3× `tbl_iconinfo_*` (`externalLaunchFlag=0`), 3× `tbl_concepticoninfo_*`, MyHome row
- `tbl_appinfo`: 3 `prior` rows + 110 `prior:internal:0` rows with `_org_path=/user/app/<T>`,
  `_m2_device_id=0`, `_contents_location=2`, `_metadata_path=/user/app/<T>/sce_sys`,
  `_size_other_hdd=0`; `tbl_conceptinfo` as above.

A title is restored from only one source. Because fPKGs are scanned first, an M.2 fPKG wins over
a folder/image with the same title id; everything already in `app.db` is skipped.

### 3. PS4 fPKG on M.2 (verified on hardware)

A PS4 game installed by the PS5 package installer lives in `/mnt/ext1/user/app/CUSA#####/app.pkg`
(or another 4-letter PS4 title prefix). PS4 packages are **not** PS5 FIH packages: the file starts
directly with the big-endian `\x7fCNT` CNT header.

1. Header: entry count (`BE32 @0x10`), entry-table offset (`BE32 @0x18`), content id (`0x40`,
   36 chars), DRM type (`0x70`), content type (`BE32 @0x74`, `0x1A` = PS4 game), content flags
   (`0x78`), package size (`BE64 @0x430`).
2. Entry table (32-byte entries, big-endian): `id, unknown, flags1, flags2, offset, size, pad`.
   Only plaintext entries (`flags1 & 0x80000000 == 0`) are read; the PFS image is never opened.
3. Entry names come from entry `0x200` (assigned in order to file entries `0x1000..0x1FFF`).
4. `param.sfo` (entry `0x1000`, PSF format: key/data tables, `0x0204` UTF-8 strings, `0x0404`
   `u32`) supplies `TITLE_ID`, `CONTENT_ID`, `CATEGORY`, `TITLE`, `TITLE_xx`, `APP_VER`,
   `VERSION`, `FORMAT`, `ATTRIBUTE`, `ATTRIBUTE2`, `PARENTAL_LEVEL`, `PT_PARAM`,
   `DOWNLOAD_DATA_SIZE`, `SYSTEM_VER`, `REMOTE_PLAY_KEY_ASSIGN` and `SERVICE_ID_ADDCONT_ADD_1..7`.
   Only `CATEGORY gd` base games are restored (updates `gp`, add-ons `ac`, licences `ac`/`0x1C`
   are logged and skipped); the SFO title id/content id must match the directory and the header.
5. Staging (mirrors what the installer wrote for genuine PS4 titles):
   - `/user/appmeta/<T>/`: `pronunciation.xml` (`0x1004`), `pic1.png` (`0x1006`),
     `shareparam.json` (`0x100b`), `save_data.png` (`0x100d`), `icon0.png` (`0x1200`),
     `pic0.png` (`0x1220`), `snd0.at9` (`0x1240`), `changeinfo/changeinfo.xml` (`0x1260`),
     `icon0.dds` (`0x1280`), `pic0.dds` (`0x12a0`) – whichever exist.
   - `/system_data/priv/appmeta/<T>/param.sfo`.
   - Encrypted entries (`nptitle.dat` `0x402`, `npbind.dat` `0x403`, `license.dat`/`license.info`)
     are skipped; `pic1.dds`/`pronunciation.sig` are not part of the installed appmeta set.
   - `sizeOtherHdd` = Σ `ceil(file / 64 KiB) · 64 KiB` over the copied appmeta files + 64 KiB for
     the root folder + 64 KiB for each subfolder (e.g. `changeinfo/`).
6. `conceptId`: `param.sfo` carries none (Sony's installer resolves it from PSN for retail
   packages). The payload generates a stable local id `0x40000000 | fnv1a32(titleId)`
   (incremented on collision) and uses `cid:scp:%016x` as `localConceptId` everywhere. PS4 fPKGs
   are local packages; the title launches with that id (verified on hardware).
7. Database rows (see `docs/db-layout.md`, PS4 section): `tbl_contentinfo` with `platform=1`,
   `ps4parentalLevel`, `ps4Attribute`, `ps4serviceIdAddCont1..7`, `appFormatType=0`,
   `categoryType=61440`, `primaryTitleSort=132101`, `contentBadgeType=0`, `packageLocation=1` and
   the PS4 `AppInfoJson`; `tbl_conceptmetadata` with the PS4 `ConceptInfoJson`;
   `tbl_iconinfo_*`/`tbl_concepticoninfo_*` with `platform=1`/`primaryTitlePlatform=1`,
   `primaryTitleSort=4295099397`, `externalLaunchFlag=0`; **no** MyHome `tbl_group_*` row;
   `tbl_appinfo` 3 `prior` + 82–84 `prior:internal:1` rows (the full PS4 key set incl.
   `APP_VER`, `VERSION`, `CATEGORY`, `FORMAT`, `ATTRIBUTE2`, `PT_PARAM`, `SYSTEM_VER`,
   `REMOTE_PLAY_KEY_ASSIGN`, `SERVICE_ID_ADDCONT_ADD_1..7`); `tbl_conceptinfo` 26–29 rows.
   `concept sync_index = appinfo sync_index - 16` like genuine PS4 rows.

### Why not Sony's installer API?

On FW 14.42 `AppInstallTitleDir` is gone; tools that use Sony's installer fall back to
`AppInstallAll`, which re-registers *everything* staged under `/user/app/` and can overwrite
correct M.2 package entries with folder-style ones (leading to "corrupted" launch errors). This
payload never calls Sony's installer; it writes the databases directly.

---

## Files

```
src/ps5_db_restore.c    payload source (scan, PS5/PS4 detection, exFAT reader, JSON, SQL, backups, allowlist)
src/pkg_reader.h        PS5 FIH/CNT package header reader (PS5-Storage-Restore, GPL-3.0, adapted)
src/ps4_pkg.h           PS4 fPKG CNT header / entry table / name table reader + param.sfo (PSF) parser
src/mini_json.h         minimal JSON parser/serializer + string buffer
dist/ps5_db_restore.elf prebuilt payload
build.py / Makefile     build scripts
docs/db-layout.md       tables, columns, JSON blobs written (PS5 + PS4)
CHANGELOG.md            release history (v0.2.0 PS4 support, v0.1.0 initial release)
```

## Building

Requirements: LLVM (`clang`, `ld.lld`) and the **ps5-payload-dev** SDK (`ps5-payload-sdk`, target
`x86_64-sie-ps5`, with `libsqlite3.a`) including a `crt1.o` for your firmware (the prebuilt ELF
was built with a FW 14.42-compatible `crt1.o`).

```bash
python build.py        # env: LLVM_BIN, PS5_SDK, PS5_CRT1
# or
make PS5_SDK=/path/to/ps5-payload-sdk PS5_CRT1=/path/to/crt1.o
```

## Credits & License

- **License:** GPL-3.0-only (`LICENSE`).
- `src/pkg_reader.h` is based on the `pkg_reader.h` from PS5-Storage-Restore
  (© NGÔ PHI PHƯƠNG x PSVIETHOA.COM, GPL-3.0-only); changes: zero-size entries are skipped and
  duplicate names replaced.
- Mount link formats and the `/mnt/shadowmnt/<name>_<fnv1a32>` naming follow **ShadowMount+**
  (drkmor, GPL-3.0) so restored folder/image titles are picked up by it.
- PS4 package format: `\x7fCNT` big-endian header / 32-byte entry table / `param.sfo` (PSF), as
  documented by the psdevwiki "PKG files" and UnPKG; PS4 database layout reverse-engineered from
  genuine installs on FW 14.42.
- Built with the ps5-payload-dev SDK and SQLite.

*Use at your own risk. This tool modifies system databases – keep the backups.*
