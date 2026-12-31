# PS5 DB Restore · Technical reference

[Back to the user guide](../README.md) · Paths below are relative to the repository root.

On start the payload scans for **six kinds of game sources**, detects each title from its metadata
(`param.json` for PS5, `param.sfo` for PS4), extracts the icons and XMB metadata and writes the
database rows matching that kind:

| source | where it is found | DB pattern written |
|---|---|---|
| **PS5 fPKG on internal SSD** | `/user/app/PPSA#####/app.pkg` (FIH + CNT, `param.json`) | internal package pattern (`contentLocation=0`, `metaDataPath=/user/appmeta/<TITLE>`, appinfo slot `prior:internal:0`, `_org_path=/user/app/<TITLE>`, `_m2_device_id=0`) |
| **PS4 fPKG on internal SSD** | `/user/app/CUSA#####/app.pkg` (CNT at 0x00, `param.sfo`) | PS4 package pattern with internal paths, appinfo slot `prior:internal:0` and `_m2_device_id=0` |
| **PS5 fPKG on M.2** | `/mnt/ext1/user/app/PPSA#####/app.pkg` (FIH + CNT, `param.json`) | M.2 package pattern (`contentLocation=0`, `metaDataPath=/user/appmeta/<TITLE>`, appinfo slot `prior:internal:1`) |
| **PS4 fPKG on M.2** | `/mnt/ext1/user/app/CUSA#####/app.pkg` (CNT at 0x00, `param.sfo`) | PS4 package pattern (`platform=1`, `ps4*` columns, PS4 `AppInfo`/`ConceptInfo` key sets, `prior:internal:1`) |
| **folder game** | any folder containing `sce_sys/param.json` + `eboot.bin` under the scan roots (`/mnt/ext1`, `/mnt/ext1/homebrew`, `/data/homebrew`, `/mnt/ext0`, `/mnt/usb0…7`, up to 2 subfolder levels) | folder pattern (`contentLocation=2`, `metaDataPath=/user/app/<TITLE>/sce_sys`, appinfo slot `prior:internal:0`) + staging in `/user/app/<TITLE>` + `mount.lnk` |
| **exFAT image** | any `*.exfat` under the same roots (up to 2 subfolder levels, e.g. `/mnt/usb0/ROMS/*.exfat`) | read **directly from the image** (built-in read-only exFAT reader, no mounting), then folder pattern + `mount.lnk` / `mount_img.lnk` (ShadowMount+ layout) |

> **v0.4.0 / user-reported:** the internal SSD fPKG paths (`/user/app/<TITLE>/app.pkg`) and their
> database pattern are new in v0.4.0. A user reported that the internal-SSD restore works on PS5
> firmware **13.60**. The project's own FW 14.42 tests have not covered this new path yet.

Existing titles (already in `tbl_contentinfo`) are never modified. Both databases are backed up
first; every change runs in a transaction and is checked with `PRAGMA integrity_check`. Every log
line is also written to `/data/ps5upload/dbcopy/dbr_last_run.log` while the payload runs (the
kernel log ring buffer drops lines quickly).

> **Earlier builds (FW 14.42). See the [v0.3.0 test report](../CHANGELOG.md) for current coverage:**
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
> Hardware results above are from the original project notes. Keep the backups. In v0.3.0 both databases share a transaction per title. Staged files are outside it. WAL mode does not guarantee cross-file atomicity on a crash.

---

## What it can do

- **PS5 fPKG on internal SSD (v0.4.0; user-reported working on FW 13.60)**: restore missing `app.db` +
  `appinfo.db` entries for PS5 packages at `/user/app/<TITLE>/app.pkg` (e.g. after a database
  rebuild or cache clear that left the package on the internal SSD). Reads the same metadata as
  the M.2 path and writes the internal package pattern (`contentLocation=0`,
  `metaDataPath=/user/appmeta/<TITLE>`, appinfo slot `prior:internal:0`,
  `_org_path=/user/app/<TITLE>`, `_m2_device_id=0`, `sizeOtherHdd=0`).
- **PS4 fPKG on internal SSD (v0.4.0; user-reported working on FW 13.60)**: restore missing entries for
  PS4 full games (`CATEGORY gd`) at `/user/app/CUSA#####/app.pkg`, using the PS4 row set with
  internal paths (`_org_path=/user/app/<TITLE>`, `_m2_device_id=0`, appinfo slot
  `prior:internal:0`, `sizeOtherHdd=0`).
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
- Table names with per-console suffixes (`tbl_iconinfo_0459611846`, ...) are discovered dynamically:
  one `tbl_iconinfo_<userid>` / `tbl_concepticoninfo_<userid>` pair per local user (1-16 users),
  with the user IDs read from the table names for the AppInfo keys.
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
- **PS4 games only as fPKG packages** (internal `/user/app` or M.2 `/mnt/ext1/user/app`). PS4
  folder installations and PS4 `.exfat` images are not scanned/restored. A PS4 package needs its
  encrypted PFS image to stay untouched – only header/SFO metadata is read.
