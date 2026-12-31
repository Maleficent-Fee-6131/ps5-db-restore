# Changelog

All notable changes to `ps5-db-restore` are documented here.

## [v0.6.0] - 2026-12-31

PS5 DB Restore v0.6.0 targets every official PS5 system software version from 13.60 through 14.42.
Full-range support is marked **untested**.

- **Firmware range 13.60-14.42:** 13.60, 14.00, 14.10, 14.20, 14.22, 14.23, 14.40 and 14.42 are
  covered by explicit kernel-offset cases in the linked CRT. The payload checks the running
  firmware at startup and aborts before changes outside 13.60-14.42.
- Database compatibility remains runtime-discovered: 1-16 local user tables and their IDs, optional
  columns skipped when absent, required columns and the `tbl_appinfo` / `tbl_conceptinfo` columns
  checked. Group-table discovery now also supports up to 16 tables.
- Firmware log line includes the range check, e.g.
  `firmware 14.10 (0x14100003) - supported (13.60-14.42)`.
- Updated retail PS5 packages with the patch bits `0x40100000` are still skipped in this release;
  PR #4 remains deferred.

**Hardware status (full range marked untested):** project hardware tests are on FW 14.42. A user
reported a working restore on 13.60 (older build). A user log on 14.10 (v0.5.0) confirms a correct
scan with 1 local user and 2 internal SSD packages (all already registered, no restore needed).
14.00, 14.20, 14.22, 14.23 and 14.40 have no reports yet.

Back up both databases independently before use. The tool writes to system databases.

Prebuilt ELF: `dist/ps5_db_restore.elf` (3,972,440 bytes, SHA-256
`ad6d87e4dd3644891695aea0ad340603cdeb0af8e2540058b0fd77fdb5d7776b`).

## [v0.5.0] - 2026-12-31

PS5 DB Restore v0.5.0 supports any number of local user profiles from 1 to 16 and adapts its
database writes to the columns the running firmware has. The internal SSD search and existing
restore paths remain unchanged.

- Support 1-16 local user profiles instead of assuming exactly 3: the user ID is read from the
  per-user `tbl_iconinfo_<uid>` / `tbl_concepticoninfo_<uid>` tables and used in the AppInfo keys.
  Fixes "expected 3 tbl_iconinfo_* tables" / "Unexpected database layout" (issue #2; PR #3 by
  gi11es, tested on FW 13.60 with 2 users).
- Adapt database row inserts to the columns the running firmware actually has: missing optional
  columns are skipped instead of failing the title; required columns and the `tbl_appinfo` /
  `tbl_conceptinfo` columns are checked with clear log messages.
- Log the running firmware version and detected user tables at startup.
- **FW 14.10 support (untested):** the build's CRT already handles FW 14.00-14.42 including
  14.10, and the schema-adaptive writer avoids failures from optional column differences. There
  is no project hardware test on 14.10 yet.
- Updated retail PS5 packages with the patch bits `0x40100000` are still skipped in this release;
  PR #4 is deferred for separate testing.

**Hardware report:** The multi-user change was tested by its contributor on FW 13.60 (2 users).
The project console on FW 14.42 confirmed the firmware/schema logging and a clean repeat scan; the
adaptive row writer was exercised there during development. FW 14.10 support is included but
untested.

Back up both databases independently before use. The tool writes to system databases.

Prebuilt ELF: `dist/ps5_db_restore.elf` (3,972,440 bytes, SHA-256
`b3ee746d3f2f3a464448c93bce41e55ed20f593cd64712038dd323070e958eb9`).

## [v0.4.0] - 2026-12-31

PS5 DB Restore now also searches the **internal SSD** for fPKG games: it checks
`/user/app/<TITLE>/app.pkg` (PS5 and PS4) before the M.2 under `/mnt/ext1/user/app/<TITLE>/app.pkg`.
This is useful after a database rebuild or cache clear when the package still exists on the
internal SSD.

- Internal-SSD packages write the internal package pattern: `contentLocation=0`,
  `metaDataPath=/user/appmeta/<TITLE>`, appinfo slot `prior:internal:0`,
  `_org_path=/user/app/<TITLE>`, `_m2_device_id=0`, `sizeOtherHdd`/`_size_other_hdd=0`,
  `externalLaunchFlag=0/0/0`. M.2, folder and exFAT rows are unchanged. If a title exists on both
  drives, the internal copy wins; titles already in `app.db` are skipped.
- `/user/app` folders used only by folder/exFAT registrations (no `app.pkg`) and legacy read-only
  `nullfs` aliases are skipped by the internal package scan.
- Sony's Rebuild Database can erase the internal game files; if `app.pkg` is gone it cannot be
  restored.

