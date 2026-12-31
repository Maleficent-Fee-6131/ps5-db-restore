# Database layout written by ps5-db-restore

The tables/columns below describe the **M.2 fPKG package pattern** first; the differences for the
**internal SSD package pattern** and the **folder / exFAT-image pattern** are listed afterwards.

All rows below follow the pattern of a genuine PS5 **M.2 package installation**
(content on extended storage, `/mnt/ext1/user/app/<TITLE>/app.pkg`), verified on FW 14.42.
`<T>` = title ID (e.g. `PPSA21567`), `cid` = `cid:scp:<conceptId as 16 hex digits>`,
`now` = current UTC time formatted `YYYY-MM-DD HH:MM:SS.000`, `mtime` = `now + 2 s`.

## `/system_data/priv/mms/app.db`

### `tbl_contentinfo` (44 non-NULL columns)

| column | value |
|---|---|
| titleId | `<T>` |
| contentId | from param.json |
| titleName | localized title (default language) |
| metaDataPath | `/user/appmeta/<T>` |
| lastAccessTime, promoteTime, installTime | `now` |
| contentStatus | 0 |
| contentLocation | **0** (M.2 package) |
| sortPriority | 100 |
| pathInfo, pathInfo2 | 0 |
| lastAccessIndex | max(lastAccessIndex) + 3 |
| dispLocation | 138 |
| uninstallable | 1 |
| size | file size of app.pkg |
| viewCategory | `game` |
| hddLocation, externalHddAppStatus | 0 |
| mTime | `mtime` |
| sizeOtherHdd | Σ ceil(appmeta file / 64 KiB) · 64 KiB + 64 KiB |
| appFormatType | 1 |
| categoryType | param `applicationCategoryType` (default 0) |
| pprAttribute3, pprAttribute4 | param `attribute3` << 16, `attribute4` << 16 |
| attributeInternal | 0 |
| conceptId | param `conceptId` |
| localConceptId | `cid` |
| pprDeeplinkUri | `psgm:play?id=<T>` |
| pprHubAppUri | `pshome:gamehub?titleId=<T>` |
| platform, installStatus | 0, 0 |
| icon0Info | `/user/appmeta/<T>/icon0.png?ts=<now>` |
| pic0Info | `/user/appmeta/<T>/pic0.dds?ts=<now+1>` |
| discStatus, isTitleDiscInserted, is3rdPartyVideoApp | 0 |
| pprAgeLevel | JSON of param `ageLevel` |
| appType, appinfoContentType, packageLocation | 1, 1, 1 |
| primaryTitleSort | 197637 |
| contentBadgeType | param `contentBadgeType` (default 1) |
| AppInfoJson | 113-key JSON blob (see below) |

All other columns (`ps4*`, `snd0Info`, `pic1Info`, `bg*`, `upgradePs5TitleIdList`) are NULL.

### `tbl_conceptmetadata` (29 non-NULL columns)

`localConceptId=cid`, `conceptId`, `conceptName=title`, `metaDataPath=/user/appmeta/<T>`,
`lastAccessTime=now`, `lastAccessIndex=max+3`, `sortPriority=100`, `pathInfo=pathInfo2=0`,
`dispLocation=138`, `totalSize=app.pkg size`, `hddLocation=1`, `externalHddAppStatus=1`,
`contentLocation=1`, `installStatus=66049`, deeplink/hub like above, `icon0Info`/`pic0Info` like above,
`minimumAge=0`, `spaceType=0`, `classicGamePlatform=0`, `scpDataStored=0`,
`mergedOperationCapability=2`, `mergedContentsStatus=1`, `mergedPromoteTime=mergedInstallTime=now`,
`mergedAppInfoContentType=2`, `ConceptInfoJson` (56-field JSON blob).

### `tbl_iconinfo_<user id>` (one table per local user)