- **No `.ffpkg` / UFS / PFS images, no ZIP/RAR, no compressed images.** Only plain `.exfat`.
- **No signature bypass, no license/PlayGo repair, no activation.** fPKG launching needs a
  kernel patch; PSN content/entitlements are not touched.
- **No automatic rollback.** Restore the backup files manually if needed.
- **Internal SSD fPKG search is new in v0.4.0.** The project's own tests on FW 14.42 have not
  covered it yet; a user reported success on FW 13.60. `/user/app/<T>` is only treated
  as an internal package when a readable `app.pkg` exists there; folder/exFAT registrations staging
  `sce_sys`/`mount.lnk` without `app.pkg` are skipped by the package scan. Legacy read-only nullfs
  aliases at `/user/app/<T>` (older PS5-Storage-Restore releases) are skipped and left to the M.2
  scan. `/mnt/ext1` is assumed to be the M.2 mount point; USB extended storage
  (`/mnt/ext0/user/app`) package installs are not scanned.
- **Sony's Rebuild Database can erase internal-storage game data.** If `/user/app/<T>/app.pkg` is
  gone, the package scan cannot restore that title; the original game data is required.
- No guarantee for other firmware versions / table schemas. v0.6.0 targets the official PS5 FW
  range **13.60-14.42** (13.60, 14.00, 14.10, 14.20, 14.22, 14.23, 14.40, 14.42), marked
  **untested** across the full range. Optional database columns missing on another firmware are
  skipped, the appinfo tables are checked before writing, and the payload aborts before changes on
  firmware outside that range. The running firmware version and its support status are written to
  the run log at startup. Other database layouts remain unconfirmed.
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

## Supported firmware

v0.6.0 targets every official PS5 system software version from **13.60 through 14.42**:

| Firmware | Status |
|---|---|
| 13.60 | User reported a working restore (older build); included in v0.6.0, marked untested |
| 14.00 | Supported by CRT/runtime detection; untested |
| 14.10 | v0.5.0 user log: scan OK with 1 local user and 2 internal SSD packages (all already registered, no restore needed); included in v0.6.0, untested for writes |
| 14.20, 14.22, 14.23, 14.40 | Supported by CRT/runtime detection; untested |
| 14.42 | Project hardware-tested |

The full v0.6.0 range is marked **untested**. Each version in the list has an explicit kernel-offset
case in the linked CRT; the payload also checks the running version at startup and aborts before
database changes outside 13.60-14.42.

---

## Requirements

1. **Jailbroken PS5** with payload execution (payload loader such as Payload Manager `pldmgr` /
   `elfldr` / ElNino+autoloader). Supported official firmware range **13.60-14.42 (marked
   untested)**; project-tested target **FW 14.42**, with user reports/logs on 13.60 and 14.10.
2. **Kernel patch** for fPKG launching (`kstuff` / `kstuff-ng`, tested with
   `kstuff-ng 1.06.3` / `ElKerninoStuff 0.1.8`).
3. **For folder and exFAT-image titles:** a mounter that handles `/user/app/<TITLE>/mount.lnk`
   (and `mount_img.lnk` for images) – e.g. **ShadowMount+** – running in the background. Its
   default scan roots cover `/mnt/ext1`, `/mnt/ext1/homebrew`, `/data/homebrew`, `/mnt/ext0`,
   `/mnt/usb0…7` (top level). Images/folders deeper than those roots need a scan path / manual
   source in the mounter once so it remounts them (or call the payload and start the title while
   the mounter hook is active – it also reads `mount.lnk`/`mount_img.lnk`).
4. **Game data already present**:
   - PS5 fPKGs on internal SSD: `/user/app/PPSA#####/app.pkg`
   - PS4 fPKGs on internal SSD: `/user/app/CUSA#####/app.pkg`
   - PS5 fPKGs on M.2: `/mnt/ext1/user/app/PPSA#####/app.pkg` (plus PlayGo files `app.pbm/app.json/app.xml/app.crc`)
   - PS4 fPKGs on M.2: `/mnt/ext1/user/app/CUSA#####/app.pkg` (a PS4 fake package with `CATEGORY gd`; the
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
     `ConceptInfoJson`), one row in each `tbl_iconinfo_*` (`externalLaunchFlag` 1/0/0), one row in each `tbl_concepticoninfo_*`,
     MyHome row in `tbl_group_*`.
   - **appinfo.db**: `tbl_appinfo` 3 `prior` rows + 110 `prior:internal:1` rows =
     113-key AppInfo set minus the 3 prior keys; `tbl_conceptinfo` 56 rows.
   - Counters: `lastAccessIndex = max + max(3, users)` (one increasing index per local user),
     per-table icon counter `max+3`, `sync_index = max+3` (concept = -1), MyHome `idx = max+1`.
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

