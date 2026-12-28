# RyGT Launcher changelog

The launcher (RyGTLauncher.exe, called RyGTS.exe before 0.3.1) is versioned on its own with semantic versioning
(MAJOR.MINOR.PATCH), separately from the game, emulator and release packages.
The version lives in `loader/Version.cs`. Pull requests add their lines under `## Unreleased` and leave
`Version.cs` alone (FIX-RT-065). At a release, `python3 ci/launcher_release.py` raises the patch number there,
names the Unreleased section with it and the date, and opens a new Unreleased section; CI fails when the newest
release here and `Version.cs` disagree.

## Unreleased

* FEAT-RT-173: both games' Graphics pages have the same Picture card: texture sharpness, shadow resolution, wet road
  reflections, car reflections and spectators, and in GT7 shadow distance. New are lower steps for weak graphics cards
  (shadows 512, car reflections 64 and 128, wet road reflections off or at half size, in GT7 shadows at half the distance),
  and in GT Sport everything but wet road reflections off, which was a checkbox. Each game keeps its own values.
* FEAT-GT7-334: GT7's Game page has a Power Pack switch, for players who own the pack: its ship is on the world map from
  the start. Off by default. It is the Advanced page's `SHADGT_GT7_POWER_PACK`, so one switched on there shows as on.
* FEAT-SGT-513: GT7's Graphics page has a Car reflections option: Game default (256), High (512) and Ultra (1024),
  for sharper reflections on the cars and in rear-view mirrors in PS4 Pro mode; it warns that Ultra is expensive (SHADGT_GT7_CUBE_PIXELS).
* FEAT-GT7-349: GT7's Display page has Units: a list each for speed and distance, weight, power, torque, fuel economy,
  temperature and car dimensions, so they no longer depend on the game language (SHADGT_GT7_UNITS).
* FEAT-SGT-511: GT7's Graphics page has a Wet road reflections option: Game default and 4x to 64x. The lights of
  far lamps on a wet road no longer come and go as the car moves; from 16x the reflections are sharper too
  (SHADGT_GT7_WET_MIRROR_SMOOTH).
* FEAT-GT7-899: GT7's Graphics page has a VR headset section: car detail (3.4 by default) and scenery detail.
* FIX-GT7-330: Play keeps a GT7 1.73 executable that a mod has edited. It ran Set up again and replaced the mod
  every time. A changed dump, update or offline profile still runs Set up again, which removes such a mod.
* FEAT-GT7-317: GT7's Race frame rate (Graphics page and RecompLauncher) also offers 90, 120, 144 and 240 fps.
  Above 60 the race is worked out anew for every picture (`SHADGT_RACE_RATE`), so it needs a fast processor.
  Experimental, for offline races in GT7 1.71; a line under the setting says so.
* FEAT-GT7-793: GT7 has a Rig page. It sends the car's data to SimHub (wind, bass shakers, dashboards) and to Simucube
  Tuner (the ActivePedal's own effects), registers GT7 with SimHub, and switches Qubic Manager (belt tensioners, motion)
  and Sensit Cockpit (haptic seats) to GT7 when the game starts. Every switch is off at first.
* FEAT-GT7-850: the Rig page can leave the engine's rumble out of the ActivePedal in GT7.
* FIX-GT7-851: SimHub's fans work from the first drive: GT7 is registered as soon as its switch is on, not only when the
  game starts, which was too late for SimHub to see it. Sensit Cockpit gets this PC's address for GT7 when it has none.
* FIX-RT-169: a Simucube 3 (Simucube Link Hub) is recognised as a wheel, with its force feedback, without setting
  anything by hand.
* GFX-GT7-452 to 456: GT7 in VR: signs seen through other cars' windows no longer smear while the cars turn, clear lamp covers show the lamp behind them in the sharp view (the Prius's rear lights were scrambled), opponents' turning rims blur instead of flickering, what a quick glance uncovers no longer starts as streaks, and trees on distant hills throw shadows in their own shape instead of squares (`SHADGT_GT7_FAR_SHADOW`, about 128 MB of video memory a map).
* FEAT-GT7-450: GT7's wheel page has Smoothing, for the force the renderer now plays without steps.
* FEAT-GT7-312: GT7 1.73 Set up and Play work through linked folders. An
  unrecognized gt7save.bin on its own triggers a warning. Migrations still
  reject links inside the save tree or the backup destination.
* FEAT-GT7-312: Settings > Game > GT7 saves shows the detected save and its folder.
  When both versions are present, choose which garage to use or cancel. Show details
  lists file dates, sizes and media indicators. The conversion dialog explains how to
  create a fresh 1.73 save.
* FEAT-GT7-319: Set up accepts GT7 1.71's original executable, as in the European edition (CUSA24767), and that
  edition with update 1.71. Until now 1.71 needed one CUSA24769 executable that already carried other edits.
  The bundled Offline mode patch is the same and is made for the original file.
* FEAT-GT7-315: Set up accepts the European GT7 (CUSA24767) with update 1.73, with the same offline profile as
  the US edition. Folders, saves and settings keep the CUSA24769 name. Base game and update must be the same
  edition. The Game page says which edition and update the selected folders hold and which are supported. The
  home page and GT7 saves show the edition's title ID, and the home page is current after Set up. RecompLauncher
  accepts the European folders too.
* FEAT-GT7-312: GT7 1.73 checks the selected executable, offline profile and converted game on Play.
  Both versions use only patches/CUSA24769.xml. Play refreshes a changed MOZA placeholder.
  Updating from 5024430d preserves an unchanged stock 1.71 setup. Save conversion,
  restore and relocation stop if the selected storage changes during confirmation.
* FEAT-GT7-313: Set up can rebuild a damaged local 1.73 reference index from the verified
  original. Compatible edited executables still require the same profile and input checks.
* FEAT-GT7-312: GT7 saves can archive progress, migrate older 1.73 names, convert 1.71 with a fresh
  1.73 reference, inspect media indicators, select local storage and restore verified backups.
* Defer online ping until the GT7 window is ready and ignore late callbacks on shutdown.
  A launcher startup failure now reports the diagnostic file location.
* FEAT-GT7-275, FIX-GT7-276: experimental setup for verified GT7 CUSA24769 1.73 dumps. Set up
  applies the matching Offline mode group to the converted executable and requires the MOZA placeholder.
  The Online play switch still controls how RyGT launches the game.
* FEAT-SGT-476: GT7's Graphics page has a Shadow distance option (Game default, Longer 2x, Longest 4x). It makes
  the first, sharpest real-time shadow cascade reach further from the car before the softer ones take over; the
  game gets it as SHADGT_GT7_SHADOW_RANGE.