The suffix is the local user ID as a 10-digit decimal number. The AppInfo keys use the same ID as 8 hex digits.
The payload supports 1-16 local users and writes one row per title in each user table:
titleId, titleName, localConceptId, conceptId, lastAccessTime=now,
lastAccessIndex = max(table)+3, recentActivityDatePlayedOrInstalled=now, installedDate=now,
installStatus=2, dispLocation=138, visible=1, externalLaunchFlag = 1 for the first (lowest) table, else 0,
psNowFlag=0, deeplinkUri, hubAppUri, platform=0, appDrmType=5, betaFlag=0,
contentBadgeType=param (default 1), isVr=0, primaryTitleSort=4295164933, discStatus=0,
lastLaunchMethod=0, contentId, entEntitlement=0, entFreePsPlusContent=0, entActiveFlag=0, entHidden=0.
All `lastPlayed*`, `playedTime*`, `utm*`, `glt*`, `ems*` columns are NULL (fresh install).

### `tbl_concepticoninfo_<user id>` (one table per local user)

localConceptId=cid, validFlag=1, conceptId, conceptName, lastAccessIndex (same counters as iconinfo),
totalPlayedTime=0, primaryTitleId, primaryTitleName, primaryTitlePlatform=0,
lastInteractedTime=now, dispLocation=1162, filterTypeEntitlement=0, totalEstimatedSize=0,
promoteTime=now, psNowFlag=0, deeplinkUri, hubAppUri, metaDataPath, icon0Info, pic0Info,
classicGamePlatform=0, minimumAge=0, genreFlags=0, spaceType=0.

### `tbl_group_<suffix>` (MyHome)

`itemId=<T>`, `groupName='MyHome'`, `type='title'`, `idx = max(idx)+1`, `lastModifiedDate=NULL`.
The table is found by looking for the `tbl_group_*` table that contains `MyHome` rows.

## `/system_data/priv/mms/appinfo.db`

### `tbl_appinfo`

- metaDataId `prior`, 3 rows:
  - `#_access_index` = same value as `lastAccessIndex`
  - `#_last_access_time` = `now`
  - `_sort_priority` = 100
- metaDataId `prior:internal:1`, **110 rows** = the 113 AppInfo keys minus the three above.
  Text keys (`#_ctime`, `#_install_time`, `#_last_access_time*`, `#_mtime`, `#_promote_time`,
  `AGE_LEVEL`, `CONTENT_ID`, `CONTENT_VERSION`, `DEEPLINK_URI`, `GAME_INTENT`, `HUBAPP_URI`,
  `METADATA_ID`, `PUBTOOL_VERSION`, `SDK_VERSION`, `TITLE`, `TITLE_00..30` (no 10/11), `TITLE_ID`,
  `_local_concept_id`, `_metadata_path`, `_org_path`, `_uninstall_recommend_atime`) are TEXT;
  all other keys are INTEGER.

Key AppInfo values: `APP_TYPE=1`, `_app_format_type=1`, `_contents_location=0`,
`_m2_device_id=1`, `_metadata_path=/user/appmeta/<T>`, `_org_path=/mnt/ext1/user/app/<T>`,
`_install_sub_status=1`, `_install_version=1459729233516429313`, `_primary_title_sort=197637`,
`_large_pkg_type=0`, `_size=#_size_app_only=app.pkg size`, `_size_other_hdd=<computed>`,
`sync_index=max+3`, `DISPLAYLOCATION=138`, `USER_DEFINED_PARAM_* = 0`, `PARENTAL_LEVEL` =
`ageLevel.default`, `SYSTEM_VER_PPR` = hex `requiredSystemSoftwareVersion` as integer,
`ATTRIBUTE*=param attribute*` (ATTRIBUTE3 shifted <<16), `DOWNLOAD_DATA_SIZE=param downloadDataSize`.

### `tbl_conceptinfo`

56 rows: `(local_concept_id=cid, metadata_id=NULL, key, val)` from the ConceptInfo fields
(INTEGER for numeric fields, TEXT for strings such as `concept_name*`, `deeplink_uri`,
`hubapp_uri`, `install_time`, `last_access_date`, `metadata_path`, `primary_title_id`,
`promote_time`).

## JSON blobs

### `AppInfoJson` (113 keys)

