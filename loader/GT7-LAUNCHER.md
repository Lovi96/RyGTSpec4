# ryGT7 launcher

The Windows launcher is based on ryGT's launcher at upstream commit `a42bb529` (2026-10-24).
It uses Windows' .NET Framework 4.x and does not require Python for setup or play.

## Player setup

1. Extract the complete ryGT7 release to a writable folder, separate from the source game folders.
2. Run `RyGTLauncher.exe`.
3. Select your decrypted **Gran Turismo 7 base game**: US (CUSA24769) or Europe (CUSA24767), with
   update 1.71 or 1.73. Select the folder containing
   `eboot.bin`, `sce_sys/param.sfo`, `sce_module`, and `contents` with `gt.idx` and the `gt*.vol` archives.
4. If your update is already merged into that folder, leave **Update** empty. Otherwise select the
   extracted update folder containing its own `eboot.bin` and `sce_sys/param.sfo`.
   Update files override matching base files, including individual files inside `contents`.
5. Select your PS4 firmware's system modules and the fonts folder containing `font` and `font2`.
6. Press **Set up**. Once it finishes, press **Play**.

ryGT7 can be on any drive. Keep the source game/update folders in place after setup: the game reads
its files from them (nothing is copied or linked). Source game files are never patched. Conversion fixes apply only to the temporary ELF.

Setup rejects other title IDs, malformed metadata, incomplete folders, and updates older than
the selected base/merged game. It converts into a staging folder first, preserving an existing
executable if conversion fails. When replacing `app0`, the previous tree is retained as
`app0.previous-<timestamp>`. Source dumps stay intact. Save conversion and migration
keep the original title folder in a verified backup.

For experimental 1.73 setup, keep an independent copy of your 1.71 data.
Both game versions use the same title ID and active save filenames. Setup checks the
executable and offline profile. For compatible edits to an unrecognized 1.73 executable,
first run **Set up** with the original 1.73 executable to create a local reference index.
Use files you trust. A matching layout alone cannot establish who made a file.

The release must include the open-source converter, GT7 runtime libraries, renderer, and their
redistributable dependencies. Players provide all game files, firmware modules, and fonts.
No game, firmware, saves, GT Sport scripts, or game shader packs belong in a release archive.
The generic project icon is original artwork; GT7's own window icon and background are read from
the player's game files after setup.

## Upgrading GT7 from the 5024430d prerelease

- Keep a separate copy of `user/savedata/CUSA24769` before testing. Close GT7 before switching builds.
- A standard 1.71 setup stays current when only the 1.73 XML group changes.
- The first 1.73 Play refreshes the conversion made by #380. Keep your source folders available.
  When both progress files exist, choose which one to use or cancel to keep both unchanged.
  A rollback to a mixed #380 backup restores both original names and milestone files.
- If setup reports a damaged reference index, select the original 1.73 executable and run
  **Set up** again. Restore your edited executable only after the reference is rebuilt.
- Before going back to an older launcher, restore the matching save with **GT7 saves**
  and run **Set up** with the matching game. Rolling back the launcher alone does not restore saves.

## Mods that edit the converted executable

Play leaves an edited `Gran Turismo 7.exe` alone (FIX-GT7-330). **Set up** always converts the game again, also
when Play starts it because the dump, update or offline profile changed. Install such mods again after it.

## GT7 1.73 and Nightly updates