**Hardware report:** A user reported that the internal SSD fPKG restore works on PS5 firmware
**13.60**. The project's own FW 14.42 tests cover the v0.3.0 paths (folder and exFAT restores,
invalid allowlist rejection, repeat scan and both database integrity checks); the new internal-SSD
path has not been covered by the project's own 14.42 tests yet.

Back up both databases independently before use. The tool writes to system databases.

Prebuilt ELF: `dist/ps5_db_restore.elf` (3,972,272 bytes, SHA-256
`dd98d5e34e2063633f2eff862ebca0a0e1a545019bbf3eb4849763eee9ac2dda`).

## [v0.3.0] - 2026-12-30

PS5 DB Restore v0.3.0 checks both databases before committing each title. A failed write now rolls back the database transaction for that title. Staged files and previously committed titles remain unchanged by rollback.

- Existing registrations without readable AppInfo rows now require manual review.
- Empty, invalid or unreadable title lists stop processing. A missing list still allows all titles.
- A rejected list may leave an empty backup directory.

**FW 14.42 hardware report:** Folder and exFAT restores passed, as did a repeat scan, invalid list rejection and both integrity checks. PS4 and PS5 M.2 package restores, launching restored titles and the missing AppInfo case were not tested on hardware with this build.

Back up both databases independently before use. The tool writes to system databases.

Tested binary from source commit c88a672, 3,964,208 bytes. SHA-256 `b5bd77bf57f4dfef86b49908d696a18599e9652f4d6df09956238a50b52aa2de`.

## [v0.2.1] - 2026-12-30

Bug fix release; all four restore paths are now verified on hardware. Prebuilt ELF:
`dist/ps5_db_restore.elf` (3,964,152 bytes, SHA-256
`8e419d0fdd55f6189c2d96b20f5ccdbd4613f70334a64477d4c648334c230c53`).

### Fixed

- **Crash when restoring PS5 games (fPKG, folder and exFAT image)**: in the
  `tbl_conceptmetadata` insert (`SQL_CONCEPTMETA`) the `contentLocation` argument was passed at
  the wrong position. The `%d` placeholder received the `deeplinkUri` pointer and a later `%Q`
  received the integer `4`, which crashed the payload in `commit_title()`. The arguments are
  now in the right order (`contentLocation` right after `totalSize`). This bug was introduced
  with the folder/exFAT refactor in v0.1.0; the PS4 path was not affected (it uses its own SQL
  builder).

### Added

- Progress logs for the folder and exFAT paths: `restoring folder game from <dir> (<bytes>)`,
  `restoring exFAT image <file> (<bytes>, <files>)`, `staged <n> metadata files from image`.
  Together with the existing `staged <n> metadata files from folder`, `RESTORED (...) db=ok/ok`
  and `mount.lnk` lines they show exactly where a restore is.

### Verified on hardware (FW 14.42)

- **Folder game** (`PPSA16527`, SpongeBob SquarePants: The Cosmic Shake): uninstalled via Sony's
  uninstall (all `app.db` / `appinfo.db` rows plus `/user/app/<T>`, `/user/appmeta/<T>`,
  `/system_data/priv/appmeta/<T>` removed; the folder on `/mnt/ext1` kept), then restored by the
  payload (`staged 17 metadata files from folder`, `RESTORED (folder) db=ok/ok`,
  `mount.lnk -> source folder`) and launched (`eboot.bin` running as `PPSA16527`).
- **exFAT image** (`PPSA04159`, Goat Simulator 3, 14.9 GB `.exfat` on `/mnt/ext1`): same
  procedure; payload restored it (`staged 7 metadata files from image`,
  `RESTORED (exfat-image) db=ok/ok`, `mount.lnk` / `mount_img.lnk`) and the game launched through
  ShadowMount+ (`eboot.bin` running as `PPSA04159`).
- PS4 fPKG (`CUSA09665`) and PS5 fPKG (`PPSA21567`, earlier build) remain verified; `app.db` and
  `appinfo.db` integrity checks are `ok` after the restores.

## [v0.2.0] - 2026-12-30

PS4 game support. Prebuilt ELF: `dist/ps5_db_restore.elf`
(3,964,152 bytes, SHA-256 `9745d1e731874ebe0e1188f522cd437fcfe666a91c5e4314b25c070409cee5ec`).

### Added

- **PS4 fPKG support on M.2** (`/mnt/ext1/user/app/CUSA#####/app.pkg`): detects PS4 packages by the
  `\x7fCNT` header at offset 0 (PS5 fPKGs start with `\x7fFIH`), reads the big-endian CNT header,
  the 32-byte entry table, the entry-name table and the plaintext `param.sfo` (`src/ps4_pkg.h`).
- Restores `CATEGORY gd` PS4 base games only; PS4 updates (`gp`), add-ons (`ac`) and licence
  packages are logged and skipped. `TITLE_ID` and `CONTENT_ID` from `param.sfo` are validated
  against the directory and the package header.