* FEAT-SGT-477: GT7's Graphics page has a Shadow resolution option: Game default (1024), High (2048), Ultra (4096)
  and Extreme (8192). The game makes its real-time shadow cascades at that size (SHADGT_GT7_SHADOW_MAP_SIZE). While
  Extreme is selected, an accent line says it is very experimental, may lower the frame rate and uses about 1 GB
  more video memory.
* FEAT-GT7-322: GT7's Graphics page has a Spectators option (On, Off). Off loads every track without its crowd,
  which improves the frame rate a lot on start/finish straights; the game gets it as SHADGT_GT7_NO_SPECTATORS.
* FIX-GT7-269: GT7's graphics page sends the selected DLSS frame multiplier and upscaling quality to the renderer.
* FIX-RT-168: the Graphics page advises against AMD FSR for now. While an FSR upscaler or FSR frame generation is
  chosen, on GT7's page or GT Sport's, a warning line says several players report crashes with it, on NVIDIA
  cards too, and to leave it off until a fix is out. The settings themselves are unchanged.
* FIX-RT-166: under RecompLauncher, its crash report quotes the session's logs, not three lines of setup.log
  (RyGT #321). It quotes the newest .log under `logs`, and `logs\last-session.log` was a link to the game's
  stdout.log with that file's older time, so setup.log, written after the game ended, came first. last-session.log is
  now written last, one file with the session's setup.log, stdout.log and stderr.log (the game's crash report) and
  the exit code at the end; a log over 4 MiB goes in from its end. The whole logs stay in `logs\<serial>`.
* FIX-RT-157: GT Sport's "Rebuild translated shaders in the background after a renderer update" is off by default,
  as GT7's is. Checked, the game records each shader it translates for later rebuilds, which costs some time while
  playing (the renderer no longer records unless asked, FIX-SGT-364). Unchecked, shaders already recorded are still
  rebuilt after an update. A choice saved before is kept.
