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
- Race rate (FEAT-GT7-317, `SHADGT_RACE_RATE`, the launcher's Race frame rate above 60; experimental,
  GT7 1.71 only): GT7 takes one step of its race per vblank, always 1/59.94 s long, so 60 Hz was the
  most it could show and a faster vblank only sped it up. With `61` to `240` an offline race shows up
  to that many pictures a second at its normal speed. For them it takes 120, 180 or 240 steps a
  second, each as much shorter. Its clock keeps ticks of 1/60 s, which lap times, rules and replays
  count, and each tick has to end with a step: a replay gets its frames then. 90 fps are every second
  one of 180 steps, 144 fps four out of five of 180. The way is flyingkangooroo's, from the VR work
  (PR 405). Physics and computer drivers cost the CPU as much more as there are steps; a race the PC
  cannot keep up with goes on with 60 fewer, down to the game's own 60. Motion is evenest at a rate
  the renderer can hold: then every picture shows as many steps as the next. Menus, replays and online
  races stay at 60, and `SHADGT_FPS_LOCK` does not hold such a race. A diagnostics build compares it
  with the game's own 60 in one race: `SHADGT_DIAG_RACE_RATE=20` lets them take turns of 20 s and logs
  the race clock, steps and pictures per second of each.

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

