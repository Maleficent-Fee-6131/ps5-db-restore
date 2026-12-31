# PS5 DB Restore

**Your games are still on the drive, but they're missing from the PS5 Game Library?** PS5 DB Restore looks for the game files and adds missing entries back to the library.

Think of a library that still has the books but has lost part of its catalogue. This tool rebuilds the missing catalogue entries. If the books themselves are gone, it can't bring them back.

A *payload* is a small program you run on the console. This one reads game information such as the title and cover art, then writes it to the PS5's system databases. **It does not recover deleted games or save files.**

[Download the ELF](dist/ps5_db_restore.elf?raw=true) · [Before you start](#before-you-start) · [Read the results](#read-the-results) · [Technical reference](docs/technical-reference.md)

## v0.5.0: multi-user support and FW 14.10 preparation

PS5 DB Restore now supports **1-16 local user profiles** instead of assuming exactly 3. Database writes adapt to the columns present on the running firmware, and the run log reports the firmware version and detected user tables. The **internal SSD search** from v0.4.0 and folder/exFAT/package restores remain included.

**Hardware status:** The multi-user change was tested by its contributor on PS5 firmware **13.60** with 2 users. The project's own console is on FW 14.42. Firmware **14.10** is supported by the build's startup code and the schema-adaptive writer, but has not yet been tested on hardware by the project. [Full test scope and checksum](CHANGELOG.md)

## Will this help me?

| What you see | What to expect |
| --- | --- |
| A game disappeared after a reset or database rebuild, but its files are still on the drive | A missing library entry can be recreated if the source is supported. |
| A game is listed with a blank cover or reports corrupted data | The tool skips titles already registered in the database, even if the entry is incomplete. |
| A game has a padlock or a licence error | The tool does not change licences or activation. |
| A game was deleted or the drive was formatted, or a rebuild erased its internal game files | The original files are required; if `app.pkg` is gone, the entry cannot be restored. |
| A restored PS4 game is missing from Home | Check Game Library. PS4 entries are added there. |

## Supported sources

| Game files | Where the tool looks |
| --- | --- |
| PS5 and PS4 base games in fPKG format | Internal SSD under `/user/app/` and M.2 expansion SSD under `/mnt/ext1/user/app/` |
| PS5 game folders | Selected folders on M.2, external storage, USB and under `/data` |
| PS5 games in uncompressed `.exfat` images | Same locations as game folders |

Standalone updates, DLC and PS4 folder or image games are excluded. Folder and image games still need a compatible mounter to launch. Restoring a library entry does not guarantee that the game will start.

## Before you start

> [!WARNING]
> Running the payload starts the scan and can change system databases immediately. There is no preview or automatic undo. Keep an independent backup before running it.

1. Check the [requirements](docs/technical-reference.md#requirements). You need a PS5 capable of running ELF payloads. The project reports tests on firmware **14.42**, and contributors reported success on firmware **13.60**. Firmware **14.10** is supported by the build and schema-adaptive writer but is not yet project-tested. Compatibility with other database layouts is unconfirmed.
2. Close running games, connect the drive containing the original files and make sure there is free space for backups and metadata.
3. **Optional:** To limit the run, create `/data/ps5upload/ps5_db_restore_titles.txt` **before** starting. Enter one exact title ID per line, for example `PPSA21567`.

> [!IMPORTANT]
> A missing list allows all titles. An existing empty, comment-only, unreadable or malformed list stops the run, as do more than 256 entries.

## Run the payload

1. Download [ps5_db_restore.elf](dist/ps5_db_restore.elf?raw=true) and run it once with your existing payload loader.
2. Wait for the final `done:` line in the [run log](#read-the-results). If it never appears, check the last error before trying again.
3. Open Game Library. If the list hasn't refreshed, restart the console after the run finishes.

## Read the results

The latest log is at `/data/ps5upload/dbcopy/dbr_last_run.log`. Save a copy before another run.

```text
[DBR] done: restored=1 skipped=6 failed=0 (backup: …)
```

In this example, the tool added one entry, skipped six candidates and reported no failures.

| Log message | Meaning |
| --- | --- |
| `RESTORED` | The tool added a database entry. Check the library to confirm. |
| `already registered` | An entry already exists. The tool left it alone. |
| `backup failed` | The tool stopped before editing the databases. Check free space and write access. |
| `unexpected database layout` | The database structure was not recognised. Stop and check compatibility. |
| `failed` above zero | Review the earlier lines for the affected titles. Other entries may already have changed. |

## Backups and recovery

Before editing, the payload copies `app.db` and `appinfo.db` into a timestamped folder under `/data/ps5upload/dbcopy/backup-dbr-<timestamp>/`. The log shows the exact folder.

An existing registration without any matching appinfo rows is reported for manual review. Both databases now share a transaction per title. This does not roll back staged files or previous titles. Crash atomicity across files is not guaranteed in WAL mode.

Keep both files from the same run together. These copies cover the two databases only. They do not include game data, saves or every metadata file written during a run. If anything looks wrong, preserve the log and backups before another attempt. Do not overwrite live databases while the system is using them.

## Project files

* [dist/](dist/) contains the prebuilt payload.
* [src/](src/) contains the C source and format readers.
* [Technical reference](docs/technical-reference.md) covers database changes, limitations and reported hardware tests.
* [Build instructions](docs/technical-reference.md#building) and [credits](docs/technical-reference.md#credits--license) are in the reference.

Licensed under [GPL-3.0-only](LICENSE).
