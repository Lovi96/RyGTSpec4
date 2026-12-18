# Camera Manager tests

These tests compile the actual Camera Manager sources from this repository's
`renderer` folder. They do not require game files or send force-feedback output.
They currently target Windows using Clang with the MSVC ABI and Windows SDK.

Initialize the renderer's submodules. `tests/runtime_stubs.h` stands in for the
renderer's game and display queries the camera runtime calls (FIX-SGT-317). With
the normal Windows Clang/SDK build environment active, configure this directory with:

```text
cmake -S renderer/camera-manager-tests -B build/camera-manager-tests -G Ninja -DSHADGT=<absolute-path-to-renderer> -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build/camera-manager-tests
ctest --test-dir build/camera-manager-tests --output-on-failure
```

For LLVM-MinGW's clang-cl distribution, also pass
`-DCMAKE_CXX_COMPILER_ARG1="--no-default-config --target=x86_64-pc-windows-msvc"`.
Use the same MSVC/SDK environment as the port's renderer build.

The fourteen suites cover input event routing, preset persistence and isolation,
camera-specific ranges, the Roof preset key, native vehicle and camera observation,
camera selection, live orbit with the menu open, real ImGui offscreen rendering,
window recovery, 1080p/4K bounds and resolution changes. Orbit regressions cover
centered sensitivity, continuous stick deadzone response, both axis directions,
independent inversion, global/per-car parity and legacy preset migration.

Executable validation tests cover the nine camera/helper function signatures,
all eight hook slots, PE section bounds and permissions, unrelated PE metadata,
unreadable/guarded memory, installation failures and hook rollback. They use a
synthetic image and do not execute game code. Optionally run
`camera_validation_tests <path-to-converted-GTSport.exe> [<path-to-converted-GT7.exe>]`
(`-` in place of GT Sport's to skip it) to validate local images after mapping
their sections and applying their PE relocations in private memory; the
executables on disk are not modified and are not part of the test payload.

GT7's driving cameras (FEAT-GT7-259) take one hook, on the onboard camera update.
The validation tests also validate and install it in a synthetic GT7 image.
`camera_gt7_runtime_tests` plays the game's update and checks each mount's view,
the menu's angle, height and distance, and that the game's own values go back into
a camera state before its next update (otherwise the chase view's distance would
add up from frame to frame). `camera_overlay_preview --gt7` draws GT7's menu.
Startup validation writes `logs/camera-validation.log` beside the game executable.
Each session appends signature results, all eight slot validations, successful
hook installations and the final ready/failure state. No per-frame logging is used.

Configure `renderer/camera-manager-tests/audit` separately with the same toolchain
and `-DSHADGT=<patched-shadGT-path>` to run the original adaptive-trigger installer
policy regression. It requires Python 3 and uses synthetic memory, not hardware.

These standalone tests do not replace RyGT's root `linux-release` test suite and
are not added to the existing CI workflow in this change.
