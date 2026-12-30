# Changelog

All notable changes to `ps5-db-restore` are documented here.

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