`#_access_index`, `#_access_index_<user id hex>` (one per local user; the last user gets the new index, each user before it gets 1 less),
`#_contents_status=0`, `#_ctime`, `#_install_time`, `#_last_access_time`,
`#_last_access_time_<user id hex>`, `#_mtime`, `#_promote_time`, `#_size`, `#_size_app_only`,
`#exit_type=0`, `AGE_LEVEL`, `APP_TYPE`, `ATTRIBUTE`, `ATTRIBUTE2`, `ATTRIBUTE3`, `ATTRIBUTE4`,
`ATTRIBUTE_EXE=0`, `ATTRIBUTE_INTERNAL=0`, `CATEGORY_TYPE`, `CONCEPT_ID`, `CONTENT_BADGE_TYPE`,
`CONTENT_ID`, `CONTENT_VERSION`, `DEEPLINK_URI`, `DISPLAYLOCATION=138`, `DISP_LOCATION_1=0`,
`DISP_LOCATION_2=0`, `DOWNLOAD_DATA_SIZE`, `DOWNLOAD_DATA_SIZE_2=0`, `GAME_INTENT`, `HUBAPP_URI`,
`MASS_SIZE=0`, `METADATA_ID="prior:internal:1"`, `NOTICE_SCREEN_VERSION=0`, `PARENTAL_LEVEL`,
`PUBTOOL_VERSION`, `SDK_VERSION`, `SERVICE_LAUNCH_BUTTON_KEY_CODE=0`, `SYSTEM_VER_PPR`, `TITLE`,
`TITLE_00…TITLE_30` (except 10 and 11 = missing in the reference data), `TITLE_ID`,
`USER_DEFINED_PARAM_1..4=0`, `_app_format_type=1`, `_contents_ext_type=0`, `_contents_location=0`,
`_current_slot=0`, `_disable_live_detail=0`, `_external_hdd_app_status=0`, `_hdd_location=0`,
`_install_status=0`, `_install_sub_status=1`, `_install_version`, `_is_need_calculation_size=0`,
`_large_pkg_type=0`, `_local_concept_id`, `_m2_device_id=1`, `_metadata_path`,
`_not_install_sub_status=0`, `_org_path`, `_path_changeinfo_info=0`,
`_path_icon0_info=-8070450532247928832`, `_path_icon0_info_time_stamp`, `_path_info=0`,
`_path_info_2=0`, `_path_pic0_info=-6917529027641081856`, `_path_pic0_info_time_stamp`,
`_path_promotion0_info=0`, `_primary_title_sort=197637`, `_ps_platform=0`, `_size_other_hdd`,
`_sort_priority=100`, `_uninstall_recommend_atime`, `_uninstallable=1`, `_view_category=0`,
`sync_index`.

### `ConceptInfoJson`

`{"field_list":[…56 fields…],"mimeType":0,"mimeTypeFormatVersion":0,"parserId":0,"promoterFormatVersion":0}`

Each field is `{"data":<value>,"key":"<name>","size":<8 or byte length>,"type":<0 int|2 string>}`.
Field order: `concept_id`, `concept_name`, `concept_name_00…concept_name_09`,
`concept_name_12…concept_name_30`, `content_type=2`, `contents_location=1`, `contents_status=1`,
`deeplink_uri`, `display_location=138`, `external_hdd_app_status=1`, `hdd_location=1`,
`hubapp_uri`, `install_status=66049`, `install_time`, `last_access_date`, `last_access_index`,
`metadata_path`, `operation_capability=2`, `path_icon0_info=-8070450532247928832`,
`path_icon0_info_time_stamp`, `path_info=0`, `path_info_2=0`,
`path_pic0_info=-6917529027641081856`, `path_pic0_info_time_stamp`, `primary_title_id`,
`promote_time`, `sort_priority=100`, `sync_index` (sync-1), `total_size`.

---

## Internal SSD package pattern (differences)