Set up and Play use only `patches/CUSA24769.xml` for GT7 offline profiles.
The launcher selects `Offline mode` for 1.71 and `Offline mode (1.73)` for 1.73.
Version-specific XML files are ignored. If the required 1.73 group is missing,
restore the combined file and run **Set up** again. See the
[1.73 profile notes](../patches/README.md#experimental-gt7-173-setup) for credits,
the 1.71 comparison and known limits on attribution.

On 1.71, Set up and Play ignore `gt7s173.bin` and check only `gt7save.bin` for 1.73 records.
An unknown or unreadable save, a stale setup marker or a linked parent folder alone
does not block 1.71. This check cannot repair a damaged save. Keep separate backups.

On 1.73, Set up and Play can inspect saves through linked folders. An unknown
`gt7save.bin` alone gives a warning. Back it up before letting the game write
to it. Recognized 1.71 saves and older 1.73 filenames still require migration.
A link above the title folder is fine for migration. The title folder itself,
its contents and the backup tree must be free of links. External imports still
require unlinked paths and a recognized layout.

Play checks the source, the selected profile and the converted executable. A setup from an older
build needs one refresh. Updates and rollback use the package's combined XML.
Rolling back to a 1.71-only package also removes access to the 1.73 profile.
A rebuilt MOZA Windows placeholder is staged again on Play. Unrecognized app0 files stop Play.

### Import an offline save

Close GT7. Open **Settings > Game > GT7 saves**. The runtime uses
`user/savedata/CUSA24769`. Progress and milestones are under `_sd/gt7offline`.
There is one active progress file, `gt7save.bin`, and one `milestones.bin`.

- **Show details** shows the layout, active folder, archive location, names
  suggesting liveries, photos or replays, and nonempty record headers. These counts
  are hints. A record can exist with no saved items and opaque data can hold more.
  The full title directory travels together, including unknown files and `download0`.
  Exported images in `Photos` are reported separately and stay in place.
- **Back up now** makes a verified snapshot under the active folder's parent in
  `RyGT-Backups/CUSA24769/<UTC timestamp>-<layout>-<id>`. Keep the full dated
  folder with its `snapshot.sha256`. Copy it to another drive for disk failure protection.
- The launcher shows **Convert to 1.73**, **Migrate 1.73 save** or **Choose save**
  according to the files it finds. Verified 1.73 setup and Play also handle older saves.
  For a recognized 38-record 1.71 save, choose whether to convert. Declining stops
  that operation. Supply your own fresh 42-record 1.73 save from a separate setup.
  Conversion maps records by name, keeps the 38 existing payloads and takes the four
  additions from the template. Internal payload versions can differ.
- An older 1.73 `gt7s173.bin` is migrated after a notice, without a template.
  Its `milest_173.bin` becomes `milestones.bin`. If both versions are present, choose
  the active progress explicitly or cancel. Both originals stay in the backup.
  Garages are never merged. Headless setup stops when a choice is needed.
- **Import save** reads another installation into an empty,
  configured 1.73 destination. The source stays unchanged.
- **Roll back save** restores a verified dated snapshot and archives current data first.
  Choose the matching game and run **Set up** before Play. Restoring 1.71 returns
  to the saved point in time. Later progress stays in the return snapshot.
  Unknown layouts can be archived but cannot be converted or activated automatically.
- **Choose folder** creates a new `CUSA24769` under a folder outside RyGT
  on a fixed local NTFS volume. RyGT verifies the copy and a Windows junction at the
  normal location. **Use default folder** copies the live files back.
  Earlier backups stay with their original storage. A linked current folder requires
  the same drive and a matching location record. Avoid externally managed links.
  Do not place saves in application, update, cache or temporary directories.

A pending write, an unrecognized link, a failed integrity check or a running game
stops migration. If interrupted during the directory switch, keep all copies and
check the paths in `user/savedata/CUSA24769.switching` before recovery. Do not
launch directly during a migration. After migration, check garage, progress, liveries,
photos and replays offline, exit normally and reopen. Nickname and exported photos
are separate. Verify new game versions independently before adding conversion support.

## Offline mode patch for 1.71

GT7's dealerships ("Failed to get sales list") work with the community **Offline mode** patch, the
ps-patch-system XML of Proper Offline Patch v1.0 for CUSA24769. Releases include that file as
`patches\CUSA24769.xml`, so Set up applies it automatically without a separate download or copy.
Its source and retained credits are in `patches\README.md`. Set up reads only its `Offline mode` group
(589 `bytes` lines), never the file's other groups such as DLC unlocks or debug settings.
Set up records the SHA-256 of the file it built `GT7.exe` with in `convert\CUSA24769\offline-patch.txt`; when
the file is added, changed or removed afterwards, Play runs Set up again before starting the game
(adding the file alone changed nothing, and the dealerships kept saying "Failed to get sales list").
The patch goes only onto one of two 1.71 executables that Set up knows by their SHA-256: the CUSA24769 one
used so far, or the original one of CUSA24767 (FEAT-GT7-319). Set up refuses any other.

The patch's addresses are the console's (executable at 0x400000) and its injected code lies past the
end of the code segment and the last data segment. Set up therefore extends those segments in the ELF
before conversion (the code segment over the file's padding, the data segment moved to the end of the
file with its uninitialized memory as zeros), converts, and only then writes the patch into `GT7.exe`,
where each `.elfN` section holds its guest addresses at RVA + 0x10000. The converter never decodes the
injected code with the game's original function metadata. Before writing, every target must still hold
the extended ELF's bytes; base relocations overlapping the new bytes are disabled. The patch is gated by
the SHA-256 of the executable after the 1.00 conversion fix, and Set up fails rather than patch another
one. The game writes its dealership catalog to `data\gt7offline`.

## Settings

Display, FSR/DLSS, shader compilation, logging, controller bindings, ports, and wheel settings are
retained from the upstream launcher. GT Sport's offline livery/decal patch preparation, shader-pack
extraction, opening-movie patch, widescreen camera patch, wet-reflection toggle, half-rate mirror,
and old-renderer selection are removed. The inactive splash-screen precompile control is also
omitted for this renderer build. GT7 uses the native renderer and precise readbacks.

Paths are stored locally in `CUSA24769.RyGT.ini` (FEAT-GTS-291; `RyGT7.ini` and the `RyGT.ini` it was mirrored
into are merged into it), which the runtime reads too. Logs, shaders, converted output (`convert\CUSA24769`) and
saves stay in the game's folder, each under GT7's serial, so GT Sport may share the folder.
GT7's settings are `user/custom_configs/CUSA24769.json`, its shader files `shaders/CUSA24769*` and its
saves `user/savedata/CUSA24769/` (GAME-004/004). The launcher renames a folder's older `CUSA03220.json`
and `shaders/CUSA03220*` (never over a newer file), and the runtime moves its old `_sd` and `download0`
into `user/savedata/CUSA24769/` at the first start (copied and checked, the old folder kept as
`_sd.moved-<date>`; see `core/libs/prx/libc/include/SaveLayout.hpp`).

## Online

The **Account** page holds the online account: your online ID, joining a friend's server with their invite code, hosting your own, and signing out. Nothing asks for an account at start; Online on Play without one points to it. The **Online** page hosts GT7's online service on this PC (code in `Online.cs`).

FEAT-GTS-291: GT7 has the same updater as GT Sport (`Updater.cs`, RyGT-Team/RyGT releases on GitHub; ryGT7's GitLab updater is gone). Settings > About > Updates has the check at start, the Stable, Prerelease and Nightly channels, Check now and Roll back. A newer build shows a notice and an **Update** button on the home view; it downloads the package, checks its SHA-256 and every file against the package's list, moves the files it replaces to `update\backup-<old version>`, copies the new ones in and restarts RyGTLauncher.exe. Only a package with GT7's files (`patches\CUSA24769.xml`) updates a ryGT7 folder; `user\`, `shaders\`, the converted game and the .ini files are never written. A ryGT7 folder from a GitLab release can't be updated this way until a RyGTS package for GT7 is published and installed in it.

- **Host:** with the online ID from the Account page, pick the address friends reach you at, then **Start hosting**. It starts
  `server\shadnet\shadnet.exe` (PSN sign-in) and `server\RyGTServer.exe` (GT7's online service and
  rooms), makes your account, and shows an invite code (`RYGT-...`: your address, the server's port
  and the invite token). For friends over the internet, press **Find my internet address** and forward
  TCP 7890, 31313 and 31315 and TCP and UDP 3658 on your router to this PC.
- **Join a friend** (on the Account page): your online ID and their invite code. It makes your account on their server and
  points GT7 at it.
- **Play online** sets `online=1` and starts the game; **Allow through firewall** adds Windows Firewall
  rules for `GT7.exe` (players' games connect to each other on port 3658) and the server ports.

The settings go into `CUSA24769.RyGT.ini` (`online`, `online_id`, `online_server`, `online_address`,
`game_log=1`, which also turns on the hook that signs GT7 in), `user\users.json` (player 1's shadNet
account) and the shadNet addresses in the game's config. See [the server README](../server/README.md#gt7).

## Build and check

Run `build.cmd <output-folder>` from a Windows command prompt. It builds `RyGTLauncher.exe` using the
C# compiler included with .NET Framework; it does not copy runtime libraries or game files.

Run `test-gt7.cmd <temporary-output-folder>` for synthetic setup regression checks. Optionally
provide an unpatched verified ELF and the expected patched ELF as the second and third arguments
to verify the conversion fix byte for byte. Or verify the Offline mode patch byte for byte with
`--offline <patch XML> <ELF after the conversion fix> <expected extended ELF> <GT7.exe converted from it> <expected patched GT7.exe>`.
The tests retain their temporary fixtures for inspection.

`RyGTLauncher.exe --snapshot <output.png> home --game gt7` renders the Home page; `settings` and `controls` select
the other pages. `RyGTLauncher.exe --setup --game gt7` performs setup using the paths in `CUSA24769.RyGT.ini`.

GPL-2.0-only, retaining the upstream launcher license.