- Stages the same `/user/appmeta/<T>/` files the PS5 installer writes for PS4 titles
  (`pronunciation.xml`, `pic1.png`, `shareparam.json`, `save_data.png`, `icon0.png`, `pic0.png`,
  `snd0.at9`, `changeinfo/changeinfo.xml`, `icon0.dds`, `pic0.dds`) and
  `/system_data/priv/appmeta/<T>/param.sfo`.
- Writes genuine PS4 database rows (`platform=1`): `tbl_contentinfo` with `ps4parentalLevel`,
  `ps4Attribute`, `ps4serviceIdAddCont1..7`, `appFormatType=0`, `categoryType=61440`,
  `primaryTitleSort=132101`, `contentBadgeType=0`, `packageLocation=1` and the PS4 `AppInfoJson`;
  `tbl_conceptmetadata` with the PS4 `ConceptInfoJson`; `tbl_iconinfo_*` /
  `tbl_concepticoninfo_*` with `externalLaunchFlag=0` / `primaryTitlePlatform=1`; `tbl_appinfo`
  (3 `prior` + 82–84 `prior:internal:1` rows) and `tbl_conceptinfo` (26–29 rows). No MyHome
  `tbl_group_*` row, matching Sony's installer.
- Generates a stable local `conceptId` (`0x40000000 | fnv1a32(titleId)`, collision-checked,
  `cid:scp:%016x`) because PS4 `param.sfo` carries none.
- Run log mirror: every `[DBR]` line is also written to
  `/data/ps5upload/dbcopy/dbr_last_run.log` (the kernel log ring drops lines quickly).

### Changed

- `title_valid()` accepts PS4 title ids (four uppercase letters + five digits, e.g. `CUSA#####`);
  `NPXS` system apps remain excluded.
- `KVS` key/value tables in `commit_title()` moved from the stack to the heap.
- `README.md` and `docs/db-layout.md` document the PS4 package format, staging and database layout.

### Fixed

- Found and fixed during PS4 hardware testing: argument order of the PS4 `tbl_contentinfo`
  insert, SQL string allocation vs. `sqlite3_free` (allocator mix), and the large stack frame in
  `commit_title()`.

### Verified on hardware (FW 14.42)

- **The Crew 2 (`CUSA09665`)**: a PS4 `app.pkg` on the M.2 with no `app.db` / `appinfo.db` rows
  and no `/user/appmeta` folder was restored from scratch (`RESTORED (ps4-pkg) db=ok/ok`) and
  launched (`eboot.bin` running as `CUSA09665`).
- Second run: `already registered - skipped` (idempotent).

### Limits

- PS4 support is for M.2 fPKG packages only. PS4 folder games, PS4 `.exfat` images, PS4 DLC /
  updates and internal-SSD installs are not handled.
- Only plaintext package metadata is read; encrypted entries such as `nptitle.dat` and
  `npbind.dat` are not copied.
- PS5 folder / exFAT image paths are unchanged from v0.1.0 and still not hardware-tested in this
  build.

## [v0.1.0] - 2026-12-29

Initial release. Prebuilt ELF: `dist/ps5_db_restore.elf`
(3,930,744 bytes, SHA-256 `448d4ec186dc3d735908a2cc98553ed8d827032f7e191064da4e3a2c5f912534`).

### Added

- PS5 fPKG support on M.2 (`/mnt/ext1/user/app/PPSA#####/app.pkg`): extracts `param.json`, icons,
  PlayGo and trophy metadata and writes the M.2 package rows into `app.db` + `appinfo.db`
  (verified on hardware with ASTRO BOT, `PPSA21567`).
- PS5 folder games (`sce_sys/param.json` + `eboot.bin`): folder-pattern rows, staging in
  `/user/app/<T>`, `/user/appmeta/<T>`, `/system_data/priv/appmeta/<T>` and
  `mount.lnk` (ShadowMount+ compatible).
- PS5 `.exfat` images: read directly with a built-in read-only exFAT reader (no mounting), then
  folder-pattern rows plus `mount.lnk` and `mount_img.lnk` (ShadowMount+ format).
- Backups of `app.db` and `appinfo.db` to `/data/ps5upload/dbcopy/backup-dbr-<epoch>/`, one
  transaction per title, `PRAGMA integrity_check`, idempotent skips, optional allowlist
  `/data/ps5upload/ps5_db_restore_titles.txt`, `[DBR]` log prefix.
- `src/pkg_reader.h` (PS5 FIH/CNT reader, based on PS5-Storage-Restore), `src/mini_json.h`,
  `build.py`, `Makefile`, `docs/db-layout.md`, GPL-3.0-only license.