Used for PS5/PS4 packages at `/user/app/<T>/app.pkg`. Same rows as the M.2 package pattern, with
these differences (taken from an existing internal-install row; a user reported the internal-SSD
restore working on PS5 firmware 13.60, while the project's FW 14.42 tests have not covered it yet):

| place | M.2 fPKG | internal SSD fPKG |
|---|---|---|
| `tbl_contentinfo.sizeOtherHdd` | computed metadata footprint | **0** |
| `tbl_iconinfo_*` `externalLaunchFlag` | 1/0/0 | **0/0/0** |
| `AppInfoJson` / `tbl_appinfo` slot | `prior:internal:1` | **`prior:internal:0`** |
| appinfo `_m2_device_id` | 1 | **0** |
| appinfo `_org_path` | `/mnt/ext1/user/app/<T>` | **`/user/app/<T>`** |
| appinfo `_size_other_hdd` | computed metadata footprint | **0** |

Unchanged: `contentLocation=0`, `metaDataPath=/user/appmeta/<T>`, `packageLocation=1`,
`hddLocation=0`, `externalHddAppStatus=0`, `icon0Info`/`pic0Info`, `size` = package size, and all
`ConceptInfo` fields (`contentLocation=1`, `hdd_location=1`, `external_hdd_app_status=1`,
`contents_location=1`, `metadata_path=/user/appmeta/<T>`). PS4 internal packages use the PS4 row
set with the same internal differences.

---

## Folder / exFAT-image pattern (differences)

Used for folder games (`<dir>/sce_sys/param.json` + `eboot.bin`) and `.exfat` images. Same
columns/keys as above except:

| place | M.2 fPKG | folder / image |
|---|---|---|
| `tbl_contentinfo.contentLocation` | 0 | **2** |
| `tbl_contentinfo.metaDataPath` | `/user/appmeta/<T>` | **`/user/app/<T>/sce_sys`** |
| `tbl_contentinfo.icon0Info` | `/user/appmeta/<T>/icon0.png?ts=…` | **`/user/app/<T>/sce_sys/icon0.png?ts=…`** |
| `tbl_contentinfo.pic0Info` | `/user/appmeta/<T>/pic0.dds?ts=…` | **`/user/app/<T>/sce_sys/pic0.dds?ts=…`** |
| `tbl_contentinfo.sizeOtherHdd` | computed | **0** |
| `tbl_contentinfo.size` | app.pkg size | summed file size of the folder / image |
| `tbl_conceptmetadata.contentLocation` | 1 | **4** |
| `tbl_conceptmetadata.metaDataPath`, `icon0Info`, `pic0Info` | like M.2 | folder paths like above |
| `tbl_conceptmetadata.totalSize` | app.pkg size | summed size |
| `tbl_iconinfo_*` `externalLaunchFlag` | 1 / 0 / 0 | **0 / 0 / 0** |
| `tbl_concepticoninfo_*` `metaDataPath`, `icon0Info`, `pic0Info` | M.2 paths | folder paths |
| `AppInfoJson` / `tbl_appinfo` metaDataId | `prior:internal:1` | **`prior:internal:0`** |
| appinfo `_contents_location` | 0 | **2** |
| appinfo `_m2_device_id` | 1 | **0** |
| appinfo `_metadata_path` | `/user/appmeta/<T>` | **`/user/app/<T>/sce_sys`** |
| appinfo `_org_path` | `/mnt/ext1/user/app/<T>` | **`/user/app/<T>`** |
| appinfo `_size_other_hdd` | computed | **0** |
| `ConceptInfoJson` `contents_location` | 1 | **4** |
| `ConceptInfoJson` / `tbl_conceptinfo` `metadata_path` | `/user/appmeta/<T>` | **`/user/app/<T>/sce_sys`** |
| `tbl_contentinfo.localConceptId` etc. | same | same |

Staging done by the payload for folder/image titles:

```
/user/app/<T>/sce_sys/<metadata files>     param.json, playgo-scenario.json, *.png, *.dds, *.at9
/user/app/<T>/icon0.png
/user/app/<T>/mount.lnk                    folder: source path
                                           image:  /mnt/shadowmnt/<basename≤63>_<fnv1a32(image path)>
/user/app/<T>/mount_img.lnk                image:  image path
/user/appmeta/<T>/<metadata files>
/system_data/priv/appmeta/<T>/param.json, trophy2/*.ucp, uds/*.ucp
```

---

## PS4 titles (`platform = 1`, M.2 fPKG at `/mnt/ext1/user/app/CUSA#####/app.pkg`)

Reference rows: genuine PS4 installs written by the PS5 package installer on FW 14.42
(Burnout Paradise Remastered `CUSA10866`, Croc 2 `CUSA58969`); fields below come from
`param.sfo` (`CATEGORY=gd`), the CNT header and fixed PS4 constants. `<pkg_size>` = CNT
`pkg_size` (BE64 @0x430).

### app.db — `tbl_contentinfo`

| column | value |
|---|---|
| titleId, contentId, titleName, metaDataPath | `<T>`, SFO `CONTENT_ID`, SFO `TITLE`, `/user/appmeta/<T>` |
| lastAccessTime, promoteTime, installTime | `now` (`YYYY-MM-DD HH:MM:SS.000`) |
| contentStatus, contentLocation | 0, **0** |
| ps4parentalLevel | SFO `PARENTAL_LEVEL` |
| sortPriority, pathInfo, pathInfo2 | 100, 0, 0 |
| lastAccessIndex | max + 3 |
| dispLocation, uninstallable | 138, 1 |
| ps4contentType, ps4disableLiveDetail | 0, 0 |
| ps4serviceIdAddCont1..7 | SFO `SERVICE_ID_ADDCONT_ADD_1..7` (NULL when empty) |
| size | `<pkg_size>` |
| hddLocation, externalHddAppStatus | 0, 0 |
| mTime | `now + 2 s` |
| sizeOtherHdd | Σ ceil(appmeta file / 64 KiB)·64 KiB + 64 KiB root + 64 KiB per subfolder |
| appFormatType | **0** |
| categoryType | **61440** |
| ps4Attribute | SFO `ATTRIBUTE` |
| attributeInternal | 0 |
| conceptId | synthetic: `0x40000000 | fnv1a32(titleId)`, collision-checked |
| localConceptId | `cid:scp:%016llx` of conceptId |
| pprDeeplinkUri / pprHubAppUri | `psgm:play?id=<T>` / `pshome:gamehub?titleId=<T>` |
| platform | **1** |
| installStatus, appType, appinfoContentType, packageLocation | 0, 1, 1, 1 |
| icon0Info / pic0Info | `/user/appmeta/<T>/icon0.png?ts=<now>`, `…/pic0.dds?ts=<now+1>` |
| discStatus, isTitleDiscInserted, is3rdPartyVideoApp | 0, 0, 0 |
| primaryTitleSort | **132101** (0x20405) |
| contentBadgeType | **0** |
| AppInfoJson | 85–87 keys (see below) |
| pprAgeLevel, pprAttribute3/4, ps4*x extras, snd0Info, pic1Info, bg*, upgradePs5TitleIdList | NULL |

### app.db — other tables

- `tbl_conceptmetadata`: same columns as the PS5 package row (`contentLocation=1`,
  `installStatus=66049`, `totalSize = <pkg_size>`, `merged*` times, `ConceptInfoJson` with
  **26–29 fields**: `concept_id`, `concept_name`, `concept_name_xx` for each SFO `TITLE_xx`,
  `content_type=2`, `contents_location=1`, `contents_status=1`, `deeplink_uri`,
  `display_location=138`, `external_hdd_app_status=1`, `hdd_location=1`, `hubapp_uri`,
  `install_status=66049`, `install_time`, `last_access_date`, `last_access_index`,
  `metadata_path`, `operation_capability=2`, `path_icon0_info`, `path_icon0_info_time_stamp`,
  `path_info=0`, `path_info_2=0`, `path_pic0_info`, `path_pic0_info_time_stamp`,
  `primary_title_id`, `promote_time`, `sort_priority=100`, `sync_index`, `total_size`).
- `tbl_iconinfo_*` (one table per local user): like PS5, but `platform=1`, `primaryTitleSort=4295099397`
  (0x100020405), `contentBadgeType=0`, `externalLaunchFlag=0` in all user tables.
- `tbl_concepticoninfo_*` (one table per local user): like PS5, but `primaryTitlePlatform=1`.
- **No MyHome row** in `tbl_group_*` (genuine PS4 installs have none).

### appinfo.db

- `tbl_appinfo`: 3 `prior` rows (`#_access_index`, `#_last_access_time`, `_sort_priority`) +
  82–84 `prior:internal:1` rows. Key set (PS4): `#_promote_time`,
  `#_access_index_<user id hex>`, `#_last_access_time_<user id hex>`, `#_contents_status`,
  `#_ctime`, `#_install_time`, `#_mtime`, `#_size`, `#_size_app_only`, `#exit_type`, `APP_TYPE`,
  `APP_VER` (SFO), `ATTRIBUTE`, `ATTRIBUTE2`, `ATTRIBUTE_INTERNAL=0`, `CATEGORY='gd'`,
  `CATEGORY_TYPE=61440`, `CONCEPT_ID`, `CONTENT_ID`, `DEEPLINK_URI`, `DISPLAYLOCATION=138`,
  `DISP_LOCATION_1/2=0`, `DOWNLOAD_DATA_SIZE`, `FORMAT` (`obs`), `HUBAPP_URI`, `METADATA_ID`,
  `PARENTAL_LEVEL`, `PT_PARAM`, `PUBTOOL_VERSION=0`, `REMOTE_PLAY_KEY_ASSIGN`,
  `SERVICE_ID_ADDCONT_ADD_1..7`, `SYSTEM_VER`, `TITLE`, `TITLE_xx` (each SFO `TITLE_xx`),
  `TITLE_ID`, `USER_DEFINED_PARAM_1..4=0`, `VERSION` (SFO), `_app_format_type=0`,
  `_contents_ext_type=0`, `_contents_location=0`, `_current_slot=0`, `_disable_live_detail=0`,
  `_external_hdd_app_status=0`, `_hdd_location=0`, `_install_status=0`, `_install_sub_status=1`,
  `_install_version=1459729233516429313`, `_is_need_calculation_size=0`, `_large_pkg_type=0`,
  `_local_concept_id`, `_m2_device_id=1`, `_metadata_path`, `_not_install_sub_status=0`,
  `_org_path=/mnt/ext1/user/app/<T>`, `_path_changeinfo_info` (`INT64_MIN` if the package has
  `changeinfo/changeinfo.xml`, else 0), `_path_icon0_info=-8070450532247928832`,
  `_path_icon0_info_time_stamp`, `_path_info=0`, `_path_info_2=0`,
  `_path_pic0_info=-6917529027641081856`, `_path_pic0_info_time_stamp`,
  `_path_promotion0_info=0`, `_primary_title_sort=132101`, `_ps_platform=1`, `_size_other_hdd`,
  `_sort_priority=100`, `_uninstall_recommend_atime`, `_uninstallable=1`, `_view_category=0`,
  `sync_index`.
- `tbl_conceptinfo`: the same fields as the PS4 `ConceptInfoJson` (26–29 rows), `metadata_id`
  NULL.
- `sync_index`: `new_sync = max(appinfo max sync, concept max sync + 16) + 3`; concept
  `sync_index = new_sync - 16` (genuine PS4 rows keep this 16 offset).

### Staging for PS4 titles

```
/user/appmeta/<T>/pronunciation.xml, shareparam.json, save_data.png,
                  icon0.png, pic0.png, pic1.png, snd0.at9, icon0.dds, pic0.dds,
                  changeinfo/changeinfo.xml (only if the package ships them, plaintext)
/system_data/priv/appmeta/<T>/param.sfo
```
No `/user/app/<T>` folder, no mount links, no MyHome row.

For an internal SSD PS4 package (`/user/app/<T>/app.pkg`) the same PS4 rows are used with the
internal-package differences above (`sizeOtherHdd=0`, `_size_other_hdd=0`,
`_org_path=/user/app/<T>`, `_m2_device_id=0`, appinfo slot `prior:internal:0`). This internal PS4
path has not been separately hardware-verified yet.
