<!-- SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project -->
<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# shadGT

# About

shadGT, branch `ryty-gpu`, is the renderer of [RyGT](https://github.com/RyGT-Team/RyGTS): **one
renderer for Gran Turismo Sport (CUSA03220) and Gran Turismo 7 (CUSA24769)**. The `ryty_gpu` target
builds it as `libSceVideoOut.prx` (Gnm driver, PM4 processing, Vulkan), plus shadPS4's audio, NP
and other libraries (`libSceAjm`, `libSceAudio3d`, `libSceNgs2`, `libSceZlib`, `libSceDiscMap`,
`libSceScreenShot`, `libSceNpAuth`). RyGT's one runtime and one launcher load the same build for
both games, from one folder.

The renderer tells the games apart at run time: `SHADGT_GAME=gts` or `gt7`, as the launcher sets
it, else the executable's name (`GT7.exe` is GT7). Each game's patches and defaults follow
(GAME-001 to GAME-008); everything it writes is named after the game's serial: its settings
`user\custom_configs\<serial>.json`, its `<serial>.RyGT.ini`, its shader stores and driver caches
`shaders\<serial>*` (GAME-004/005). The game window takes the game's own `sce_sys\icon0.png`
(FIX-SGT-037). shadgt7, the former GT7 renderer, is merged here; shared work is tagged SGT
(`FIX-SGT-###`), work for one game GTS or GT7.

## GT7

GT7 adds native rendering and compatibility fixes, including wave64 translation
that prevents overlapping crowd instance writes, and sparse texture uploads that preserve
resident streamed mip levels. These fixes were verified at Deep Forest. A fix for flickering night shadows at Yas Marina
(cached render targets reused after a memory remap) is included but not yet confirmed in game. Other tracks, updates,
and hardware may still have rendering errors or crashes.

## GT7 ultrawide, HUD editor, frame generation and fast flips

These come from dessierror's [wheel + ultrawide edition](https://gitlab.com/dessierror/rygt-7-online-build)
(its `renderer` branch, cherry-picked). Each is switchable; the switches are environment variables,
which the RyGT launcher sets from GT7's options (and its Advanced page, per game).

- Ultrawide (GT7-UW): with `GPU.aspect_ratio` wider than 16:9 in the game's custom config (or
  `SHADGT_ASPECT`), the scene is stretched over the window and the HUD is kept at 16:9 in the centre.
  A frame's draws into a display buffer after its first (the scene) go to two HUD pictures, one over
  black and one over white, and the post-processing pass lays them over the scene with the coverage
  the game blended them with. `SHADGT_HUD_SPLIT=0` turns the split off; `SHADGT_HUD_STREAM=0` records
  the draws over white in the main list, switching attachments per draw, instead of in a list of
  their own.
- HUD editor: F7 in a race (ultrawide only) shows the HUD pieces as boxes to drag and resize; Save
  writes `user\custom_configs\hud_layout.ini`. Placed pieces apply to race HUDs only (told apart by
  their multisampled track and course maps), not to menus.