### 1b. fPKG on internal SSD (new in v0.4.0; user-reported working on FW 13.60)

At the start of the run the payload scans `/user/app/<TITLE>/app.pkg` for internal-SSD packages,
**before** the M.2 scan. Only directories with a regular non-empty `app.pkg` are treated as
packages; `/user/app/<T>` directories used by folder/exFAT registrations (only `sce_sys/`,
`mount.lnk`, `mount_img.lnk`) are skipped, as are legacy read-only `nullfs` mount aliases at
`/user/app/<T>` (those are left to the M.2 scan). If a title has `app.pkg` in both places, the
internal copy wins because it is scanned first; everything already in `app.db` is skipped.

Parsing, metadata staging (`/user/appmeta/<T>/`, `/system_data/priv/appmeta/<T>/`) and the
transaction/integrity checks are identical to the M.2 path. The database pattern differs only in
the fields that identify the storage location (taken from an existing internal-install row):

| field | M.2 package | internal SSD package |
|---|---|---|
| `tbl_contentinfo.contentLocation`, `packageLocation` | 0, 1 | same |
| `tbl_contentinfo.metaDataPath`, `icon0Info`, `pic0Info` | `/user/appmeta/<T>…` | same |
| `tbl_contentinfo.sizeOtherHdd` | computed metadata footprint | **0** |
| `tbl_conceptmetadata.contentLocation` | 1 | same |
| `tbl_iconinfo_*` `externalLaunchFlag` | 1/0/0 | **0/0/0** |
| `tbl_appinfo` `metaDataId` / `AppInfoJson` `METADATA_ID` | `prior:internal:1` | **`prior:internal:0`** |
| appinfo `_contents_location` | 0 | same |
| appinfo `_m2_device_id` | 1 | **0** |
| appinfo `_metadata_path` | `/user/appmeta/<T>` | same |
| appinfo `_org_path` | `/mnt/ext1/user/app/<T>` | **`/user/app/<T>`** |
| appinfo `_size_other_hdd` | computed metadata footprint | **0** |
| `ConceptInfoJson` / `tbl_conceptinfo` | `contents_location=1`, `hdd_location=1`, `external_hdd_app_status=1` | same |

The restore log shows `RESTORED (internal-pkg)` (or `ps4-internal-pkg`) and the scan logs
`internal SSD: scanned /user/app (N package folder(s))`. A user reported that the internal SSD
restore works on PS5 firmware **13.60**; the project's own FW 14.42 tests have not covered this
new path yet.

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
- one row in each `tbl_iconinfo_*` (`externalLaunchFlag=0`), one row in each `tbl_concepticoninfo_*`, MyHome row
- `tbl_appinfo`: 3 `prior` rows + 110 `prior:internal:0` rows with `_org_path=/user/app/<T>`,
  `_m2_device_id=0`, `_contents_location=2`, `_metadata_path=/user/app/<T>/sce_sys`,
  `_size_other_hdd=0`; `tbl_conceptinfo` as above.

A title is restored from only one source. Because fPKGs are scanned first (internal SSD, then
M.2), an internal fPKG wins over an M.2 fPKG, and any fPKG wins over a folder/image with the same
title id; everything already in `app.db` is skipped.

### 3. PS4 fPKG on M.2 (verified on hardware) and internal SSD (user-reported on FW 13.60)

A PS4 game installed by the PS5 package installer lives in `/mnt/ext1/user/app/CUSA#####/app.pkg`
(or another 4-letter PS4 title prefix). The same reader also handles
`/user/app/CUSA#####/app.pkg` on the internal SSD. PS4 packages are **not** PS5 FIH packages: the
file starts directly with the big-endian `\x7fCNT` CNT header.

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
   For an internal SSD package (`/user/app/CUSA#####/app.pkg`) the same PS4 rows are written with
   the internal package differences: `_org_path=/user/app/<T>`, `_m2_device_id=0`, appinfo slot
   `prior:internal:0`, `sizeOtherHdd=0` / `_size_other_hdd=0`, and `externalLaunchFlag=0` (already
   0 for PS4). A user reported the internal SSD restore working on PS5 firmware 13.60; the PS4
   internal path has not been separately hardware-verified.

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
`x86_64-sie-ps5`, with `libsqlite3.a`) including a `crt1.o` for your firmware. The prebuilt ELF is
built with the SDK `crt1.o` whose `__kernel_init` knows FW 14.00/14.10/14.20/14.22/14.23/14.40/14.42
(the 14.42 kernel offset group is shared by all of them).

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