* FEAT-RT-154: the Game page has a Player section: a Player name (3 to 16 letters, digits, - or _), the user name the
  game gets from its user service (it is player 1's name in the controller ports window too), and a Country / region
  picker for your flag, player 1's country in user\users.json, which the game gets while signed in online; offline,
  GT7 shows it too (a game patch in place of its globe). Default keeps the defaults. A GT7 RyGTServer takes the
  country GT7 sends when it signs in, if it sends one.
* FIX-RT-153: under Wine the launcher no longer closes when the Controls page opens. To find the default bindings it
  loaded the renderer (`libs\libSceVideoOut.prx`) and freed it again, and Wine 11 aborts a program that frees the
  renderer's audio module without having played sound (exit code 3). The launcher now keeps the defaults itself; they
  are the renderer's, as before, since no renderer had what it looked for.
* FIX-RT-152: a game's log folder (`logs\<serial>`) no longer fills with empty logs. Under Wine the game writes to the
  launcher's console, and every start archived an empty `stdout.log` and `stderr.log`; a log a session left empty is
  now deleted instead, each log keeps its 20 newest archives, and the empty archives older launchers left go at the next
  start.
* FIX-RT-147: GT7 Set up no longer refuses a 1.71 game whose param.sfo has the update in APP_VER and 01.00 in VERSION
  (RyGT #259). Set up and the home page now take the higher of the two.
* FIX-RT-095: under Proton the launcher's text is no longer in a serif font and the settings button no longer shows an
  empty box. Proton replaces Segoe UI with Times New Roman and has no Bahnschrift, Consolas or Segoe MDL2 Assets, so the
  launcher now takes a font only if it is really installed, else Tahoma, and draws the gear itself. Buttons get their
  spaced capitals again. Windows is unchanged.
* FEAT-RT-096: the Display page has a Camera section that names the in-game camera menu's key, F4. In GT Sport the
  menu sets the field of view, height and distance of each view, the chase view's right-stick orbit and presets per
  car; in GT7 it sets the race view's field of view (FEAT-GT7-258, FEAT-SGT-316).
* FEAT-GT7-259: in GT7 the Display page's Camera section also names the camera menu's driving cameras: the field of
  view, height and distance of the cockpit, chase, bumper and bonnet views.
* FIX-RT-097: under plain Wine (not Proton) the launcher no longer shows boxes between the letters of its spaced
  capitals ("P□L□A□Y") or in place of its arrows and triangles. Tahoma has none of these characters, and Wine takes a
  missing character only from the fonts linked to Tahoma, which Proton's prefixes have and a plain Wine prefix does
  not. Under Wine the launcher now writes a symbol only where a font draws it: capitals without the hair space,
  "Up" or "X" for an arrow, » and × for → and ✕, and drawn triangles. Windows and Proton are unchanged.

## 0.4.1 - 2026-12-03

* No launcher changes: released with the rygt-2026-12-03 hotfix (AMD GPU losses, GT7 tyres on NVIDIA 600+ drivers, first Scapes photo).

## 0.4.0 - 2026-12-01

* FIX-RT-084: Discord finds the game when Play starts it. As the launcher's child, Discord showed RyGTLauncher.exe as
  "Gran Turismo Sport" and never hooked the game: no overlay, no clips, no stream. Discord remembers the name of the
  program that started a game even after it closes, so `cmd.exe` now starts the game (with the same settings) and
  closes, as when it is opened from Explorer. The launcher finds the game and still follows it to its end. Both games;
  unchanged under Wine and for a game folder whose path has a `%`.
* FEAT-RT-082: the games are now `Gran Turismo Sport.exe` and `Gran Turismo 7.exe`, so Task Manager, Steam, overlays
  and driver profiles show their real names. Setup builds the new names, and Play renames an existing `GTSport.exe` /
  `GT7.exe` with its `.sha256`, `.registry.json` and `.converted` files, only when the new name is free and the game
  isn't running, so nothing rebuilds. An exe already renamed by hand gets its `.sha256` and `.registry.json` moved
  after it too. The runtime, renderer, launcher (game checks, updater, Running checks) and
  tools accept both names, so a folder that still has the old name keeps working.
* FIX-RT-083: the page file check at Play reads Windows' page file setting (`PagingFiles`) whether it is stored as a
  multi-string or a plain string. With a plain `?:\pagefile.sys` (a page file set back to automatic), it read no page
  file at all and warned a 32 GB PC with 57 GB available that it had only 31 GB. When the setting is missing or
  unreadable, Play no longer warns.
* FEAT-RT-080: Play checks the page file. When RAM plus the page file comes to less than 32 GB (a fixed page file by
  its largest size, one Windows sizes itself by its size now, since Windows refuses memory while it grows it), an
  error (for both games, naming RyGT) says how much memory Windows can give, that shaders will compile very slowly
  and the game will crash ("The paging file is too small"), and that other programs can crash or freeze too, then asks
  for a custom page file with Initial and Maximum size high enough to reach 32 GB. Yes opens Windows' Virtual Memory settings (Performance Options, Advanced tab, Change, pressed by the
  launcher), No plays anyway (asked again only when the page file changes), Cancel doesn't start. Found with 16 GB of RAM and a fixed 4 GB page file: GT7 closed at a race start.
* FIX-RT-071: started by RecompLauncher (`RECOMPLAUNCHER=1`, RyGT #181), the launcher's own updater is off: no check
  at start or by hand, no Update or Roll back. About > Updates says "RecompLauncher keeps RyGT up to date." instead,
  since RecompLauncher installs and updates the folder itself. Started any other way, nothing changes.
* FIX-RT-072: packages carry GT Sport's settings (`user\custom_configs\CUSA03220.json`) and shadNet's settings
  (`server\shadnet\shadnet.cfg`) as defaults in `launcher\defaults\`, and the launcher copies each one into place at
  start only when the player has none. An update that unpacks over the folder (RecompLauncher's, RyGT #181) no longer
  resets GT Sport's settings or the shadNet keys the Online page made.
* FIX-RT-073: started by RecompLauncher, the launcher also makes each game session's log `logs\last-session.log`
  when the game closes (a hard link to `logs\<serial>\stdout.log`, or a copy where links aren't possible). RecompLauncher
  shows and sends the newest log at the top of `logs`, and each game's logs are a folder down. Started any other way,
  nothing changes.
* FIX-RT-074: started by RecompLauncher, the launcher closes when the game does and returns the game's exit code
  (written to `setup.log` too). RecompLauncher watches the launcher, not the game, so a crash now shows its crash
  report with the session's log, and quitting the game returns to it (and backs up the saves). Started any other way,
  the launcher stays open as before.
* FIX-RT-075: started by RecompLauncher, closing the launcher while the game runs only hides it; it ends with the
  game and its exit code (FIX-RT-074), so RecompLauncher no longer sees the session end while the game is still
  running. Windows shutting down or the Task Manager still close it. Started any other way, nothing changes.
* FIX-RT-076: `RyGTLauncher.exe --game gts|gt7` opens the launcher on that game (it only picked the game for Set up
  and snapshots before). RecompLauncher's GT Sport and GT7 tiles pass it, so each opens its own game.
* FEAT-RT-078: `RyGTLauncher.exe --play` presses Play by itself once the launcher is up (the same checks, progress and
  messages as a click, online play included), and the window minimizes once the game runs. Without a game set up it
  stays open as usual; holding Shift while it starts skips it. RecompLauncher's tiles pass it, so Play there starts the
  game. RecompLauncher's game page also shows each game's Display mode and FPS counter, and GT7's Race frame rate
  (written to `user\custom_configs\<serial>.json`, as the launcher's own pages do). Under RecompLauncher, a settings
  file it made first gets the package's missing default settings at the next start.
* FEAT-RT-079: RecompLauncher's game page has every launcher setting but the Advanced page's (each game's Display,
  Graphics, Shaders, wheel, About and GT7's Online and Trophies settings, and the controller's adaptive trigger and HD
  rumble strengths), written to the same files as the launcher's own pages; the rarely used ones are under its Show
  Advanced Options. Under RecompLauncher, the launcher lists this PC's Vulkan devices by name there. RecompLauncher's
  Set Up asks for each game's folders (game, update, system modules, fonts) and runs Set up without a window
  (`RyGTLauncher.exe --recomp-setup`), with its progress on RecompLauncher's setup screen.
* FIX-RT-077: in a RyGT folder where only GT7 is set up, GT7's home view shows its own blue picture again, not GT Sport's
  red one. A RyGT package's `launcher\background.png` is GT Sport's; it was taken for GT7's whenever `GTSport.exe` was
  missing (a rule from ryGT7's folders). Your own pictures, and a ryGT7 folder's, still show as before.

* FIX-GTS-530: GT Sport's home-screen and Scapes pictures at a Render resolution below 1080p fill the screen
  again, PS4 Pro mode included. They were cut off at the top left (853 x 480 at 720p). Its two readers that
  turn the scene size into floats now read its 1920 x 1080 constant there.
* FIX-GT7-203: GT7's title page at a Render resolution below 1080p (720p, 900p, or temporal DLSS / FSR's smaller
  scene) fills the screen again. It was cut off at the top left (853 x 480 at 720p) and its bottom links were
  missing; the world map's top bar was cut the same way, its text left floating. Six of GT7's readers of the
  scene size now read its 1920 x 1080 constant there, in PS4 Pro mode too.

* FIX-RT-064: a controller driver that faults while Windows reads it no longer closes the launcher (RyGT #153: an
  access violation in Windows' joystick read, joyGetPosEx, from the Controls page's live preview). The launcher stops
  reading controllers through Windows' joystick API for the rest of that session; everything else keeps working.

* FIX-RT-063: the setup log names each custom environment variable a game starts with, with its value
  ("2 custom environment variable(s) applied: SHADGT_EXAMPLE=1, RYGT_OTHER removed."), not just how many, so a
  bug report shows them without asking.

* FIX-RT-065: the launcher's version is raised at a release (`ci/launcher_release.py`), not in each pull
  request. Pull requests add their lines here, so two launcher pull requests no longer conflict on
  `loader/Version.cs`.

* FIX-RT-067: the `--snapshot-wheel` window rewrites only the wheel rows it owns, so a config-only joystick line stays
  in place, and both save paths write a single current wheel header when both games share a folder.
* FEAT-RT-056: the drawn wheel page has a 7-speed H-gate above the pedals, and both games list the
  `Gear1`..`Gear7`/`GearR` rows, so an H-shifter is bound and detected like any other wheel input.

## 0.3.31 - 2026-11-29

* FEAT-RT-062: one Controls page for both games, with GT Sport's HD rumble on it. GT Sport gets GT7's drawn page
  (controller, keyboard and wheel tabs) in place of its Controller ports, Button bindings, Steering wheel and
  HD rumble & adaptive triggers windows, and the Controller tab of both games has two new sections:
  - Adaptive triggers: overall, brake (L2), accelerator (R2), follows the car, ABS vibration (L2) and wheelspin
    vibration (R2). The old Feedback slider is its Overall.
  - HD rumble: overall, engine, road and kerbs, wheel lock and spin, gear changes, rev limiter, crashes and hits.
  - A Test button beside each slider plays that effect on the DualSense (tools\ryty-feel-test.exe), as the old
    window's did.

  Both games share these settings and the keyboard's player in `user\input_config\controller.json`, beside the
  bindings and deadzones (`default.ini`, already shared): a change in one game's Set up is the other's. The renderer
  reads that file first and the game's own config for anything it lacks. Still per game: the wheel
  (`<serial>.ryty-wheel.ini`), the controller ports and player names (the game writes them too), and GT7's
  background controller input.

  Settings move once, at the launcher's start, one line each in the setup log:
  - trigger strength and the keyboard's player (on both games' old pages): as the game picked last had them, its
    default when it never saved one (GT Sport's package ships 42% trigger strength; GT7's default is 100%);
  - the HD rumble and the other trigger settings (only on GT Sport's old window): GT Sport's, else GT7's.

  The games' configs keep their copies, so an older launcher or renderer still finds them.

## 0.3.30 - 2026-11-28

* FIX-RT-044: the updater tells a folder's renderer apart. The renderer is built in RyGT now (FEAT-RT-058), so
  Nightly is the newest package from RyGT's runs, with every runtime and renderer change. The installed
  renderer's commit is read from the renderer itself: a renderer copied into the folder by hand, or a package
  from before the move, shows in the version ("nightly 1a2b3c4d, renderer 5e6f7a8b"), and the same commit's
  nightly is offered to put the packaged one back. Releases tagged `rygt-<date>` are read as their date, like
  `gt-sport-<date>` ones.
* FEAT-RT-045: a nightly's changelog lists the commits since the installed build, one bullet each with the
  author in italics, under one Changes heading, instead of when and where it was built. A merge shows its pull
  request's title. With the renderer's history in RyGT, its commits are listed too.

## 0.3.29 - 2026-11-28

* FEAT-RT-041: GT7 with FSR 3.1 and a quality mode draws its scene below the output and rebuilds it in the frame
  before the HUD, as temporal DLSS does (with the renderer's FEAT-SGT-198), when amd_fidelityfx_vk.dll is there.
  - Temporal DLSS and FSR 3.1 size their output at any Screen shape (FEAT-RT-051's plan): 16:9, wider or taller.
    Played on 2026-11-28: 16:10, DLSS Balanced 1114 x 696 -> 1920 x 1200.
  - Both keep that layout with FSR 3.1 or NVIDIA frame generation.
  - Both work in PS4 Pro mode on a 1080p TV too (the renderer's FIX-SGT-250), and so does a native taller Screen
    shape there.

## 0.3.28 - 2026-11-28

* FIX-RT-053: GT7's taller scene asks the renderer first. A taller Screen shape on Native gave GT7 a
  1920 x 1200 scene on any renderer; one without the menus rendered at 16:9 inside that scene (shadGT
  FEAT-SGT-243) stretches the menus over the whole height. Without such a renderer GT7 now keeps its
  16:9 scene and the page says so, as for GT Sport. And a shape that follows the screen reaches GT7 as
  the output's own width:height (FEAT-RT-042's rule), not as "auto".
* FIX-RT-052: the Render resolution list says the size really rendered. With a Native screen shape the line
  still read "Game default" (the game's 1920 x 1080) while the scene was 1920 x 1200 on a 16:10 screen or
  2576 x 1080 on a 3440 x 1440 one. Each line now shows the scene for the chosen shape ("1920 x 1200",
  "3440 x 1440"), and "Game default" is the game's own 1920 x 1080 scene only; two lines that would render
  the same scene are shown once. The list holds 16:9 sizes
  only: ultrawide sizes come from Screen shape, and one saved by an older launcher or typed in Custom stays
  in the list as "(fixed shape)". The Shape rendering choices are shorter so that they fit the row.
* FEAT-RT-051: a Screen shape taller than 16:9 (16:10, 4:3) is rendered at that shape in both games. GT Sport
  where the renderer can (shadGT FEAT-SGT-210, its switch `RYGT_TALL_SCENE`); GT7 through the patches of its
  executable that already give it a native wide scene. With Shape rendering on Native, the scene
  keeps the 16:9 scene's width and gets more lines: 1920 x 1200 on a 16:10 screen, 1920 x 1440 on a 4:3 one,
  2560 x 1600 beside a 2560 x 1440 Render resolution, within 2160 lines and 4K's pixel count. Until now the
  1080-line scene was enlarged to the taller screen (11% in height at 16:10).
  - Refused with a message in PS4 Pro mode and with upscaling on (not played together); Stretched, or a
    renderer without the taller scene, keeps the 16:9 scene as before.
  - GT7's menus at 16:9 and its taller race view on such a screen come from the renderer's FIX-SGT-200 /
    FEAT-SGT-201 and the runtime's FEAT-GT7-202, as for the stretched shape.
  - When Native cannot apply (GT Sport with a renderer that has no taller scene), the preview says so.
  - The row added by FIX-RT-050 is named "Shape rendering" (it was "Wide picture"): it decides taller shapes too.
  Not played yet.
* FIX-RT-050: a Screen shape wider than 16:9 is rendered at that shape, in both games, and the Display page has
  the same rows for both. A new row, Shape rendering (`GPU.screen_stretch`), chooses how:
  - Native, the default: the scene is rendered at the screen's shape, at the Render resolution's height (1080
    lines for Game default: 2576 x 1080 on a 3440 x 1440 screen, 3840 x 1080 on a 32:9 one). GT7 patches its
    scene, GT Sport allocates its wide scene (WIDE-001). It needs upscaling off, base PS4 mode in GT7 and the
    Native renderer in GT Sport; when one is missing the preview and Play say so and name the way out.
  - Stretched, the old method: the game's 16:9 picture is widened over the screen (twice as wide on a 32:9
    screen, which shows). Fewer pixels to draw. A wide shape saved before this row existed stays stretched.
  - Both games list the same shapes: 16:9, match the window or display, 16:10, 4:3, 21:9, 32:9. A taller shape
    is drawn from the 16:9 scene in both games. In GT Sport it keeps the menus and the HUD 16:9 when the
    renderer has FEAT-SGT-203; with an older renderer they are stretched with the picture, which the preview says.
  - GT Sport's Screen shape row no longer turns grey beside a fixed Render resolution. Native works with any
    height; Stretched and the taller shapes are refused there with a message (never played together).
  - One decision, `RenderResolution.Plan`, for the preview and for Play, table-tested for both games.
  Not played yet.
* FIX-RT-049: the Screen shape setting (FEAT-RT-042) reads older profiles, follows the real screen, and exists
  for GT Sport.
  - Since 0.3.20 the launcher started every game at 16:9 whatever the profile said, so GT7's Ultrawide setting
    and GT Sport's "Fill the screen" were dropped without a word. A shape saved by those launchers
    (`GPU.aspect_ratio`) is read again while Render resolution is Game default, and shown as it is.
  - A named shape within 3.5% of the screen's real one follows the screen: "21:9" is 2.333, and the screens sold
    as 21:9 are 2.370 (2560 x 1080), 2.389 (3440 x 1440) and 2.400 (3840 x 1600).
  - GT Sport gets the row: 16:9, match the window or display, 16:10, 21:9, 32:9. Its old "Fill the screen"
    stretched the menus and the race HUD with the picture; on a screen wider than 16:9 the launcher now uses
    the renderer's wide picture on the game's own 16:9 scene (WIDE-001 with `wide_scene_alloc=false`): the
    race fills the screen, the menus stay 16:9 in the middle and the race HUD is not stretched (its sides sit
    at the screen's edges). It needs the Native renderer. Played at 3440 x 1440 on an RTX 4070 only, without
    upscaling. On a 16:10 screen that wide picture does not exist: 16:10 is the plain stretch there, the race
    view right and the menus and the HUD about 11% taller, which the preview says (not played). Both need
    Game default render resolution and are not applied on a PS4 Pro 4K TV; elsewhere GT Sport stays 16:9.
  - The Display preview says "Old method" when a wider shape stretches the game's 16:9 picture over the screen;
    an ultrawide Render resolution is sharper but needs upscaling off (and base PS4 mode in GT7). Known limit:
    in GT7 with DLSS, some menus lose their interface in this mode, a renderer defect (shadGT #152).
* FIX-RT-048: a game that cannot be started says why. A render resolution Play refuses (upscaling on, the old
  renderer, a wide size that does not fit the window, GT7 native ultrawide in Pro mode) only wrote a line to
  setup.log while the window kept reading "is starting". Play now shows the reason in a message and in the
  status line, and the Display page's preview shows it before Play, with upscaling and the renderer as they
  are saved. Auto in a 1920 x 1080 window is the game's own scene and is no longer refused with upscaling on,
  and a DLSS setting left on without the DLSS files (shown as off) no longer counts as upscaling.

## 0.3.26 - 2026-11-27

* FEAT-RT-042: GT7's Display page has a Screen shape setting (16:9, match the window or display, 16:10, 4:3,
  21:9, 32:9). The race view fills a screen of that shape: wider shows more to the sides, taller more above and
  below (with the runtime's FEAT-GT7-202 and the renderer's FIX-SGT-200 / FEAT-SGT-201). Menus stay 16:9. A
  native ultrawide render resolution, or RYGT_ASPECT / SHADGT_ASPECT set in Advanced, still takes over.

## 0.3.24 - 2026-11-26

* FIX-RT-037: GT7's Graphics page no longer has the "AMD graphics fix" box. The renderer's own AMD fixes made
  it unneeded; with it on, shaders loaded slower and RX 6000 cards could crash loading a race. A saved
  `amd_graphics_fix=true` is no longer read by the launcher or the runtime, so players who had it on get the
  default (off). `RYGT_AMD_SINGLE_SAMPLE_BARYCENTRIC` stays on the Advanced page for tests.

## 0.3.22 - 2026-11-26

* FEAT-RT-032: GT7's Display page gets a Game language setting (RyGT #113). The game follows the console's
  language, which was always English unless RTY_SYSTEM_LANGUAGE was set by hand; the chosen language is now
  passed as RYGT_SYSTEM_LANGUAGE.

## 0.3.21 - 2026-11-26

* FIX-RT-034: GT7 needs update 1.71, and the launcher now says so. The Game page's field reads
  "Update 1.71 (if separate)", the setup log names the update from the game's param.sfo
  (`VERSION`; `APP_VER` stays 01.00 in a merged dump), and Set up stops with a clear message
  for any other update instead of letting the game fail to start or crash.

## 0.3.20 - 2026-11-24

* FEAT-RT-031: In Display, choose a monitor mode or enter a custom window size. GT Sport and
  GT7 can match their native 16:9 scene to that output up to 3840 x 2160, or use
  an independent scene preset. Disable upscaling and experimental scene scaling
  to use a native scene profile. `RYGT_NATIVE_4K=0` disables the override for
  one launch and `RYGT_NATIVE_4K=1` selects the 4K reference.
* FEAT-RT-031: Add an experimental native Thrustmaster T300RS profile for GT7 and GT Sport.
  Each game saves its own wheel settings, with the old shared file as the initial settings.

## 0.3.19 - 2026-11-23

* FEAT-GT7-187/189: GT7 gets a Trophies page. It reads trophy files the player already extracted into
  user\trophy\<npCommId> (Xml\TROPCONF.XML, Xml\TROP.XML, Icons) and shows the trophy list with what is
  earned, the pop-up switch, a pop-up preview and a custom folder for cups, sounds and font. RyGT does not
  decrypt the game's trophy files and asks for no key; a trophy key file left by an earlier test build is
  deleted. The built-in cups, chimes and Inter font are embedded in RyGTLauncher.exe. GT7 only. Needs the
  renderer side (shadGT #75).

## 0.3.18 - 2026-11-22

* FIX-RT-029: Set up (GT7 and GT Sport) shows "Set up: decrypt your game dump first", naming the file, when a
  game or system module file is not a decrypted dump: a SELF with encrypted segments, a file with neither SELF
  nor ELF magic, or an ELF whose header tables point outside the file, which the converter rejected with
  "Invalid ELF section header table" (RyGT#87, an eboot.bin copied out of an FPKG folder). The launcher checks
  each prepared file the way the converter does before running it, and also reads the converter's log for
  those errors. Fake-signed (decrypted) SELF dumps are unchanged.

## 0.3.17 - 2026-11-22

* FIX-RT-028: GT Sport's Shaders page no longer offers "Shader objects (experimental)" or "Compile the
  shaders already seen on this PC at start, after a driver update" (the compile pack, which needed shader
  objects). Shader objects caused rendering issues and are off on every GPU; GT Sport now always starts with
  them off. Saved GPU.shader_objects and GPU.compile_pack entries are offered for removal as obsolete
  settings. The Advanced page can still set SHADGT_SHADER_OBJECT for a test.

## 0.3.16 - 2026-11-22

* FIX-RT-026: An archived log keeps its `.log` extension: `stdout-20261122T172045123Z.log` instead of
  `stdout.log.20261122T172045123Z` (also stderr, setup and the runtime's own rotation). GitHub refused to
  attach a file ending in a timestamp, so players could not upload the log of the session that failed.
  Archives from older builds keep their names.

## 0.3.15 - 2026-11-22

* FIX-RT-025: Add DLSS files accepts NVIDIA's nvngx_dlss.dll under Proton. Its company and description
  are read from the DLL itself: Wine Mono's FileVersionInfo left them empty, so the DLL was refused as
  "not an NVIDIA DLSS library". A file that can't be copied no longer stops the others, and the result
  lists what was not copied and why; before, a refused nvngx_dlss.dll said no files were found.

## 0.3.14 - 2026-11-22

* FEAT-GTS-527: Under GT Sport's HDR option, a hint says to also turn on HDR Output in the game
  (Options > Video Output), then to set the game's HDR Peak Brightness. With the launcher's option
  and Windows HDR on, the game still outputs SDR while its own setting is off. No line separates
  the hint from its option.

## 0.3.13 - 2026-11-22

* FIX-RT-024: When GT7's Set up cannot link a game file, it says so when the drive is not NTFS (exFAT or
  FAT32, often a removable drive): Windows links files only on NTFS, so keeping RyGT on the game's drive
  or turning on Developer Mode, which the message suggested alone, could not help. It also gives
  Windows' error code.

## 0.3.12 - 2026-11-21

* FIX-RT-022: GT7's Shaders page offers GT Sport's "Precompile shaders on the splash screen" instead of
  "Compile the shaders already seen on this PC at start, after a driver update", which compiled nothing:
  the compile pack holds shader object sets, and GT7 runs without shader objects. Off by default for GT7
  (the setting it already wrote): after a driver or renderer update the splash screen waits until every
  stored pipeline is built. It acts with a renderer that has shadGT's PERF-GT7-137.

## 0.3.11 - 2026-11-20

* FIX-RT-016: GT7 shows its blue picture in a fresh RyGT package too. launcherackground.png and logo.png
  (GT Sport's, which the package ships) went to both games while the folder had no game exe yet, before
  Set up; they are GT Sport's now unless the folder holds only GT7.exe (a ryGT7 release).

## 0.3.10 - 2026-11-20

* FIX-GTS-526: GT Sport's Graphics page says "PS4 Pro Mode", no longer "PS4 Pro Mode (BROKEN)".

## 0.3.9 - 2026-11-20

* FIX-GTS-491: After a GPU device loss, GT Sport and GT7 are no longer started again by the launcher.
  The interrupted session could not be resumed anyway; the restart hid the crash from the player
  and ran a second session under the first one's launch. The game's setup log
  (`logs\<serial>\setup.log`) now says when the device was lost and which log holds that session
  (its `stdout.log`, renamed `stdout.log.<UTC time>` at the next start).

## 0.3.8 - 2026-11-20

* FIX-RT-015: the packages are RyGT now: nightlies are RyGT-ci-<commit>.zip (RyGTS-ci- before) and the CI
  workflows are "RyGT Release/Diagnostics development build". The updater looks for RyGT-ci- nightlies and reads
  both RyGT- and the older RyGTS- package names, so installed folders still show their version.
  The repository is RyGT-Team/RyGT now (RyGT-Team/RyGTS before): the updater and the CI workflows use the
  new name (the workflows compared github.repository with the old one, so a push built development's tip).

## 0.3.7 - 2026-11-20

* FIX-RT-008: GT7 showed GT Sport's red picture in a shared folder: launcher\background.png (which the
  RyGTS package ships) and launcher\logo.png were used for both games. They are GT Sport's now while
  GTSport.exe is in the folder (a ryGT7-only folder keeps them for GT7); each game's own pictures go in
  launcher\<serial>, and GT7 otherwise shows its built-in blue picture again.
* FIX-RT-009: GT7's About page has GT Sport's notice too, with "Copyright © 2026 RyGT-Team."
* FIX-RT-010: one name and one icon for both games. The home caption no longer ends in "RYGTS FOR WINDOWS"
  or "RYGT7 FOR WINDOWS"; the version line, About, sidebar, folder rows, update notices, the update and
  roll back dialogs, the Changelog title and nightlies ("RyGT nightly") say RyGT. The window keeps the
  RyGT icon for GT7 too (GT7's own icon stays beside the player's ID). GT7's sidebar has Advanced above
  About, as GT Sport's does.
* FIX-RT-011: GT7's home caption and version line name its update ("UPDATE 1.71", "GT7 1.71": the
  VERSION in the game's param.sfo) instead of "PS4".
* FIX-RT-012: GT7 starts with SHADGT_SCRIPTS=0: patches\scripts holds GT Sport's replacement scripts
  (GALLERY.ADC, UI_KIT.ADC...), and in a shared folder the renderer served them to GT7 too.

## 0.3.6 - 2026-11-20

* FIX-RT-007: `--game` (snapshots and `--setup --game`) used the GT7 folder an older launcher saved in
  RyGT-Launcher.ini, so `--setup --game gt7` would have set GT7 up there instead of in the launcher's folder.
  It now uses the launcher's folder like the window does. And GT7 no longer reads GT Sport's
  user\custom_configs\CUSA03220.json when its own CUSA24769.json is missing and GTSport.exe shares the folder
  (the runtime's GameSerial.hpp; only a GT7 folder from before GAME-004 falls back to it).
  The Game page names a former GT7 folder only when it still holds GT7's files or saves.

## 0.3.5 - 2026-11-19

* FEAT-RT-006: RyGTS packages carry GT7's files too (libs\libSceTextToSpeech.prx, patches\CUSA24769.xml, and
  the server: RyGTServer.exe, libzstd.dll, shadNet and its data), so one RyGTS folder runs both games and
  GT7 updates with it. An update never replaces server\shadnet\shadnet.cfg, which holds the keys the
  Online page made. The Game page's GT7 hint names the update as the way to get them.

## 0.3.4 - 2026-11-19

* FEAT-RT-005: GT7 no longer has a folder of its own. Both games use the launcher's folder, since every
  file either game writes there follows its serial; the Game page's GT7 folder field is gone. GT7 is
  ready once that folder has GT7's files (libs\libSceTextToSpeech.prx, patches\CUSA24769.xml). A GT7
  folder an older launcher saved is no longer used; the Game page names it, so its saves and settings
  can be copied over.

## 0.3.3 - 2026-11-19

* FIX-GTS-271 (from rygt7 7dbe4e2, which came after the merged 6178d0b): GT7's online-service keys
  are no longer in RyGTServer or tools/vegas_decode.py. RyGTServer reads them from your own GT7
  eboot.bin, which the Online page passes when it starts hosting; without it, GT7's online service
  stays off. GT Sport is not affected.

## 0.3.2 - 2026-11-18

Brings 0.2.3 and 0.2.4 from development (the merge into FEAT-GTS-291's branch):

* FIX-GTS-294: Set up and Play no longer make the offline livery and decal scripts from the game's
  files. Reading them needed the game volumes' decryption keys, so adcpatch's all and extract
  commands and its GTToolsSharp dependency are removed too. Scripts already in patches\scripts
  are still used; adcpatch can still patch scripts you supply yourself.
* FIX-GTS-293: Set up and Play no longer copy shader programs out of the game's files. That step
  needed the game volumes' decryption keys, so adcpatch's shader commands (shaderindex,
  shadercodes, manifestpack, manifestprep, shaderpack, shaderprep) are removed too. Shaders now
  compile the first time they are needed, and the shader folder keeps them for later starts.

## 0.3.1 - 2026-11-15

* FEAT-GTS-291: The launcher is RyGT Launcher, RyGTLauncher.exe, for both games: the window title
  ("RyGT Launcher - Gran Turismo Sport", "RyGT Launcher - Gran Turismo 7"), the start screen's version
  line, Settings > About and the exe's version information name it. The releases keep their names:
  RyGTS (GT Sport's) and ryGT7 (GT7's). Both packages ship RyGTLauncher.exe instead of RyGTS.exe and
  RyGT7.exe.
* FEAT-GTS-291: Both games may share ONE folder (GTSport.exe and GT7.exe side by side): every name a game
  writes there follows its serial (CUSA03220 GT Sport, CUSA24769 GT7). The settings file is
  `<serial>.RyGT.ini` (CUSA03220.RyGT.ini, CUSA24769.RyGT.ini), read by the launcher and the runtime; GT7's
  RyGT7.ini and the RyGT.ini it mirrored into (with online play's keys) become one CUSA24769.RyGT.ini.
  Set up works in `convert\<serial>`, the game's /temp0 and /data are `temp0\<serial>` and `data\<serial>`
  (GT7's offline catalog `data\CUSA24769\gt7offline`), and the launcher's setup lines go to
  `logs\<serial>\setup.log`, no longer setup.log in the folder. At start and before Set up and Play the
  launcher moves a folder's old names (libc does the same at load for a game started directly), only
  where they are clearly the game's: RyGT.ini is renamed, GT7's two files merged and kept as
  `.moved-<date>`, folders moved into `<name>\<serial>` in three steps that a later start finishes if cut
  short. Nothing is deleted or overwritten; each step is in the setup log. Both packages ship the same
  libs\libSceMbus.prx. GT Sport may use a ryGT7 folder, and GT7's folder may be GT Sport's.
* FEAT-GTS-291: A folder updated by an older launcher still holds RyGTS.exe or RyGT7.exe. At start,
  RyGTLauncher.exe renames an older launcher in its own folder to RyGTS.exe.old or RyGT7.exe.old, only
  when the file's version information names the old launcher (product RyGTS or ryGT7); GTSport.exe,
  GT7.exe and other files are never touched. Players keep one launcher, and a shortcut to the old name
  fails instead of starting an outdated launcher: point it at RyGTLauncher.exe. A failed rename is
  written to the setup log and nothing else changes. Rolling back to a release from before
  RyGTLauncher.exe puts the old launcher back and starts it.
* FEAT-GTS-291: One updater for both games. GT7 uses the same updater as GT Sport (RyGT-Team/RyGTS
  releases on GitHub, Stable, Prerelease and Nightly channels, Changelog, roll back), with one Updates
  section in Settings > About; ryGT7's GitLab updater is gone. It updates the selected game's folder,
  and only from a package that has that game's files (GT Sport's CUSA03220.json, GT7's CUSA24769.xml),
  so one game's runtime is never installed over the other's. A ryGT7 folder from GitLab is shown with
  its version but isn't updated until a RyGTS package for GT7 is installed in it.

## 0.3.0 - 2026-11-15

* FEAT-GTS-290: One launcher for Gran Turismo Sport and Gran Turismo 7. The home view has a Game list;
  picking a game fades the launcher's accent (red GT Sport, blue GT7) and its pictures, and the settings
  become that game's. GT7 brings ryGT7's pages (Display, Graphics, Controls, Account, Online), its Set up
  (Offline mode patch) and its updates (GitLab). Each game keeps its own folder, exe, settings file
  (RyGT.ini, RyGT7.ini), launch environment and logs; the Game page lists both games' folders and files.
  RyGT-Launcher.ini beside RyGTS.exe remembers the game picked last and each game's folder; nothing in a
  GT Sport folder changes. Shared pages: Game, Shaders, About (with Updates), Advanced. `--setup` and
  `--snapshot` take `--game gts|gt7`. See loader/UNIFIED-LAUNCHER.md.

## 0.2.2 - 2026-11-15

* FEAT-GTS-287: Settings > About carries NVIDIA's DLSS attribution, as the NVIDIA RTX SDKs License
  asks of software shipping its NGX loader: the package now includes the DLSS plugin
  (dlss\ryGT_dlss.dll), which contains it. NVIDIA's runtime still comes from the download button.

## 0.2.1 - 2026-11-15

* FIX-GTS-286: A Changelog button beside Update opens the update's release notes as a list (headings,
  bullets and nested bullets, wrapped). Settings > About > Updates shows the whole installed version
  ("Launcher 0.2.1 (nightly 2a662886)"); its closing parenthesis was cut off.
* FIX-GTS-286: The updater found no GitHub release: it looked for tags starting gts- and packages
  named RyGTS-*.zip, and the releases are published as gt-sport-2026-11-15 with
  GTSport-Ryty-shadGT-2026-11-15.zip. It now takes both names, and the package with a .sha256 beside
  it. A build from the same commit as the installed one is not offered again on another channel
  (today's release is the newest nightly). Packages whose BUILD_INFO.txt names the commit
  source_commit are recognised. The update channel is Stable by default now that RyGTS publishes
  releases (it was Nightly while there were none).

## 0.2.0 - 2026-11-14

* FEAT-GTS-284: Shaders from the shared shader manifest. When tools\adcpatch\shader-manifest.bin is
  there (adcpatch manifestpack: the records of shader translations and the pipeline recipes RyGT's
  players have built, no shader code, and the index of where each program is in the game's files), Set
  up, and a start after a newer one is shipped, writes it into the shaders folder and copies each
  recorded program out of this PC's game files (adcpatch manifestprep; about a minute the first time,
  seconds after). The game is then started with shader pre-translation on, so the shaders are translated
  and their pipelines built on the splash screen (shadGT FEAT-GTS-470/471).
* FEAT-GTS-285: "Rebuild translated shaders in the background after a renderer update" is on by default,
  as shader pre-translation is in the renderer now (shadGT FEAT-GTS-478); unchecking it turns it off.

## 0.1.8 - 2026-11-13

* FEAT-GTS-280: Controls has a new HD rumble & adaptive triggers window (it replaces the Trigger strength
  slider, which moved into it). A slider per effect, 0-200% with 0 turning it off: HD rumble overall, engine,
  road and kerbs, wheel slip, gear changes, rev limiter and impacts; trigger strength, brake and accelerator
  resistance, how much the resistance follows speed, braking and revs, ABS (wheel-lock) and wheelspin
  vibration. Changes apply while playing. Each effect has a Test button that plays it on the DualSense
  through tools\ryty-feel-test.exe (from the renderer), game running or not.

## 0.1.7 - 2026-11-13

* FEAT-GTS-277: The Advanced page splits the switches under a header row per prefix: Renderer (SHADGT_),
  Renderer and runtime (SHARED_), Runtime (RYGT_), each over its groups. Its count line names the
  renderer build by its git describe (shadGT FEAT-GTS-417) instead of the file's date, which stays for older builds.
* FEAT-GTS-276: On the Advanced page, a switch that takes only a fixed set of values (kind `choice` in
  the renderer's table, shadGT FEAT-GTS-416) is a dropdown instead of a text box where other values were
  ignored: Default, then each value with its meaning. It is saved as soon as a value is picked.
* FEAT-GTS-275: Switches are named after where they take effect: SHADGT_ for the renderer, RYGT_ for
  the runtime, SHARED_ for both (shadGT FEAT-GTS-415). The launcher sets and lists the new names (the
  Advanced page also finds SHARED_ switches). At start, switches saved under an old name the
  installed build no longer reads are listed in the obsolete-settings question ("Update obsolete
  settings?"): Yes renames them, No keeps them. A profile saved before loads with the new names.
  Family rows show the family's name without "_*".

## 0.1.6 - 2026-11-13

* FEAT-GTS-274: On the Advanced page, switches of a group whose names share their first two words
  (RYGT_PARALLEL_*, RYGT_NATIVE_*, SHADGT_DIAG_*, ...) sit under one family row, closed at first,
  instead of scattered through the list; in each group the families come first, then the other
  switches. The row shows how many switches it holds and how many are
  changed; a click anywhere on it opens or closes it, except on the row's own switch when the
  family is named after one (RYGT_NATIVE), which still flips as usual. Right and Left open and
  close it from the keyboard. Searching or "Only changed" opens the families with a match, and a
  column sort lists every switch flat.

## 0.1.5 - 2026-11-13

* FEAT-GTS-273: Settings > About shows the copyright notice ("Copyright © 2026 RyGT-Team.") and
  "Gran Turismo is a trademark of Sony Interactive Entertainment. This project is independent of
  Sony and Polyphony Digital."

## 0.1.4 - 2026-11-13

* FEAT-GTS-272: The launcher updates itself (from ryGT7's updater), on one of three channels
  (Settings > About > Updates > "Update channel"): Stable, the newest GitHub release; Prerelease,
  the newest release or prerelease; and Nightly (the default while RyGTS has no releases), the
  newest successful build of development. At start ("Check for updates at start", on by default)
  it asks GitHub for the newest build on the channel and, when it is not the installed one, the
  home view offers it with an Update button. Nightlies are downloaded through nightly.link
  (GitHub's own artifact download needs a signed-in account). The package is checked against its
  SHA-256 and every file against its checksum list, and installed over the program files; the
  game, saves, settings, profiles and caches are never touched. The replaced files are kept in
  update\backup-<version> for Roll back.

## 0.1.3 - 2026-11-13

* FEAT-GTS-271: The Advanced page also lists the runtime's switches (libkernel, libc,
  libSceAvPlayer, libSceUserService, libSceNpAuth, ...): it reads every `libs\*.prx`, not only the
  renderer, including names the runtime reads as UTF-16 (`RYGT_USER_NAME`, `RYGT_APP0_LAYERS`).
  Their descriptions come from shadGT's table like the renderer's. The page is built the first
  time it is opened, so the launcher starts as fast as before.

* FEAT-GTS-270: Profiles on the Advanced page. A dropdown of saved profiles with Save and Load
  next to it: Save keeps the current switches and other variables under a name
  (`launcher\profiles\<name>.ini`, the same `env=` lines as `RyGT.ini`), Load replaces them with a
  profile's, to swap between configurations instead of tracking several similar switches by hand.

## 0.1.2 - 2026-11-12

* FEAT-GTS-266: The Advanced page (the renderer's experimental switches) is hidden by default. It
  appears once "Show the Advanced page" is turned on under Logging (`show_advanced=1` in `RyGT.ini`);
  switches set there keep applying when it is hidden again.

## 0.1.1 - 2026-11-12

* New launcher look, ported from ryGT7's launcher: a full-window home view with the
  background pictures (slowly drifting, and fading between `launcherackground*.png`
  when there are several), the title or `launcher\logo.png`, Play and a settings button.
* The settings open on their own view with a sidebar of pages: Game (files, Set up and
  its log), Display, Graphics, Shaders, Controls, Advanced and About (folders, logging,
  and showing the Advanced page). The top tabs and the quick-access panel are gone.
* Settings are full-width rows with switches, drop-downs and sliders under spaced
  capital headings; buttons are outlined, and views change with a short fade.
* Every setting is kept with the same keys and files; only where it is shown changed.
* The native renderer is no longer experimental and is now the default renderer. Installs
  that never picked a renderer switch to it on the next Play; a saved choice of the old
  renderer is kept.
* When the game's config has entries nothing reads any more (so far `GPU.quality_preset`,
  replaced by System memory), the launcher asks on opening whether to remove them, with
  "Don't show again" (`prompt_obsolete` in `RyGT.ini`).
* Set up no longer links the game's files into `app0` (Explorer counted the links as a second
  copy of the game): the game reads them from the game and update folders. Links left by earlier
  versions are removed; copies are kept. The RyGTS folder can be on any drive.

## 0.1.0 - 2026-11-11

* First tracked launcher version.
* The version is in the exe's file properties (File version, Product version),
  in the launcher window, and on the first line of `setup.log`.
* CI packages record it as `launcher_version` in their build information.