- Prepared draws for GT7 (GT7-PREP): hooks on GT7's (CUSA24769 1.00) PGL job begin, end and fork,
  installed only with `SHADGT_NATIVE_PREPARE=1` or `SHADGT_NATIVE_SHADOW=1` and only when the
  executable's bytes match. Ended jobs are walked on `SHADGT_NATIVE_PREPARE_WORKERS` renderer threads
  (default 4; 0 walks on the job's thread, as before).
- DLSS multi-frame generation (GT-MFG): `SHADGT_DLSSG_FRAMES=1..5` generated frames a game frame
  (default 1, as before; more than 1 needs an RTX 50 and falls back to 1 when refused).
- Fast flips (GT-FF): enabled by default with the native renderer when FSR/DLSS frame generation
  is off. Frames can be presented between vblank ticks, after their GPU work finishes and subject
  to the existing flip-rate pacing. The game's vblank clock is unchanged. This reduces uneven
  presentation below the refresh rate; it does not increase rendering throughput.
  `SHADGT_FAST_FLIPS=0` restores presentation on vblank ticks. The explicit `=1` override is still
  available; other rendering modes and frame generation keep their previous default.
- Race rate (FEAT-GT7-317, `SHADGT_RACE_RATE`, the launcher's Race frame rate above 60;
  experimental, GT7 1.71 and 1.73): GT7 takes one step of its race per vblank, always 1/59.94 s long, so
  60 Hz was the most it could show and a faster vblank only sped it up. With `30` to `240` (`60` is
  the game's own) an offline race shows up to that many pictures a second at its normal speed, each
  with a race step of its own that is as long as the pictures are, or with two or more where that
  would be longer than the game's own: `30` is for graphics cards that do not reach 60. GT7 gets the
  vblank of a screen with a variable refresh rate for that: it comes when the renderer can begin the
  next picture. No step is much shorter than 1/240 s or longer than the game's own, so the physics
  get no length they have not been driven with, and from one to the next the length hardly changes.
  Every picture takes one update, because the game moves some things by a fixed share with each. Two
  parts of the physics only suit the game's own step. How the driveline twists let the driven wheels
  swing against the road above 60, which was heard, and the computer's cars shift up and down; two
  of its terms are now worked out as with that step. And where two cars meet the game works with a
  single point: with its own step they are some way in each other by then and it is near the middle
  of the door, with shorter ones it was where they touched first, so above 60 hits turned the car
  and threw it. Contacts are now looked for and solved once per tick, and only the motion has every
  step. The turn away from a wall that the game gives the player's car after a hard hit, some with
  each step, goes by the length of the step. Counters that took a step for 1/60 s go by the race's
  clock now, among them the path behind a car that gives others its slipstream, how long light
  damage lasts, how long a car is off the course or stuck until it is put back, and the time until
  the warning about the wrong way. The race's referee goes back over its last steps to judge flags,
  overtaking and hits, and gets one per tick. How far throttle, brake and handbrake go in a step is
  a table that the game makes when it sets a race up, with its own step; at 240 the brake was all
  the way down in 25 ms instead of 100, so the table is made anew for each length. Traction control
  goes by how fast a car's slide changes from step to step and mistook the pushes along a wall for a
  spin, so that is spread over a tick. The race's clock keeps ticks of 1/60 s, which rules and
  replays count; one that falls into a step comes with its end, and what the replay's recorder
  writes of the cars is turned back to the tick. Lap times come from a counter of whole 1/3000 s
  that left out what a step has over those, so above 60 laps were up to four hundredths too short;
  it now counts as much as the clock. A ghost's replay still has 60 frames a second, and the ghost
  is shown between two of them. The way is flyingkangooroo's, from the VR work (PR 405). With a
  slower graphics card the race keeps its speed down to 15 pictures a second. Physics and computer
  drivers cost the CPU as much more as there are updates; a PC that is too slow for more than 60
  pictures a second goes on with the game's own 60. Menus, also the pause menu, replays and online
  races stay at 60, and `SHADGT_FPS_LOCK` does not hold such a race. A diagnostics build compares it
  with the game's own 60 in one race: `SHADGT_DIAG_RACE_RATE=20` lets them take turns of 20 s and
  logs the race clock, pictures and steps per second of each.
- Race rate in GT Sport (FEAT-GTS-536, the same `SHADGT_RACE_RATE` and `SHADGT_DIAG_RACE_RATE`, the
  launcher's Race frame rate above 60; experimental, GT Sport 1.69): as in GT7, whose predecessor it is,
  and with the same limits. Its pictures come about the same way (`race_rate_frames.inl`), and the
  driveline, contacts, the turn away from a wall, the rate a slide begins with, the pedals of buttons
  and sticks, counters, lap times, replays and ghosts are corrected as there. Where GT7 asks how many
  steps 1/60 s has, GT Sport takes a step for 1.001/60 s in some sixty places of its physics; those get
  the length of the race's steps. The computer's drivers and the race's rules (positions, laps, flags,
  penalties) count in steps throughout and keep to 60 a second, once with each tick of the race's clock.

## Build

Clone with submodules. In a Visual Studio x64 developer environment with clang-cl, CMake,
Ninja, Python and the Windows SDK:

```
cmake --preset x64-Clang-Release -DSHADGT_RYTY_GPU=ON -DHAVE_ENDIAN_H=OFF
cmake --build Build/x64-Clang-Release --target ryty_gpu --parallel 8
```

This builds `libSceVideoOut.prx` and the other `libSce*.prx` listed above, for both games. They
all go in the game folder's `libs`, replacing the runtime build's libraries of the same names (some
of those are placeholders GT7 can't run on). The runtime, the launcher and the packaging are in
[RyGTS](https://github.com/RyGT-Team/RyGTS) (branch `development`), whose release packages carry
this renderer. The standalone shadGT emulator and historical GT Sport documentation remain inherited
source; use the RyGT launcher (`RyGTLauncher.exe`) to set up and run either game.

The wave64 guard regression test contains 512 synthetic checks and no dumped game shaders.
With tests enabled, its CMake target is shadgt_wave64_guard_regression.

## License and credits

Install the prerequisites in the [Windows build instructions](documents/building-windows.md):
Visual Studio C++ Build Tools, LLVM (`clang-cl`), CMake and Ninja. Use an x64 developer
shell with LLVM on `PATH`, then run from the repository root:

```powershell
git submodule update --init --recursive
cmake --preset x64-Clang-Release
cmake --build Build/x64-Clang-Release --target shadps4 --parallel 6
```

The resulting executable is `Build\x64-Clang-Release\shadGT.exe`.
The Windows preset enables LibreSSL's Windows endian compatibility path, including
the workaround needed by Clang 23. The internal CMake target is still named `shadps4`;
the application it produces is `shadGT.exe`.

To create a portable package, use `scripts/Make-GTSportPortable.ps1`. It also requires
an unpacked Qt launcher and an existing profile configuration; those local files
are not included in Git. See [Build tools setup](Build/TOOLS_SETUP.md) for the
development and capture tools.

`scripts/Run-GTSportPerformance.ps1` uses an isolated test profile and prints a
performance summary after exit. Supply your own `-GamePath`; the script's default
path is machine-specific. It currently also expects the diagnostic Vulkan SDK
directory to exist. `-DisablePerf <ids>` disables selected optimizations for comparisons.

The recorded GT Sport baseline uses Windows red-zone patching, `readbacks_mode` 1,
linear-image readback and pipeline caching. Fresh emulator profiles do not enable
all of these automatically; preserve the tested settings when packaging a build.

# Keyboard shortcuts

> [!NOTE]
> Some keyboards require holding **Fn** to use the function keys.

| Shortcut | Function |
|-------------|-------------|
F10 | FPS Counter
Ctrl+F10 | Video Debug Info
F11 | Fullscreen
F12 | Trigger RenderDoc Capture (or game-only screenshot if RenderDoc is unavailable)
Alt+F12 | Capture screenshot including HUD/dialog overlays


# Firmware files

Place firmware modules dumped from your PS4 in `user\sys_modules` beside the emulator.
GT Sport uses modules such as `libSceNgs2.sprx` for audio, `libSceJpegDec.sprx` for
image decoding, and `libSceJson2.sprx` and `libSceFont.sprx` for other game services.
These examples are not a complete firmware inventory. Missing modules can cause
missing audio, unavailable features or startup failures.

> [!IMPORTANT]
> The firmware modules and the game must be dumped from your own PlayStation 4 console.

# Credits

shadGT is built on [**shadPS4**](https://github.com/shadps4-emu/shadPS4) and would not exist
without the shadPS4 project and
[**all of its contributors**](https://github.com/shadps4-emu/shadPS4/graphs/contributors). The
emulator core, its libraries and almost all of the code here are their work; shadGT's changes are
listed in [GT_SPORT_OPTIMIZATION_LOG.md](GT_SPORT_OPTIMIZATION_LOG.md). The Qt launcher is the
[shadPS4 Qt launcher](https://github.com/shadps4-emu/shadps4-qtlauncher). The GT Sport 1.69 boot
patch is by Kravickas, from the shadPS4 game patch repository.

shadGT is not affiliated with the shadPS4 project, Sony Interactive Entertainment or Polyphony
Digital. Gran Turismo is a trademark of Sony Interactive Entertainment.

For shadGT-specific problems, report them in this repository's
[issue tracker](https://github.com/mlgprorektm8/shadPS4/issues), rather than the upstream
shadPS4 project. Include your build commit, game version, hardware, settings and a
description of how to reproduce the problem. Logs can contain local paths or account
information, so check them before sharing.

# License

Licensed under [GPL-2.0-or-later](LICENSE), like shadPS4.

