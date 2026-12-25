# GT7 VR: what the PS4 version still has

Static analysis of GT7 1.71 (CUSA24769), 2026-12-18. Addresses are the ELF's; the converted
executable has them at +0x10000. What was tried in the running game is under "Live tests"; the rest
is from reading the code.

## Found

| What | Where |
| --- | --- |
| Frame loop, with the VR mode changes | `0x304f4a0` |
| VR switch request `(frames, on, no_headset)` | `0x30550c0` |
| Display settings' VR mode (0 off, 1 headset, 2 no headset), applied to the switch | object `+0x78`, read by `0x27923d0` |
| Head pose getter (`sceVrTrackerGetResult`, or a fixed pose without a headset) | `0x3456bf0` |
| Present to the headset: `sceHmdReprojectionStart` (stereo), `...Start2dVr` (flat) | `0x3456eb0`, `0x3457060` |
| Race renderer, which says whether it wants stereo | `0x1ede070` |
| Race script calls `setVRInRaceEnabled`, `setForceVREnabled` | race object `+0x9ea81`, `+0x9ea82` |

Flags:

| Address | Meaning |
| --- | --- |
| `0x62df608` | VR on (any kind) |
| `0x62df609` | flat "cinema" picture; stereo is `608 && !609` |
| `0x62df60a` | no headset: fixed pose, no `sceHmdReprojection*` calls |
| `0x640c200` | head tracked |
| `0x640c201` | the scene wants stereo |
| `0x640c150`, `0x640c160` | head rotation and position |
| `0x640c170`-`0x640c1a0` | the two eyes' rotations and positions |
| `0x640c1b0` | field of view tangents |

The loop takes stereo when `200` and `201` are both set. The race renderer sets `201` from
`setForceVREnabled`, or from bit 22 of the camera's flags together with `setVRInRaceEnabled`
(probably the cockpit view only: to be checked).

## Missing

The startup code is gone: `sceHmdInitialize315`, `sceHmdOpen`, `sceHmdGetFieldOfView`,
`sceHmdReprojectionInitialize`, `...SetDisplayBuffers`, `sceVrTrackerInit` and others are imported
but have no callers, so answering them in `libSceHmd` would not be enough. The mode without a
headset needs none of them.

The second eye's interface surface is gone too: the interface's drawing context has one per eye
(`+0x780`, `+0x790`), and every write to `+0x790` found sets it to null. It is read at `0x1a1597a` and
`0x1947a56`.

## Live tests

2026-12-18, in a race from the cockpit, installed build bc3e176b3 (the tip of `development`):

- `0x640c201` (the scene wants stereo) was already 1 with VR off.
- The first request was undone at once: the display request at FrameManager `+0x164` rests at 0, is
  taken after the VR one and turns VR off. It has to be -1.
- With that, VR came on after 32 ms and stereo (`609` = 0) after 50 ms. Then the game crashed reading
  null at `0x18e44c4`, called from `0x1a1593a`: the missing second eye surface above.
- Second run, with both eyes given the first surface (two bytes, see the probe): **stereo works**, no
  crash in the first seconds of watching. The window shows the two eyes side by side, squeezed, with
  part of the normal picture still in the rest of the window (nothing redraws it). Lens mask, wheel,
  arms and mirrors are drawn; the HUD is small in both eyes. The window counter read 31 to 42 fps.
- Values read while it ran: eye size 1344x1512 (`0x58fc094`); eye positions -0.03 and +0.03 m
  (`0x640c180`, `0x640c1a0`), so `170`/`180` is the left eye and `190`/`1a0` the right; tangents per
  eye, left -1.207 / 1.181 / 1.263 / -1.263 (`0x640c1b0`) and the right one mirrored (`0x640c1c0`).
  That is the same form as OpenXR's eye poses and field of view.

- The same session lost the GPU device in the second the race was left with stereo still
  on (`nvlddmkm` 153; DIAG-206: invalid read at `0x59ff000`). `RytyGtsInRace` falls only five seconds
  after that. Cause not found; stereo has to be off by then.

## The headset (FEAT-GT7-300)

`renderer/ryty_gpu/ryty_vr.cpp`, off unless `SHADGT_VR=1`, built only with
`-DRYGT_OPENXR_SDK=<OpenXR-SDK source>` (release 1.1.65 used). How it works:

- **Pose**: the getter `0x3456bf0` is hooked and answers OpenXR's head and eye poses; the hook also
  writes the field of view tangents (`0x640c1b0`, `0x640c1c0`) and their half height (`0x640c1d0`),
  which the frame loop fills with constants just before the call. The getter's layout: `+0x20` left eye,
  `+0x40` right, `+0x60` head, each a position and a quaternion (absolute, not relative to the head).
- **Pairing**: the getter's second argument is the index (0-2) of the two-layer picture the frame will
  draw its eyes into (descriptors at `0x62df3e0`, 0x40 bytes each, address / 256 first; layer 0 left,
  layer 1 right). At the flip, the one drawn last is this frame's, and is shown with the pose kept for it.
- **Output**: the recorder copies the picture; a thread of its own, with a Vulkan queue of its own, runs
  the OpenXR frame loop at the headset's rate and shows the newest finished copy.
- **Switching**: on at the countdown, off when the race is over, read from the race module's state
  (GAME-006's fields, pauses included: `RytyGt7RaceOnTrack`). Not by "the race module runs": it also runs
  behind the menu before a race, after the finish and in replays, where VR mode draws a small flat picture
  over the old one and flickers. Going off in the moment the pause menu opened lost the GPU device once
  (invalid read at `0x5b8e000`, like the one below 2026-12-18), so a pause keeps stereo. Cause not found.
  The second eye's interface surface is patched at start.
- **Elsewhere** the game's flat picture is shown on a 2.4 m wide screen, 2 m away.
- **Recentre**: when the headset is first in use, when stereo goes on, with Home, and with Options held for 0.7 s on a
  controller or a wheel (FEAT-GT7-789, `HoldOptions` in `ryty_wheel.cpp`). The game opens its pause menu when the button goes
  down, so in the headset it gets a short press only once that is over, and a long one not at all.

Lines starting `[vr]` in stderr.log tell what it did, with the frame rates every ten seconds.

`-DRYGT_VR_DEV=ON` adds test words in the file `SHADGT_VR_TEST` names: `keep`, `off`, `shots` (dumps what
the headset gets).

Tested 2026-12-19 on a Varjo XR-4, quick race at Northern Isle: menus, the pre-race menu, stereo in the
cockpit (dumped eye pictures: right view per eye, colours), the pause menu in stereo, Retry, and leaving the
race from the pause menu seven times. 30 to 60 stereo pictures a second, 90 frames in the headset.

Seen in the headset the same day: stereo from inside the car once the race starts.

Retry used to lose the GPU device within 1 to 6 retries. Cause: the ultrawide HUD split (it draws the HUD a
second time into pictures of its own), which the window's shape turns on and which does not know the eye
pictures. `SHADGT_GPU_MARKERS=1` named its extra draw as the unfinished work. It is off in VR
(`HudSplitOn`); the same fault had made larger eye pictures fail at random.

## Picture quality

- **Eye size**: `SHADGT_VR_EYE_PIXELS` (960-4096, square) replaces the game's 960x1080 base size at
  `0x1783300`; everything else in a race is sized by it.
- **Memory**: all of a race's pictures lie in one block, 176 MiB (443 on a Pro), asked for at `0x27ba9e0`.
  It is full at about 2200x2200; the next picture asked for, the 256x256 reflection cube, is then missing
  and the game reads null (`0x27eb7f3`, `0x1a157c1`). The block is enlarged with the eye size.
- **Foveated rendering**: `VK_KHR_fragment_shading_rate` with one image of rates per eye (16x16 pixel tiles),
  written at each flip from `XR_EXT_eye_gaze_interaction`: full detail within 12 degrees of the gaze, 2x2 to
  25, 4x4 beyond; 20 and 35 around the middle when the eyes are not tracked. Only for passes that draw both
  eyes at full size with depth: without depth they put the picture together, and coarse there made every
  edge blocky for no gain. `SHADGT_VR_FOVEATION=0` turns it off. Test words: `look` (gaze 30 degrees right),
  `norates`, `allrates`.

Northern Isle, RTX 5090, standing car, pictures a second from the game:

| Eye size | Foveated | Full detail |
| --- | --- | --- |
| 3072 | 51 | 51 |
| 4096 | 42 | 39 to 41 |

At 3072 and below resolution is not the limit: see "What limits the frame rate".

A Retry can bring a display request of the game's own, which clears `0x62df608` but not `0x62df60a`; stereo
is on only while both are set, and is asked for again otherwise.

## What limits the frame rate

Measured 2026-12-19, Northern Isle, standing car, RTX 5090, diagnostics build (`-DSHADGT_DIAGNOSTICS=ON`)
with `SHADGT_DIAG_GPU_TIME=1` (GPU time by kind of work, `GPU-KIND`; each command list, `GPU-LIST`) and
`SHADGT_PROFILE=1`.

| Eye size | GPU time a frame | Frame time |
| --- | --- | --- |
| 1344 | 12.4 to 12.6 ms | 16.8 to 17.4 ms |
| 2048 | 14.1 to 14.4 ms | 17.5 to 19 ms |
| 4096 | 21.0 ms | 23 to 25 ms |

- About 12 ms of GPU time does not depend on the eye size: some 1600 draws into the eyes, 160 dispatches,
  mirrors, reflections, shadows, and about 540 places where the GPU drains (2 ms in segments with no work).
- At 2048 the recorder is the limit: 17 ms recording and 4 ms waiting in a frame, the GPU idle for 6 of it
  (medians of 16 whole frames). Two thirds of the recorder's samples are draws, a third finding their
  buffers and textures (`BindStages`). `Binder` has work for 3 % of its samples, `VkCommands` waits for 62 %.
- At 4096 the GPU is the limit.
- `SHADGT_PARALLEL_RECORDING=1` (with EXTENDED, VERTEX, 4 workers, with and without RING): no gain. It moves
  the writing of commands, not the binding. Same for `SHADGT_STAGE_WORKERS`, which native mode does not use.
- 60 Hz vblank and the 60 fps race lock: see "90 Hz races".

## 90 Hz races

The race takes one step per display refresh: 1/60 s of physics and one tick of its clock, whatever the
refresh rate. Raising only the rate makes the race run faster. In stereo races the refresh rate is now
`SHADGT_VR_RATE` (90; up to 120; 60 or less turns this off) and the race's 60 fps lock is ignored:

- `0x1ee71c0` fills the step's settings (`+0x10` length, `+0x24` ticks, `+0x28` steps this frame); hooked to
  make a step one refresh long. Three more modules hold 1/60 s as a constant: `0x1e9a637`, `0x1edc112`,
  `0x1eedf68`.
- Clock ticks stay 1/60 s everywhere (lap times, rules, replays), so a third of the steps give none. The
  choice is made in the step function `0x1f1d320`, at `0x1f1fea2`.
- The cars' places follow the clock in milliseconds (`0x2440e40`). With ticks alone they moved at 2/3 of
  their speed, so the 11 conversions there also add the time since the last tick.

Checked 2026-12-19 at 1344 an eye: the clock went from 2.300 to 11.916 s in 9.6 s, the cars covered 0.994 to
0.995 of what their speed says. The game made 54 to 69 pictures a second, where 60 was the ceiling before;
building a frame is the limit now.

## The interface leans with the car

On a banked turn the panels in the car were rotated by the whole lean (35 degrees at Northern Isle). The eyes'
view is made at `0x276b370` from the camera's angles, with or without its lean, by the byte `+0x24` of the
view object. The scene sets it; the panels (`0x36dbd30`) and the marks on cars (`0x3707580`) cleared it. Both
now set it: `xor eax, eax` at `0x36dbed0` and `0x3709e6e` became `mov al, 1`. `0x252a410` also clears it; what
that is for is not known, and it was left alone.

## The sharp view (`SHADGT_VR_FOCUS=1`)

`ryty_vr_focus.cpp`. A part of each eye's picture, 2048 pixels for 42 degrees, the density the headset asks
for, is drawn a second time. The headset gets both as one layer of four views (`XR_VARJO_quad_views`), and the
runtime puts the sharp pair over the wide one. (Without that extension: a second projection layer with a soft
edge. Varjo's runtime gives a second layer its own mask of hidden corners, black around the sharp part: seen
in a screenshot. Pictures read back from the layers do not show it, only what the headset
shows does: the Varjo Base window.) It follows the gaze; without eye tracking it stays in the middle. Its side is the wide one's
(`SHADGT_VR_EYE_PIXELS`, 2048 if not given), so that the sizes the game keeps in constants hold in both.

- Each eye-size pass's commands are kept and run again with the viewport enlarged, into "twins" of its targets.
  What reads the picture so far by an interpolated place keeps the wide picture: right place, only coarse.
- Three full-screen steps read the twins, with constants changed (a copy of the buffer, a few floats written):
  fog `fe46fd51` (32 to 35: pixel of a place), smoothing over time `5ab75ff4` (14, 15: pixels the motion is
  multiplied with; 24, 25: where the history lies, moved when the view moves), final colour `df75f23b`
  (72 to 75 and 40 to 43: places in the glow and the overlay). Values are read back some frames later.
- The last two are drawn with three vertices of their own: the game's mesh leaves out the corners.
- The interface's seven shaders look the depth up by pixel and get the twin's.
- Both eyes share one viewport, so straight ahead must be at the same place in both pictures. The game is
  given equal angles to both sides (XR-4: 57 and 57 degrees instead of 57 and 45), a fifth fewer pixels a degree.
- The aim changes in the command stream (`CmdBuf::Invoke`): commands are replayed on another thread.

Checked 2026-12-19, RTX 5090, by pictures from the headset's layers, looking ahead, to the side, with a moving
pretended gaze; race, Retry, Exit and 3 more Retries in a normal build, twins steady at 360 MiB. Standing at
Northern Isle at 2048: 13.4 ms of GPU time and 55 to 60 pictures a second without it, 17.8 ms and 44 to 47
with it; driving off at the start 34 to 38. Drawing the covered part of the wide view coarsely gained nothing.

## Four views (the design before it)

Wide 2048x2048 plus a focus view of about 2200x2200 at the headset's density per eye: 9 million pixels an
eye, against 16.8 at 4096 and 41.7 at what the headset asks for. From the table (0.5 ms per million pixels
an eye) about 17 ms of GPU time, up to 24 if all geometry and compute work doubles.

- In stereo the game doubles a draw's count (`0x3612f52`) and its shader picks the eye's layer, so one
  command draws both eyes. (Wrong for most draws, seen 2026-12-22: 1,050 to 1,800 draws a picture came once
  per eye. PERF-GT7-714 joins those.) Four layers and twice the instances would add no commands for the recorder.
- The focus view has the wide one's eye position, so its clip position is the wide one's times a scale plus
  an offset times w. The vertex shader translation can add that; the game's matrices stay.
- The hard part is everything that works on the finished picture: compute and full-screen passes read depth
  and colour by pixel and turn depth into a position with the wide view's constants. They need a second run
  with the focus view's pictures and constants, and their history (motion, exposure) kept apart.
- The other way, the game's race renderer run twice a frame, gets those right by itself but doubles the
  recorder's work, which is the limit already.
- Output: OpenXR's quad views (`XR_VARJO_quad_views`), gaze from the runtime; to be checked on the headset.

### Cost test (before the full-screen steps were done)

It takes over Vulkan's command functions, keeps each eye-size two-layer pass's commands and runs them again
after the pass into pictures of their own, with the viewport and scissor enlarged about the middle (the same
as the scale and offset above) and without foveation. `SHADGT_VR_FOCUS_TEST=1`, `SHADGT_VR_FOCUS_PIXELS`,
then the words `twin`, `twincs`, `twinshot`, `twinlog` in `SHADGT_VR_TEST`'s file.

Northern Isle, car standing, focus at the headset's density (6496 across the whole view), same race on and off:

| Wide | Focus | GPU ms, off | GPU ms, with focus and its compute | Pictures/s, off | Pictures/s, with |
|---|---|---|---|---|---|
| 1344 | 2048 (32% of the width) | 12.2-12.6 | 17.1-17.7 | 56-60 | 46.5-48 |
| 1344 | 2560 (39%) | 12.4-13.1 | 18.1-19.0 | 54-59 | 43.5-46 |
| 2048 | 2048 | 14.1-14.7 | about 19.4 (18.6-19.0 plus 0.6 of compute not repeated) | 53-55 | 44 |
| 2048 | 2560 | 14.1-14.7 | 20.5-20.7 | 52-55 | 41 |

- The scene passes come out right, with full detail. Full-screen steps after them still read the wide view's
  pictures, so the finished focus picture is blocky: they need the twins bound and their constants changed.
- Only one compute shader grows with the eye's size (`0xabe484108a360b66`: 0.45 ms at 1344, 0.78 at 2048,
  2.68 at 4096). At a 1344 wide view `twincs` repeats it at the wide view's size, so add 0.3-0.8 ms.
- Repeating recorded commands costs the recorder nothing: this works without doubled instances.

Order: the focus view by repeating commands, its full-screen and compute steps, quad views output; then threads
for the binding and the fixed 12 ms, for a margin above 45.

## Not tested or not done

- A race driven to its finish, replays, other cameras than the cockpit in stereo.
- At 90 Hz: the pause menu, the finish, replays, online races, menus after a race, a lap driven by hand.
- The marks above other cars on a banked turn, after the lean fix.
- The game's window shows the two eyes squeezed and cropped while stereo is on.
- Foveated rendering and the sharp view with a real gaze: tested with a pretended one and the middle only.
- The sharp view at night, in rain, in other cars and on other tracks.
- HDR output on the flat screen, frame generation, and what DLSS does to two views.

## Spray and smoke in squares (GFX-GT7-787)

The game draws spray, smoke and dust into 160 x 213 texels an eye and lays them over the picture with ps df9189f9: four texels
at random places up to four texels away, by a tile of noise, weighed by depth, evened out by its smoothing over time. In the
sharp view a texel is some 25 pixels wide and a number of the noise three: squares behind every wheel. `vr_spray.frag` takes
its place (`SprayPatch`): nine texels, a quadratic B-spline, the depth counting in proportion to the distance. The step is in
`kSteps` as one that looks the depth up by pixel, so the sharp view uses its own. `SHADGT_VR_SPRAY=0`: the game's.
Pictures, High Speed Ring in rain (build 769): the game's has blocks over the wiper and bands behind cars, ours
neither; the wiper's jagged pieces in rain were these blocks. Fine specks beside wheels are in both.

## Black when the head is far from the driver's place

The game fades the scene to black (the interface stays) when the head's *position* leaves a small box
around the driver's place, and back in when it returns. Measured 2026-12-19 with a held pretended pose (words
`x=`, `y=`, `z=` in cm, `yaw=`, `pitch=` in degrees, `swing`, with `shots`), brightness of the left eye, 42 at
rest: 10 cm right, up or back 40, 31, 40; 20 cm right, down or back 0; 20 cm left 35, forward 48, up 23;
50 cm up 0. Turning 40 degrees or nodding 15 never did it. Not a renderer fault: the same without
foveation. Home makes the place the head is at the middle again. The code that does it was not found; the
helmet test `0x2498ad0` and the sound listener `0x1eeb840` use the pose too, but are not it.

## Draws a frame, and what was cut (2026-12-19)

2026-12-19, standing in a race at 2048 with the sharp view, RTX 5090, while another program used about half the GPU,
so pictures a second are rough; counts and the recorder's time per frame are not affected as much.

- The limit is the recorder's thread: 19 to 20 ms a frame, 60 % of it in draws. Not shader compilation: while
  standing no build thread is busy. The game waits for a frame's end on the GPU before it submits the next.
- A frame has 4200 to 4450 draws, 231 to 246 passes, 214 to 244 dispatches. Word `passcount` (builds with
  `RYGT_VR_DEV`) prints them by size: eyes 2700 draws, mirrors (1024x256, both eyes) 800 and 104 dispatches,
  shadows 420.
- Scenery culled on the CPU (`SHADGT_GT7_OCCLUSION=cpu`, GAME-003): 28 became 35 and 36 became 41 pictures a
  second in two pairs of runs. Now the default with `SHADGT_VR=1`. No scenery seen missing, standing only.
- Mirrors every other frame (`SHADGT_VR_MIRROR_HALF`, on): draws a frame alternate between about 4500 and 3700.
  The mirrors kept a correct picture. Their dispatches still run.
- `SHADGT_NATIVE_PREPARE=1` with `_FORCE=1`: runs, no gain (22 ms of recorder a frame).
- A release build should have `RYGT_RELEASE_LTO_PGO` on, as upstream's (about 50 instead of 47 pictures a second,
  few runs).
- Not retried: a second GPU queue for compute (`exp/async-compute`), more recording threads: no gain. Fences or
  the frame's end told early: crashed.

### Without other programs running (2026-12-19)

Same place, pictures a second: before the cuts about 45, with LTO, CPU culling and half the mirrors about 56.
Now the card is the limit (recorder 10 to 12 ms of an 18 ms frame). `SHADGT_DIAG_GPU_TIME=1`, diagnostics build,
card time is the sum of the timed segments:

| Eyes | Sharp view | Card, ms a frame | Pictures/s |
|---|---|---|---|
| 2048 | on | 15 to 16.7 | 53 to 55 |
| 2048 | off | 10.8 | 66 to 71 |
| 1024 | on | 12.4 | 65 |
| 1024 | off | 8.2 | 75 to 79 |

- 90 a second (11.1 ms) is therefore out of reach with a smaller picture alone. Of each eye drawing roughly 2 to
  3 ms do not depend on the pixels, 0.4 to 1.5 ms do. Another 4.5 ms are dispatches and small steps between them.
- In some reports the shadow passes take 1.4 instead of 0.2 ms. Not theirs: it comes and goes within one run and the
  picture rate does not follow. Probably other work on the card at that moment.
- No gain: `SHADGT_NATIVE_NEXT=1`, `SHADGT_ASYNC_DESCRIPTOR_UPDATES=1`, `SHADGT_CORE_OWNERS=2`,
  `SHADGT_DIAG_NO_DRAW_BARRIERS=1`.
- Not done: leaving draws out of the sharp view that fall outside it. The only test at hand (samples passed in earlier
  frames) is out of date at every eye or head movement and would leave holes; at most about 2 ms.
- `SHADGT_VR_HALF_RATE=1`: each picture for exactly two refreshes (45 a second at 90 Hz), by pacing the flips and
  by the headset's thread not taking a picture before its time. `SHADGT_FPS_LOCK` does nothing in a race at 90 Hz.
  The log counts for how many refreshes pictures were shown. Word `half` in builds with `RYGT_VR_DEV`.
  Standing: 88 to 99 % of pictures for exactly two. 3 rounds and 12 Retries passed with 2048 eyes and the sharp view;
  not driven yet.

### The per-frame memory in video memory (PERF-GT7-303)

The card was about 80 % busy at only 170 to 180 W of 575 W: it waited for small reads over PCIe. GT7 keeps constants
and instance data in a ring at 0x200000000; a frame binds about 15,000 shader buffers there, from only 168 pages of
16 KB. `per_frame_shadow.h` keeps a copy of that ring in video memory, laid out the same, and refreshes a page once per
upload epoch (about 500 page copies a frame). On by default in VR; `SHADGT_GT7_FRAME_COPY=0` turns it off.

One run per setting, 2048 eyes, sharp view, race start, standing:

| | Copy off | Copy on |
|---|---|---|
| Eye passes, card (diagnostics build) | 12.5 ms | 6.2 ms |
| All passes, card (diagnostics build) | 15.5 ms | 9.0 ms |
| Pictures/s, diagnostics build | 36 to 42 | 39 to 49 |
| Pictures/s, release build | 41 to 46 | 45 to 56 (sampled about 10 s later in the race) |

- Mode 1 (reads only) and mode 2 (GPU writes into the copy too) give the same picture rate.
- Shader buffers without a size are kept fresh for 64 KB from their start (`SHADGT_GT7_FRAME_COPY_REACH`).
  `SHADGT_DIAG_FRAME_COPY_POISON=1` fills what is not fresh with NaN: no visible fault in four pictures of one race start.
- The picture rate rises less than the card time falls: the recorder's thread is the limit. Timeline of the diagnostics
  build: it has no idle time in the first 16 ms of a 23.5 ms frame. The other two busy threads mostly wait (the binder
  works for about 4 % of its time, the Vulkan command thread waits for about 35 %).
- The copying cost the recorder about 8 % of its time, so the Vulkan command thread does it now (PERF-GT7-304), in pages of
  4 KB: 5.5 to 5.9 MB instead of about 8 a frame. Diagnostics build, one run each: the frame was recorded after 17.8
  instead of 20.5 ms and was 21.0 instead of 23.5 ms long in the timed part; pictures a second 42 to 52 against 43 to 50,
  so no clear gain there. `SHADGT_GT7_FRAME_COPY_THREAD=0`: the recorder copies.
- Card time left (diagnostics build): draws into the eyes 4.7 ms, compute 2.5 ms, about 290 empty steps between barriers 1.9 ms.
- Release build with `SHADGT_VR_HALF_RATE=1`: 2 rounds and 10 Retries passed. Not driven; night, rain and replays not tested.
- `SHADGT_DIAG_PER_FRAME=1` (diagnostics build) counts the reads, writes and pages.

PS4 Pro mode: the game turns motion blur off itself in VR (`0x1c00888` to `0x1c01aaf`), whatever the preset says.
The eyes are full 2048x2048 targets with one sample. Pro mode is needed for them: the race's block of pictures is
443 MiB there and 176 without. The preset's options (`SHADGT_NEO_EXTRAS=none`, `lod`, not set) make no difference
in draws a frame or pictures a second, standing. Checkerboard rendering touches only the flat picture: with
`SHADGT_NEO_TV=1080` (no checkerboard; flat picture 1920x1080 instead of 3200x1800) the eyes' pictures look the same, and
neither has a pattern of doubled pixels (neighbour differences, even against odd, 0.96 to 1.02; 2026-12-21).

### One half of the processor, no early depth pass, answers sooner (PERF-GT7-307 to 309)

Release build with test words, 2048 eyes, sharp view, race start, standing, one run per setting, Ryzen 9950X3D2 (two dies
with a 96 MB level 3 cache each). Pictures a second in five windows of the same start:

| | pictures/s |
|---|---|
| all processors | 44 to 54 |
| first half only (mask `FFFF`) | 54 to 56 |
| second half only (mask `FFFF0000`) | 57 65 60 59 65 |
| second half and a third of the first (`FFFFFF00`) | 63 to 65 (70 in the same race without the third) |
| second half, one thread per core (`55550000`) | 35 to 39 |
| second half, no early depth pass | 61 70 64 63 70 |
| the same, compute answers batched for 0.25 instead of 2 ms | 61 71 72 66 70 |

- `SHADGT_VR_CPU_HALF`: 0 off, 1, 2... that level 3 cache; not set: the largest, of equals the last. Only where one has
  16 threads or more, only while a race is in the headset, and never when the process was limited from outside.
  The threads pass every draw along; across the two caches that cost a quarter of the rate.
- `SHADGT_VR_NO_DEPTH_FILL=0` brings the early depth pass back: about 470 draws a frame that cover 6,500 pixels.
- `SHADGT_NATIVE_FENCE_BATCH_MS` is 0.25 in VR if not given.
- The frame after the first of these (40 frames): 18.6 ms, command list decoded after 14.0, recorded after 14.6, card done
  after 18.5. The recorder is no longer the limit: the game's own part, its waits for compute answers and the card's end are.
- No gain: copying meshes to video memory (`SHADGT_GT7_MESH_COPY=1`), fills as transfers, feeding the card one submit
  ahead, simpler or coarser mirrors, flat bindings on the binder's thread, no glow draws.
- The early frame end (word `early`) crashed the game as soon as it was switched on. Motion smoothing (`SHADGT_VR_SMOOTH=1`) with
  half rate fell to 29 to 34 pictures a second and showed no made-up frames: leave it off.
- Built in, nothing set (release build to play with): 58 68 64 61 69. 2 rounds and 12 Retries passed. Not driven.

### The menus in the headset's own views (FEAT-GT7-318)

The flat pictures (3200x1800) went to the headset as a quad layer. The Varjo compositor draws such a layer coarsely, so
letters were soft. Now a compute shader (`vr_panel.comp`) draws the same panel, 2.4 m wide and 2 m away, into both eyes'
views for every headset frame: a wide view of 2048x2048 and a sharp one at the density the headset asks for, where the
eyes look. Without the sharp view there is one view of 4096x4096. If the pipeline cannot be built, the quad layer is used.
Checked by dumped pictures of the title screen and by race starts; not looked at through the headset yet.

### Frames that overlap, and the card's share (PERF-GT7-311 to 319)

Diagnostics build, 2048 eyes unless given, the same race start, one run per setting, average of five windows. Two equal runs
differ by about 5 %, so only the larger steps say something. All of these are off unless set.

| | pictures/s |
|---|---|
| nothing set | 60 and 65 |
| wide view 1536, sharp view 2048 (`SHADGT_VR_EYE_PIXELS=1536 SHADGT_VR_SHARP_PIXELS=2048`) | 64 |
| `SHADGT_VR_LATE_COMPLETION=1` alone | 60 |
| 1536/2048, late completion, `SHADGT_ANSWER_SPIN_US=2000`, `SHADGT_VR_HELPERS_AWAY=1`, particles every 2nd frame (`SHADGT_VR_EFFECTS_EVERY=2`) | 71, 71, 72 |
| the same with `SHADGT_VR_WIDE_WITHOUT=92b3458d`, `SHADGT_GT7_FILL_TRANSFER=1` and `SHADGT_COMPUTE_BARRIERS=1` | 74 |
| the same, wide view 1280 | 74 |
| without those three, sharp view 1024 | 77 |
| particles frozen, 1024/1024 | 74 |

- The picture on the monitor cost nothing that could be measured then (`SHADGT_VR_MONITOR_EVERY`); on 24 December, with the card the limit, 3.5 % (see below).
- A wide view of 1024 floods the left eye with yellow glow; 1280 and up do not. Cause not known.
- `SHADGT_VR_WIDE_WITHOUT=92b3458d` leaves the glow of lamps out of the wide view: visible at night, not looked at yet.
- All of it together (1536/2048): 2 rounds and 12 Retries passed; the new menus with nothing set: 1 round. Not driven.

## Which stage sets the pace (DIAG-GT7-322, 2026-12-20)

`SHADGT_SLOW_RECORDER`, `_COMMANDS`, `_BINDER` (percent of the stage's own time), `SHADGT_SLOW_DECODER` (ns a job) and
`SHADGT_SLOW_SUBMIT` (us a game frame, needs `SHADGT_VR_LATE_COMPLETION=1`) slow one stage down; for measuring only, off when unset.
One run each, about 2 ms a frame added, all particles and lamp glow, 1536 wide and 2048 sharp, pictures per second:
none 72.1, recorder 70.7, Vulkan commands 71.0, binder 72.2, decoder 71.3, submit thread 73.8. Two equal runs differ by about 5 %,
so no renderer thread sets the pace. In the race the game has the card for 84 % of the time, at 221 W of 575 W.

Tried and dropped: a thread that looks buffers and textures up ahead of the recorder (no wrong answer in 12.8 million, no gain:
69.9 against 70.4), and sorting particles without waiting (no gain).

## The particles on the card's compute queue, meshes in video memory (PERF-GT7-318, 2026-12-20)

`SHADGT_VR_PARTICLE_QUEUE=1` (off when unset; on a monitor with an NVIDIA card on, PERF-GT7-329) sends the dispatches of the particles' ring to the card's compute queue. The game
waits for four of its answers a frame, one after the other; on the graphics queue each waits behind the eye pictures. Only in a race
in the headset. The ring is found by its first program (e91f7a6f), because its queue number changes between starts. Graphics work
waits for the compute lists before it. A dispatch stays with the graphics when it reads a picture filled in this frame, writes memory
the graphics still uses, or uses the global counters. `SHADGT_ASYNC_QUEUES` (bits) names other queues by hand.

1536 wide, 2048 sharp, all particles and lamp glow, pictures per second (windows 2 to 5 of one race start, standing):

| | pictures/s |
|---|---|
| without | 73.2, 73.5, 74.2 |
| particles' ring on the compute queue | 77.6, 77.7 |
| all compute queues there (`SHADGT_ASYNC_QUEUES=0xfffe`) | 72.8 |
| particles frozen (the most this can give) | 79.9 |
| no sharp view, 1024 wide | 76 and 88 (not explained) |
| the same with particles frozen | 89.6, at the limit of 90 |

`SHADGT_GT7_MESH_COPY=1`: the shadow passes and one scenery pass read a mesh of 12,078 triangles from main memory every time.
With the copy the passes of one frame take 6.1 instead of 8.0 ms, but the picture rate moves by less than two runs differ.

### The hang in dark races, solved (PERF-GT7-351, 2026-12-20)

With the queue every dark race (night, dawn) lost the card within about two minutes: a list on the compute queue was
submitted, waited for nothing any more and its first dispatch never started, with the card idle (5 % load). Daylight races ran.

Cause: GT7 tests each headlight with a point in an occlusion query and hides its glare by the count (FIX-SGT-314). The
counts were copied with `VK_QUERY_RESULT_WAIT_BIT`. With that copy and no conditional rendering the card still hung; with
neither queries nor that wait it did not. Why the driver hangs on it is not known.

Now, with the queue on, the counts are copied without the wait, behind a full barrier; a count that is not there draws the
glare; the queries are reset one flush later. The barrier must reach all commands: with copies only as its second half 24,864 of
25,000 counts were not there, with all commands 14. `SHADGT_OCCLUSION_MODE`: 0 with the wait (default without the queue), 1
without (default with it), 2 and 3 for tests. `SHADGT_OCCLUSION_CHECK=1` in test builds counts what is there.

Release build, driving, pictures per second, one run each: Northern Isle night 81.6 (without the queue 76.2), noon 77.6 (74.4),
Lago Maggiore dawn 81.0. Not tested with the queue: rain, replays, long sessions.

`SHADGT_VR_PARTICLE_QUEUE=4` (the same lists on the graphics queue) with `SHADGT_HOLD_LISTS=2|3` is there for tests: 73.7 to 75.8
at noon against 72.0, less than the queue gives. It hung the same way before this fix and was not tried again since.

Stars outside the sharp window are left out of the sharp view (`SHADGT_VR_STAR_SKIP_SHARP`, on): 0.06 to 0.12 ms a frame.

### Pictures made and pictures shown (PERF-GT7-357/358, 2026-12-20)

A 57 s timeline showed the game starting 87 frames a second while the headset got 77 different ones: each refresh took the newest
finished picture, so of two finished within one refresh one was dropped, and the next refresh had none. In stereo at the full
rate the pictures are now shown in their order with at most one left waiting (`SHADGT_VR_IN_ORDER=0`: the newest, as before).
The presenter also no longer adds 0.5 ms to the interval when its queue is empty (86 a second at most for a game right at 90).

Northern Isle noon, shown pictures a second, one run each: 76.8 before, 85.3 in order, 86.7 with the plain pacing. As defaults:
Northern Isle noon 85.9 and night 87.5, Lago Maggiore dawn 89.9 and day 89.6.

The price: a picture that had to wait is one refresh (11 ms) older when it is shown, in 10 to 75 % of the refreshes. The log's rate line has both
numbers now ("made"), and how often one was left waiting. Rates in this file from before this point count shown pictures with
the newest always taken: differences between settings were partly hidden by the losses.

## Judged by driving, and the stars (PERF-GT7-332, 2026-12-20)

Standing on the grid and driving have different limits; changes are judged by driving now. 1536 wide, 2048 sharp, particle queue off,
pictures per second: noon 73.3, 75.9, 75.5; night 80.4, 80.6. Two equal runs differ by up to about 5 %.

The game draws its star catalogue (123,160 stars, pixel shader 92b3458d) in full daylight too, as 564 small draws a frame and view.
`SkipStars` in `ryty_vr.cpp` works out on the CPU, from the same constants as the shader, whether any star of a draw can light a
pixel, and leaves the draw out if none can: 131 of 564 stay. One run each at noon with the particle queue on: 79.6 with, 71.8 without.
At night 614 draws were checked against their pixel counts: 488 left out, none of which lit a pixel. `SHADGT_VR_STAR_SKIP=0` draws all.

Without gain: shading rates inside the sharp view (74.4 and 74.2 against 73.4).

## PS5 graphics and anti-aliasing (GFX-GT7-360 to 363, 2026-12-20)

What the PS4 game holds of the PS5's look, and what fits into 90. Release build, 2048 eyes, sharp view,
Northern Isle at noon (the slowest place), one run each, pictures a second over six windows.

- **No anti-aliasing in the eyes.** The game's temporal pass (pixel shader 0xcfa125dd) drew only the flat
  1920x1080 picture before the race, never the eyes: every edge reached the headset with one sample. The
  post-effect setup (from 0x1bfdd80) keeps the mode at 0 in stereo with a je at 0x1bfe7e8;
  `SHADGT_VR_GAME_TAA=3` nops it, and the pass then draws on each 2048 eye (about two a frame), sized
  for the eye by the game itself. 87.7 -> 86.7. The flag +0x5f9 must stay as the game sets it: 1 sends the
  frame down a scaled path without the pass (values 1 and 2 of the switch, flat picture lost too).
  Not yet seen: ghosting with a real head and gaze, and the sharp view's own history when the gaze moves.
- `SHADGT_VR_JITTER=1` (GFX-GT7-366): the game jitters only its flat camera, so in the eyes its TAA saw
  the same picture each frame and smoothed nothing still. The scene's draws into the eyes (2-layer depth
  target) now move their viewports by a Halton(2,3) sub-pixel offset of the 2048 eye, chosen between two
  frames where the sharp view is aimed; the sharp view follows by its own viewport. The TAA (ps cfa125dd)
  un-jitters by its constants 20/21: they get c20 = -2 jx, c21 = 2 jy, written into the copy the draw
  binds (its constants skip the prepared bindings, the memo and the frame shadow, and are snapshotted).
  Jittering the eye cameras instead (their tangents) flickered twice as much: their motion vectors carry
  the jitter. Parked, same scene with jitter off then on: edge flicker 7.8 -> 8.5 (2.1 -> 11.3 with the
  constants left at zero); fence posts, the dash line and the sky lose their stair-steps. Northern Isle
  noon: 86.4 -> 86.1. Test word `nojit` turns it off for a moment (burst shots: `burst`).
- `SHADGT_VR_SHARPEN=0..1` (GFX-GT7-365): contrast-adaptive sharpening in the eyes' post pass. 2026-12-21, Sunday Cup start,
  sharp view, within one burst (words `sharp0`, `sharp3`, `sharp6`, `sharp10` with the pass on): 0.6 makes trees, fence mesh,
  banner text and far cars clearly crisper, no halos seen. Real headset, Tokyo traffic with cars 3.4 and wide 1280: 0.6 gives 87-91,
  no cost seen. Not yet checked: whether it brings back shimmer on thin lines in motion.
- `SHADGT_TEXTURE_LOD_BIAS` (GFX-GT7-001) is what the smudged look needed: the finer texture levels are loaded, but the
  samplers (bias 0) pick coarser ones than the TAA with its moving samples can show. Sunday Cup start, sharp view, sharpening
  0.6, road grain (mean step between neighbours): 0 0.61, -0.5 1.15, -1 2.08, -1.5 2.87. -0.5 makes the small print on banners
  readable; from -1 on the fence's mesh breaks into rings. Startup only; pictures with texview.py. Shimmer in motion not measured.
  Real headset, Tokyo traffic, -0.5, one run: 85-91 with one dip to 80 over five seconds, card 88-93 % (without it 87-91, 78-88 %).
- Grain (GFX-GT7-432): one sample a pixel, and the sharpening made its noise and the shadows' weave on the road stronger.
  `SHADGT_VR_SHARP_DENSITY=1.5` with `SHADGT_VR_SHARPEN=0.3`: the sharp view's 2048 pixels cover 30 degrees around the gaze instead of
  44, so 1.5 x 1.5 of them make one of the headset's. Parked in Tokyo, at the headset's density (stripepark.sh, dense.py), flicker:
  as it was (density 1, sharpening 0.6) 5.9, sharpening 0 3.3, density 1.25 4.0, 1.5 4.0, 1.5 with 0.3 3.5. Lines and signs smooth.
  Real headset, Tokyo traffic, 16:9, one run each: 2048 81-91, card 86-94 %; 2560 (37 degrees) 77-88, card 91-94 %: too dear.
  A gaze lost for under a second keeps its place; lost for longer: the middle, at density 1 (44 degrees).
- Ultrawide in VR (GFX-GT7-433): with the monitor's 32:9 set, libScePad (WideCamera.cpp) put 3.556 into the game's three 16:9
  constants in VR too. The eyes' pictures are the same without (dashboard at scale 1.00 x 1.00), nor does it change the grain.
  The renderer's `RytyDisplayAspect` now answers 0 in VR; libScePad still needs `RYGT_ASPECT=16:9`. The monitor's picture of
  both eyes, which the game squeezes into 16:9, is shown in the eyes' own shape (`MonitorAspect`, 2.45 to 1).
- Soft distance is not the scenery's models: `eyefine` (`SHADGT_VR_EYE_LOD=3.4`, the screen's distances for all objects) adds only a
  few spectators and props at the Sunday Cup start; stands, fences, buildings and hills look the same.
- The sharp view follows the gaze when the headset tracks the eyes: logs of drives show "eye tracking: sharp where the eyes
  look" with short losses; AimSharpView moves it when the gaze turns more than about 3 degrees.
- `SHADGT_VR_AA=1`: an FXAA-like pass (vr_fxaa.glsl) on the wide view and in the sharp view's copy.
  87.6 -> 87.0; with the game's TAA 86.8. Softens the stair-steps on the A-pillar against the sky.
- PS5 values in the game file: the preset table names PS5 and Trinity but builds only the PS4 ones; ray
  tracing has names and no code. The course's PS5 texture distance and finest level
  (`SHADGT_GT7_PS5_TEXTURES`) equal the PS4 ones (150, -1) at Lago Maggiore. `SHADGT_ANISOTROPY=16` finds
  no sampler below it.
- `SHADGT_VR_EYE_LOD` 0.7 and 0.5: 87.4 / 88.1, logos lost on carts at 0.5. Below 1 is coarser, above 1 finer (2026-12-21).
  Shadow maps 2048: 87.7; 4096 with the first split twice as far: 86.8, hardly visible even at 17:30.
  Mirrors every picture (`SHADGT_VR_MIRROR_HALF=0`): 86.6.

## Even motion in the headset (GFX-GT7-368, PERF-GT7-369, 2026-12-20)

The race steps 90 times a second on a thread of its own; a picture shows the newest step, one or two after the picture before.
Pictures were shown as soon as they were finished, so the refresh with a repeated picture and the picture with the double step were
different ones: the world stood still, then jumped. Smooth on a monitor, uncomfortable in a headset.

- Steps of a picture: the count at the pose getter, but at least one more than the picture before. Checked against the camera's place
  in the fog's constants 64 to 66 (`SHADGT_VR_CAMLOG=<file>`, development builds): right for 2499 of 2500 pictures.
- `TakePicture` shows each picture at its steps plus a fixed delay, the least that all but 2 of the last 90 keep.
  Northern Isle noon, wrong pictures in 10 s: 28 to 128 of about 850 before, 0 or 1 when the rate is steady. The head pose is about 5 ms older.
- The copy to the headset waited 3 to 4 ms, at most 13, behind the game's drawing: NVIDIA's graphics queues take turns. On a
  compute queue 2 ms, at most 6, and no refresh is lost (3 to 9 in 10 s before). `SHADGT_VR_EVEN=0`, `SHADGT_VR_COPY_QUEUE=0` turn them off.
- The log's "race steps less refreshes" counts pictures by jump: all in the middle is even.

## The sharp view and the pixel's place (GFX-GT7-370, GFX-GT7-371)

- What was wrong: the game's materials take from the pixel's number where on the screen they are. They use it for the
  motion they write (this place less the one before) and for their lights (a grid of 16 pixels). The sharp view's pixels
  have other numbers, so 80 % of its motion picture was wrong by up to 1400 pixels at a standstill, and the game's TAA
  dropped its history: hard steps and sparkling on fences, trees and far cars.
- The fix: `FocusPatch` changes each pixel shader as its module is made (only with `SHADGT_VR_FOCUS=1`). If the push
  constants 2 and 3 are below 0.5, the place read is `place * [2, 3] + [0, 1]`: the wide view's. Those four values are
  otherwise the viewport's, for vertex shaders without clipping only; `FocusNotePipeline` is told which pipelines have
  one, and they and the known steps (`kSteps`) keep the values as pushed. `SHADGT_VR_PLACES=0` turns it off.
- Count up `vr-places-3` in `PrecompiledFingerprint` when `FocusPatch` or `vr_taa.frag` writes something else: the startup build must
  then run again.
- The jitter is one of the sharp view's own pixels there (`OwnJitter`), and the history is looked up without it
  (constants 24 and 25, in both views).
- Measured parked at Lago Maggiore, sharp view: motion 0.13 pixels (median); steps between neighbouring pixels 21.8
  before, 10.6 now; change from picture to picture 8.8 before, 5.1 now.
- Test words (developer builds): `rawplace` (without the fix), `oldhist`, `widejit`, `nojit`, `lodfine`, `lodrough`.

## Thin lines and shadow grain: the TAA written anew (GFX-GT7-429, GFX-GT7-430, 2026-12-21)

The white lines along the road shimmered in the headset: in the scene before the TAA they are solid, after it dotted, with
35 to 65 % of their light left. Recreated offline from captured inputs (word `taashot`), the game's formula gives the very
same picture (correlation 0.997 to 0.999), so motion, look-up and jitter are right and the formula itself is the cause:

- Its share of the new picture is 0.01 where the picture before is as bright as the brightest or darkest neighbour and up
  to about 0.4 in between: a vote. A line one pixel thin loses it where it passes between two rows of pixels.
- The plain look-up blurs a moving line a little each picture, and the limits from four neighbours cut the blurred part off.
  An even share alone (constants 5, 7, 9, 22) therefore makes moving lines darker still.

`vr_taa.frag` stands in for ps cfa125dd (`TaaPatch`, known by four of its constants: 1 of 6218 shaders): Catmull-Rom look-up,
limits from eight neighbours, samples weighted by distance (exp(-3 d2)), the same share everywhere. `SHADGT_VR_TAA_SHARE`
(0.12; 0 = the game's shader). `RytyVr::TaaShare` tells it by constants 5, 10 and 22. Only with `SHADGT_VR_JITTER`.

- Tokyo, sharp view, parked: noise in one picture 2.05 -> 1.27. Lines continuous parked and at 135 km/h, no trails behind cars.
- Price: 16 % less of the detail 4 to 7 pixels wide on a concrete wall, more of the finest, which holds the stair-steps and grain.
- Words: `taagame` (the game's formula), `taaplain` (nearest sample only: 9 % instead of 16 %, but a line still breaks up in
  some pictures), `taasoft`, `taa08`, `taa18`.
- GFX-GT7-429 (`SHADGT_VR_NOISE`): the noise that softens shadows is fract(52.98 * fract(dot(place, ...))) in 3788 shaders. The
  sharp view gave it the wide view's place, which wove a pattern over road and walls; now it gets the pixel's own.

## Cars' detail, small flat pictures, honest measuring (2026-12-21)

- `SHADGT_VR_CAR_LOD` (GFX-GT7-380; FEAT-GT7-899: 3.4 unless set, a slider on the launcher's Graphics page, `loader/VrDetail.cs`): cars switch models 3.4 times nearer in VR than on a screen (lodVR.discreteBase). Corrected
  2026-12-22: the divisor is each course's own, 0.52 (Trial Mountain) to 3.9 (Le Mans), so 3.4 is not "as on a screen" everywhere; see GFX-GT7-739. It costs about 5 pictures a second in a pack (Sunday Cup start: 74.6 -> 69.1); off by default.
- 2026-12-21, after the speed work (GFX-GT7-431): it is the full model's border that shows (a car 15 m ahead is the rough model
  without it); the rougher borders (constants 3, 20, 500 at 0x63c5680; word `carlow`) change nothing visible. Only the eyes' views
  get the factor now (LeanSideViews marks them by the lowest bit of view+0x34), which saved nothing measurable: the cost is the
  eyes' own cars. Uncapped stand-in, Tokyo traffic: 2.27 -2.7 %, 3.4 -3.9 to -8.9 %. Real headset, Tokyo traffic, last 20 s:
  1 88-91, 2.27 78-91, 3.4 80-85; the card at 90-96 % instead of 85-89 %: the card is the limit, not the processor.
  Words `carmid` (2.27), `carfine` (3.4), `carmix` (1.7 and rougher borders x2); script cartrip.sh switches them within one burst.
- The room for it: a wide view of 1280 instead of 1536 (`SHADGT_VR_EYE_PIXELS=1280`, sharp view still 2048 and following the gaze).
  Real headset, Tokyo traffic with 3.4: 88-91, and again 86-91 (mostly 90), card 78-93 %; Sunday Cup start 87-91 (1536: 86-91).
  So the settings used are now `SHADGT_VR_CAR_LOD=3.4` with a 1280 wide view. The dev words no longer override the setting
  unless one is given (`cargame` = 1).
- FIX-GT7-382: before the start and in the pause menu the game draws one flat 1920x1080 picture into the corner of its 3200x1800
  display. That corner is stretched over the whole picture for the headset and the window.
- Measure with the head looking ahead (word `norot`). An unworn headset may look away from the cars: 89 instead of 75 pictures.
- "pictures in each second" in the log: the slow race start does not show in ten seconds.
- The pack at a race start is the processor's limit: 1024 pixel views 70.5, the usual 1536 and 2048 ones 75.4.
- Development builds: `SHADGT_VR_DEV_ALL_TRACKS=1` answers yes to the game's three "is it unlocked" checks.

### The pack at the race start (PERF-GT7-384 to 386)

Measured looking straight ahead (`norot`), Sunday Cup, Lago Maggiore Center, gas held. The first 10 to 14 seconds
in the pack ran at 72-73 pictures a second with the card 64-71 % busy: the processor's threads set the pace.

- A frame there has about 5,000 draws, 2,900 of them in the eye pass, and those come in pairs: the same mesh for the
  second eye, with one other pointer in the user data. **PERF-GT7-384** (`SHADGT_DRAW_REPEAT`; `0` off, `check` does
  both ways and compares) selects and records the second from the first, on the command thread (`RepeatSelection`)
  and on the recorder (`RepeatDraw`). About 950 draws a frame; 1.1 million compared, none different.
- **PERF-GT7-385**: the sharp view's kept commands lie in one piece of memory per list (`Room`) in place of a
  `std::function`, a shared pointer and vectors for each. The recorder waits for that thread at the end of a frame.
- **PERF-GT7-386**: 32 binding slots in place of 8; the recorder waited for the binder.
- A usage profile (PGO) recorded in this scene; the one before knew none of the new paths.

Together 80-86 in the pack. A sampling profiler shows where each thread is, by function.

- **PERF-GT7-387**: ranges over 16 MB written by the card are read without a lock (Tokyo writes one every frame, and
  every small buffer then asked the locked record).
- **PERF-GT7-388**: the passes for the monitor's picture have a command list of their own; the recorder waited for the
  command thread there. Tokyo East Clockwise, same stretch: 85, 80, 77 -> 88, 85, 78 pictures a second.
- **PERF-GT7-389**: a draw that differs from the one before only in pictures and samplers keeps its targets, state and
  vertices; buffers and pictures are bound anew. About 80 to 160 more draws a frame go the short way. Check mode in the
  pack: 1.3 million compared, 0 differ. Tokyo, gas held: 88, 85, 78 -> 87, 87, 81; the pack is unchanged within the noise.
  (A run that showed a flat 90 is void: the gas was not held and the opponents were gone.)
- **PERF-GT7-390**: "did the card write here lately" answers a certain yes without the lock (a slot also names its page),
  and the search for a region starts from an index by 64 MB of address. Test builds print the recorder's working time a
  job (`ns a job/jobs/% busy`), which traffic does not disturb as it does pictures a second: Tokyo 2,120 -> 1,995 ns.
- **FEAT-GT7-392**: a counter in the headset with the game's own new pictures a second (not the headset's 90 refreshes).
  Insert, or `SHADGT_VR_FPS=1` at the start. Green from 88, yellow from 80, red below; drawn only when the number changes.
- **PERF-GT7-391**: four waiting threads of the renderer (one spins for the card's answers) moved to the other half of the
  processor, and the recorder may get a physical core alone. Its jobs then take 12 % less, but the other threads have one
  core less: Tokyo's last ten seconds 78 -> 87 pictures a second, a race start 83 -> 75. So it is tried while driving (1.5 s
  between two such stretches without) and kept only when 3 % faster. `SHADGT_VR_RECORDER_CORE`: 0 never, 1 always. A core
  for the decoder as well, or sharing the recorder's with one of its partners, gained nothing.
- **What limited Tokyo in traffic**: a chain of about five answers a frame. The game's jobs spin on labels that its particles'
  ring (guest queue 4) and a second ring (queue 6) write, one after the other. Each answer took 1.5 to 3.5 ms: behind the
  graphics work waiting for the recorder, then behind graphics on the card. On the card's compute queue one takes 0.1-0.2 ms.
- **PERF-GT7-393/394**: user data is asked for ahead of the decoder; the read-ahead window follows its use.
- **PERF-GT7-395** (`SHADGT_VR_END_AT_DECODE`): a stereo frame ends for the game when it is decoded.
- **PERF-GT7-396** (`SHADGT_VR_CHOICES`): the pipeline chosen for a register state is remembered, with a hash of the user
  data words that decide. 80 % are found again; checked: 8.2 million, 0 differ.
- **PERF-GT7-397** (`SHADGT_VR_BUILD_EARLY`): the game's builder starts when the frame before is recorded.
- **PERF-GT7-398** (`SHADGT_VR_FAST_LANE`): work of the two rings passes the graphics jobs in the recorder's queue, except
  those whose results it may wait for (`fast_after`).
- **PERF-GT7-399** (`SHADGT_VR_SECOND_RING`): the second ring (program 1c0f802e) on the compute queue too, with the
  1024x1024x4 map its programs read. A bound picture that was not foreseen switches the compute queue off for good: it did
  when that map became allowed, until the check knew it.
- **PERF-GT7-400**: a fence of those rings waits for the last graphics fence of its label, not for all graphics.
- **PERF-GT7-404** (`SHADGT_VR_REPEAT_INDICES`): in traffic the recorder was 93 % busy; 1,900 of 5,300 jobs a frame were full
  draws into the eyes at 2.4 us. 36 % of all draws change nothing but the index buffer and its count (the next piece of
  mesh): the decoder now takes them as repeats, and `RepeatDraw` binds other indices, vertex buffers and pictures. 1,750 ->
  3,550 repeats a frame at 1.2 us. Checked: 11 million, 0 differ. Tokyo in traffic 72-85 -> 84-91.
- Test builds print `[jobs]`: the recorder's jobs by kind (d draw, r repeat, c dispatch, o other) and picture size, with
  share, number a second and ns each. The usage profile may be recorded in Tokyo now (`SHADGT_VR_DEV_ALL_TRACKS` works in
  the training build); a new one changed nothing measurable.
- **FIX-GT7-407** (`SHADGT_PERFRAME_MAPPED_END`): the game's per-frame memory ends somewhere else in every session
  (0x208c00000 to 0x20a000000 seen, 0x208800000 listed). A compute write past the end known so far made a region, merges
  grew it out of the per-frame memory and it was never dropped: ~11,000 page protections a second, the recorder at 2.2-2.6
  us a job instead of 1.8, 62-80 pictures a second in Tokyo's traffic in some runs and 90 in others. The end is now taken
  from the mapping. Four runs in traffic: mostly 88-91, lowest second 77-86.
- **PERF-GT7-401** (`SHADGT_WAIT_ON_FENCE`): a queue's wait whose write is recorded already is passed at once, instead of
  letting the recorder run dry first. It looked harmful until 407; since then on 82-91, off 77-91 (one run off).
- Test builds print `[watch]` (who has pages protected again and again, by 64 KB) and, with the timeline, `[wait]` (long
  waits of the decoder).
- **PERF-GT7-408** (`SHADGT_WAIT_LATE_LABEL`): a queue's wait looks for a queued write of its label on every turn, not only on
  the first four. The game hands in the answering work a moment later. Start pack on Lago Maggiore: the decoder waited 3.15 ms
  a frame, now 0.28.
- **PERF-GT7-411** (`SHADGT_VR_FAST_EXACT`): the fast lane's work after a wait came after all jobs queued so far, and the waits
  of the queues that are not in the fast lane pushed that point back too (30,000 of them in one race start). Now it comes
  after the job that writes the awaited label. The game has its answers 1 ms into the frame instead of 3 to 5, and builds a
  frame in 5.5 to 8 ms instead of 9 to 11. The card is the limit now in the start pack (11.3 to 12 ms a frame, 78 to 85
  pictures a second for some 13 s, then 90).
- Measured, not kept: building a frame without waiting until the one before it is recorded (+2 pictures a second, not
  proven safe); the thread that waits for the card's answers on the other half of the processor (nothing).
- Test builds print `[full]`: the registers that keep a draw from being a repeat of the one before.
- PERF-GT7-414 to 421, the recorder's thread in Tokyo past the tunnel (the limit there, 95 % busy). Launches of one
  build differ by 6 %, so these were compared within a run: test builds with `RYGT_VR_AB=1` go old, new, new, old in
  half seconds and print `[ab]` (`ryty_vr_ab.h`; wrap what is new in `Ab::Side()`). A job's time:
  - 414: draws are handed to the command thread 8 at a time (`SHADGT_DRAWS_TOGETHER`): -1.9 % (+-0.8).
  - 416, 420: the hand-overs to the binder and the job count without a fence (the side that goes to sleep has every
    processor do one, `FlushProcessWriteBuffers`); counters other threads write are looked at only when what was
    seen last isn't enough: -3.0 % (+-0.9).
  - 421: the texture and buffer notes due next are fetched ahead, from the order of the frame before: -1.9 % (+-0.9).
  - 422: a list ends, and the streams are swapped, without waiting for the binder: what its jobs use (`BindPart`)
    stays with them until they have run: -2.2 % (+-0.8).
  - 423: lines another thread read last are asked for before they are written (the next binding slot, the command
    ring), and buffer notes of frames with mirrors are fetched in the order of two frames before: -1.0 % (+-0.8).
  - 424: a draw's constants are fetched with its job, two jobs ahead: -1.0 % (+-0.9).
  - 415: 96 binding slots and 128 binder jobs instead of 32 and 64 (not measured by itself).
- Measured, not kept: signaling a frame's end before its own compute work (412, 413: slower, and one build hung the
  card); recycling lists in batches of 16 (417, no gain); a build for Zen 5 only (nothing).

### Surrounded in Tokyo (2026-12-21, stand-in headset, not the real one)

In test builds the word `autodrive` gives the player's car to the game's own driver, so that it stays among the others after the
tunnel (before, a held throttle left it behind and the runs measured an emptier road). The player's slot is the only one with
drivers of kinds 0 and 1.

Release build with the changes up to PERF-GT7-424, East Clockwise in the morning, 60 s, at the 90 limit: two runs held 87 to 91
in every second of driving; one had a dip of about ten seconds to 80 to 87, cause not found (pictures made fell, not only those shown).
Without the limit, one run: 99 to 119. Lago Maggiore's start pack: 87 to 91.
The card is 67 to 88 % busy at 90 in that race, at a steady 2,770 MHz, without Varjo's compositor. With the compositor the card may
be the limit before the recorder is: measure both on the real headset before speeding up the recorder further.

### Where the card waits in Tokyo (2026-12-21, real headset, surrounded, one run per build)

Release code: 70 to 91 pictures a second, mostly 80 to 90, card 89 to 94 % busy (the game 84 %, Varjo's compositor 4 %, the desktop 3 %).
Eyes 1024 and sharp view 1536 instead of 1536 and 2048: 87 to 91, card 78 to 89 %.

Diagnostics build with `SHADGT_DIAG_GPU_TIME=1` (its recorder is 97 % busy, so the starved share is larger than in a release), a picture:

- 9.2 ms of card time in lists: 4.7 the eyes' scene, 1.4 in 133 segments without a draw or a dispatch (barriers, copies), 0.45 dispatches,
  0.3 the large shadow map, 0.2 mirrors.
- Between lists the card stands still: 16 to 22 % of the time because the next list was not recorded yet, 6 to 13 % although it was
  (30 to 60 lists a picture).
- Development build's timeline: recording takes 11.3 ms in pictures with mirrors, 8.2 in those without; 11.1 are there at 90.


### A wait for the refresh between two frames (PERF-GT7-425, 2026-12-21)

GT7's submit thread hands a built frame to the card only two refreshes after the frame's build began (`0x3454b70`, called at `0x30543f9`;
the game's own switch for it is byte 0xb8 of the loop's object). A frame a little late waited up to 12 ms there while recorder and
card had nothing to do: 5 of 138 pictures in one recording, 6 of 47 in another. In stereo it is submitted at once now
(`SHADGT_VR_SUBMIT_AT_ONCE=0`: as before); the game's update and its flips wait for the refreshes by themselves, so the rate stays capped.

Within one run on the real headset (Tokyo, surrounded, word `tickwait` on and off every 4 s): 89.7, 85.6, 87.2 pictures a second with it, 85.9, 83.6, 85.6,
84.3 without. Recorder idle in spells over 2 ms: 0.18 ms a picture, 1.0 in a recording before.
Tried first, no effect, removed: hiding the newest pending flip from `sceVideoOutGetFlipStatus`.

**With the release build of it, real headset:** Tokyo surrounded 79 to 91 (70 to 91 before), card 89 to 94 % busy. Sunday Cup start 75 to 80 for the
first 15 seconds in the pack, 84 to 90 after.

**What is left is mostly the card's own work.** In the recording with it the card is idle about 3 % of the time in spells over 1 ms: the builder
may start only when the card is at most two frames behind, and runs late when the card then gets done early. One more frame in flight would add latency.

**Fewer barriers in general: no gain** (test build, stand-in, words on for 3 s with 3 s without between them). Leaving out every full barrier before a
draw that reads what was written: -4 % (three pairs, -9 to +2), every one between dispatches: -2 % (-8 to +3). Two runs before gave +2 to +5 %, but with only
`FAKEHMD_HZ` raised and the game still limited to 90: it then makes every second refresh, 61 to 72 a second, whatever the build. **For runs without a
limit set `SHADGT_VR_RATE=130` as well as `FAKEHMD_HZ=130`.** `norates` (every pixel shaded, no foveation) costs 1 % there: pixels are not the limit.

### The left eye's mirrors (FIX-GT7-427, GFX-GT7-428, 2026-12-21)

The mirrors are drawn with two samples into a 1024x256 picture with a layer an eye (102b4a0000), and resolved into 102bdc0000 one eye at a time. The
left eye's resolve names one layer (slices 0..0), the right eye's two (1..1). `Find` with an exact format looked only for the same number of layers: the left
eye's half went into a one-layer picture of its own, while the glass (ps 0x840de550) reads the two-layer one at the same address. Its left layer stayed
empty: inner and door mirror dark in the left eye, right in the right one. `ResolveDraw` now takes the two-layer picture when there is one.
`SHADGT_VR_RESOLVE_LAYERS=0`: as before.

The glass of the left eye was then painted in blocks of 4x4 pixels: at the edge of the view the shading rates are coarse, and `PassRates` gives them to passes of
two layers only, which spared the right eye's. `RenderState::full_detail` leaves the rates out for draws that show the mirror picture.
`SHADGT_VR_MIRROR_FULL=0`: as before.

GT7 1.73 (FIX-GT7-823, 2026-12-23): there the left eye's mirrors are drawn into a one-layer picture (102a1c0000) and the right eye's into the two-layer one
at the same address; 1.71 draws both into the two-layer one. The rule above asked for a source of two layers, so the left mirrors showed only sky smears.
It now also takes any resolve into a mirror-sized picture. DIAG-GT7-822 (development builds) lists each kind of resolve and what the glass reads.

### The recorder's last publication (FIX-GT7-748, 2026-12-22)

Found by a review of everything since build 612, never seen happen: with PERF-GT7-714 the recorder waits up to 5 us for the right eye's draw, and did so after its batch counted as
finished. A thread that drained the pipe in that time may submit into the same ring, and the recorder's late publication could take the ring's head back: the command thread would run
on over old commands. The wait and the publication now come before the batch counts.

### The left eye in blocks at some tracks (FIX-GT7-745, 2026-12-22)

At Deep Forest, Daytona, Grand Valley, Tokyo Expressway and Route X, weaker at Eiger and Trial Mountain, everything in the left eye's wide view outside the middle had steps two pixels
high, outlines too, as if the smoothing over time were missing. It was not the smoothing: the fog (ps `fe46fd51`) reads the finished picture and writes it anew, and there it comes
with the depth attached, for a stencil test. Passes with a depth take the shading rates, so 2x2 pixels got one run of it. A step over the whole screen without a depth test now has
full detail (`SHADGT_VR_STEPS_FULL=0`: as before). `lr2.py <run>` measures it: differences across even against odd pixel borders, 0.6 before, 0.97 to 1.00 after, in both eyes.
Words `taaparts` (share of the new picture, motion, distance to the limits as red, green, blue) and `taaold` (the old picture as read) paint the smoothing.
The right eye did not show it, nor anything with `allrates`: the map is the same for both (log "rates of eye"), but passes of one layer take no rates, and the log has such passes
of an eye's size; that these are the right eye's is likely, not proven. So the eyes differed. One run each at High Speed Ring (card 93 %, about 80 pictures a second either way):
the rates save 9 W of 242 and no measurable time. GFX-GT7-747: `SHADGT_VR_RATES` is 0 unless asked (was 2). Checked at Daytona, Grand Valley and Tokyo Expressway: 0.92 to 1.02 in both eyes.

Tools: word `mirrorshot` (dev builds) writes the mirror picture after each of its passes, `mirshot.sh` and `mirdraw.py` show it; `mireyes.sh` and `mireyes.py` the
eyes' pictures as sent to the headset.

### Decals that read the depth, in one pass (PERF-GT7-426, 2026-12-21)

GT7 draws its decals on the road (ps 0x0c342823, 34 in a frame of Tokyo with the pack) one after another with the same targets, sampling the depth they
are tested against. Each was a feedback draw: a pass of its own behind a full barrier, and again in the sharp view. The depth is attached for
reading only, so none writes what the next one reads: they stay in one pass now, and such a draw no longer counts as writing the depth.
`Stream::fb_open` is the open pass; its end (`EndRendering`) becomes the hold of PERF-SGT-448. `SHADGT_DEPTH_READ_RUNS=0`, word `noruns`: as before.

Stand-in, no limit, word on and off every 3 s: +3.4 % pictures (five pairs, -1 to +9). Real headset: 87 to 91 with and without it, no difference to be seen
in that run.

### The shaking picture (GFX-GT7-440, 2026-12-21)

The game moves its camera a little in every picture for its anti-aliasing: 49 places, width +0x1694 in the effects' settings, read by the view set-up at
0x35835d3. It does so for the eyes as well. Our own jitter (GFX-GT7-430) is written over the one its TAA would take back, so the game's stayed in the picture,
and the sharp view enlarged it. Parked, the sharp view jumped 2 to 4 pixels from picture to picture, up to 7; dumps showed the scene itself off by what the
motion data said (-1.96 against -1.90, +1.89 against +1.85 pixels). For the eyes the width is 0 now: 0.1 to 0.3 pixels, 1.2 at most. Word `gamejit`: as before.

What it was not: the order of the threads (GFX-GT7-434, a real fault, but not this one), the fog's constants 56 to 59, the jitter job at 0x1bfb317.

### White lines in pieces at Lago Maggiore (GFX-GT7-441, 2026-12-21)

The paint on that road (ps 0xa382832b) is thinned out where it is worn: each pixel is dropped when its strength is below a tile of 64 x 64 noise, looked up by the
pixel's whole place & 63. In the sharp view the places are the wide view's (GFX-GT7-371), so some 9 x 7 pixels shared one number and went together: gaps as thick as the
line, elsewhere in every picture. `FocusPatch` gives this lookup the pixel's own place now, as GFX-GT7-429 did for the other noise. 21 of the 4087
shaders with a place do it. Parked, white columns of 508 across the line: 360 before, 507 after, with and without jitter. Tokyo's lines are other shaders.

What it was not: depth. The paint is drawn after the road with an offset of its own; 0 to 64 times the slope and 999 times the units change nothing.

Tools (not in this repository): `hunt.py` finds by halves which pixel shaders a measured thing hangs on (needs a word that hides the draws of one shader, taken out again),
`ditherscan.py` lists the shaders with the tile.

### Signs that smeared while driving, and the course's textures (GFX-GT7-440, 442, 2026-12-21)

Lago Maggiore's start straight, old and new in turn at 92 and 101 km/h: lettering on the walls and the Maggiore board doubled and smeared before, clean now.
Cause: the game's own jitter (GFX-GT7-440), as for the shaking. Parked there was no difference.

GFX-GT7-442 (`SHADGT_VR_COURSE_TEXTURES`, metres, 0 off): the course's textures get the room they lack (Lago Maggiore: 118 MiB of 281, 163 added) and are loaded
in full size up to 600 m instead of 150. Whole textures 147 -> 343 of 378, wanted and not loaded 69-78 -> 0. On the boards compared nothing to be seen: they are as
sharp as their pixels allow. Tokyo on the headset stays at 88 to 90 with it.

### Surfaces out of place for one picture (FIX-GT7-436, 443, 2026-12-21)

Three caught, each for one picture, wide and sharp view alike: a car's cabin around the camera 2 s after a start, a dark surface over the sky, a building made flat.
Test builds look for them: word `flash` (DIAG-GT7-443, `flash2.sh`, `flashkind.py`) compares 64 rows of each picture with the ones before and after.
All three came with PERF-GT7-397 on (`SHADGT_VR_BUILD_EARLY`), none in about as much driving without: too few to prove it. That setting lets the game write a frame while
the card still draws the one whose memory it reuses. On the headset in Tokyo's traffic it gains nothing now (on 88.3 to 89.5 pictures a second, off 89.1 and 89.8), so it is off.
(On again since PERF-GT7-769: the build waits for the copies and compute lists of the memory it takes over.)

The same detector shows the sun's glare going on or off for a single picture, at times in the left eye only: 45 times in 72 s with it, 9 without: that was chance, how long the sun was in view. Solved below.

### The sun's glare going on and off (GFX-GT7-444, 445, 2026-12-21)

The wide glare is the game's bloom (0x27ad390), made from what the TAA leaves in the wide view, where the sun is about 4 pixels wide and in Tokyo sits at the roof's edge.
Not the cause: the tested lamp glares (words `glareall`, `glarenone`), our jitter (`nojit`), the lens flare's fade (cs 517c1de8, off in stereo).

- **GFX-GT7-445** (`SHADGT_VR_SUN_TAA`, 0 off): vr_taa.frag averages nine samples in pressed brightness, y / (1 + y). A sun pixel with one darker neighbour lost nearly all
  its light, so a tenth of a pixel switched the whole glare. Jumps with our formula 63, with the game's 16 (2,850 pictures each). Now, only where one of the nine is over
  y = 500, it goes over to the game's formula: middle sample, limits of four neighbours, share by contrast. Lines, fences and shadows stay on ours.
- **GFX-GT7-444** (`SHADGT_VR_GLOW_SHARE`, 0.25; 1 = the game's): the bloom blends with the picture before on a monitor; in stereo 0x27b001e loads the share 1. It reads ours now.
  With a turning head no trail is to be seen.

Two drives through Tokyo on the stand-in headset, words in turn, jumps of the glare in as many pictures (4,363 new, 4,380 old): 2 with both, 57 without. In one of the drives
each alone (1,459 and 1,488 pictures): 444 alone 0, 445 alone 7. The glare now fades in and out; at its peak it can be brighter than the old one's.
Release builds on the headset, before (534) and with it (540), one drive each: Tokyo, last 30 s, 89.3 (least 87) and 89.7 (88) pictures a second; Lago Maggiore, last 20 s,
89.0 (85) and 89.3 (87).

Tools: `glare.sh` (words in turn, every picture's rows kept), `flashtrace.py`, `glareplot.py`.

Found on the way:
- **GFX-GT7-446**: the sharp view repeats a pass without its conditional rendering, so glares of lamps the test found hidden showed there and not in the wide view. Repeated too now
  (word `allglares`: as before).
- **FIX-GT7-447**: the occlusion counts could be copied in the compute queue's list; the graphics list then never did and the glare read an old answer. Not there any more.
- Left: the game asks for test points of 2 x 2 pixels, we draw 1.

### The race's steps (FIX-GT7-435, 439, 2026-12-21)

Headset, Tokyo's traffic, steps the race missed in 10 s: 1 to 5 with FIX-GT7-435, 5 and 6 without; the refresh clock's own thread makes no difference there (0 to 8).
With PERF-GT7-397 off: 0 and 5.

Release builds on the headset, before (511) and with everything of this day (534), last 30 s of one drive each: the same within a picture a second,
Tokyo's traffic and Lago Maggiore's start.

### A direct drive wheel's force (FEAT-GT7-450, FIX-RT-169, 2026-12-21)

A Simucube 3 felt grainy and clicked every 1 to 3 degrees. A recording of the reports (`RYGT_WHEEL_TRACE`) shows the game is not to blame: 16-bit forces, about 65 to
80 new ones a second, 8, 16 or 24 ms apart, each a little different from the one before. In the light car of the test they stay within 1 to 10 % of full force. libScePad then:

- leaves out changes up to 96 / 32767 (0.07 Nm on 25 Nm): most of what is there. Played back, that alone is a jump every 2.2 degrees at gentle steering. **The clicks.**
- holds each force until the next: a staircase when the wheel turns quickly.
- adds damping from the difference of two readings 4 ms apart (at 10 % and 90 degrees a second 0.8 Nm, often more than the game's own force), and turns it on and off with a
  running average that sits right at its limit. **The grain.**

Now `ryty_wheel.cpp` reads the reports on their way (the game's pointer to scePadOutputReport), `ForceShaper` (`ryty_wheel_force.h`) runs to each force in a line over about one
step, gives back part of the quick changes the line takes away, damps from the slope of 25 ms of readings, always with the sign that brakes, and a thread sets the result 500 times
a second on SDL2's own constant force effect (magnitude only). SDL2's updates of that effect are left out meanwhile. If the wheel refuses a force SDL2 has it for a second and
gets the wheel back. The force fades in 0.15 s when the game no longer reads the wheel; before, the last one stayed on.

The same drive in Tokyo with today's and the new handling, both without force on the wheel (`RYGT_WHEEL_DRY`), at 25 Nm: jumps over 0.03 Nm one every 2.8 and every 29 degrees; a
typical change 0.085 and 0.005 Nm. Replays with damping: largest jump 0.100 and 0.008 Nm at 15 degrees a second, 0.216 and 0.038 Nm at 140. Kerbs: shakes of 13 a second pass
whole, 22 a second three quarters (0.92 before).

Not tried on a wheel yet. Time the base takes for one force: unknown; the output slows down by itself if it is long (a line in the log every minute).
libScePad has the better place for this, and the hub's name in its own list now, but was not built here: until then
the launcher gives SDL2 the name.

**The force that went away (FIX-GT7-790, 2026-12-22).** The force went away now and then and the wheel turned freely. Two faults of ours:

- The launcher's wheel page runs `ryty-wheel-probe.exe` while it is open, also during a race. It opens the wheel through SDL2, which always asks for it exclusively and resets
  its forces, and it opens everything again at each controller that comes or goes. DirectInput
  gives the wheel to whoever asks last. SDL2 in the game takes it back at its next force; after a few rounds of that (6 in 0.1 s) every set succeeds, but the effect no longer
  plays, and nobody looks. Shown on the Simucube 3 with forces of 0 (`wheel_share.cpp`: `fight` beside the probe).
- `ryty_wheel.cpp` looked for the game's wheel functions while the loader was still filling its table, found those to read and not the one to send, and gave up: "the game's wheel
  functions were not found". The whole drive had libScePad's own handling, with its clicks and grain. 1 of 399 test runs had it too.

Now a thread (`Guard`) asks 20 times a second whether the constant force plays (3 us) and starts it again, from 0 up over 0.3 s; it also has SDL2 take the wheel back when the force
does not change just then. The search goes on until both are found. The launcher's wheel pages let go of the wheel while a game runs. On the wheel, forces of 0, taken four times by the
probe and `wheel_share open` (`wheel_real.cpp`): 11 gaps, the longest 52 ms, playing at the end; before, silent for good. The log names each time ("another program had taken the wheel").

**The grain that was left (FEAT-GT7-792, 2026-12-23).** Some grain was left, the same at 15 and 25 Nm. A race Porsche (dry) shows two causes:

- The game's force changes a little in every race step, nearly at random (the road). Between 15 and 45 Hz that is 5 to 10 times the small car's the first version was tuned with.
  `Calm()` takes the quick part of the force, learns its usual size over seconds, and leaves a fifth of it while it stays below 3.5 times that; from 6 times on all of it passes.
- Our own damping came 26 ms after the movement: from about 10 shakes a second it pushed along with them. Now 10 ms (a slope over 14 ms, one filter), and less than its share when the
  wheel turns slowly: it brakes up to about 25 Hz.

Replays, typical second of the Porsche, mNm at 25 Nm, old and new: 8-15 Hz 76 and 52, 15-25 Hz 53 and 27, 25-45 Hz 23 and 13. A kerb of 1.5 Nm passes as before, a 6 Nm slide and
quick steering come no later; a gentle change of 1 Nm comes some 16 ms later. Both follow the smoothing slider (`FfbSmoothing`): 0 leaves the texture in. With the game's own driver the game
sends no force, so a recording needs the made-up wheel (`wheelfast.sh`). Measures: `calm.py`, `damplag.py`.

Tools: `renderer/tools/wheel/` (`wheel_replay.cpp`: a recording through both ways; `wheel_test.cpp`: the output without game or wheel).

### Lamp covers, spinning rims, square shadows, ghosting signs (GFX-GT7-452 to 456, 2026-12-21)

Reported from a drive at Lago Maggiore: opponents' wheels flicker, the Prius's rear lights are wrong, a sign ghosted badly in a turn, distant hills have square shadows.

**Lamp covers (GFX-GT7-452).** The clear covers of lamps bend the finished picture of the frame before. The sharp view repeats the pass, and its covers read the wide view's
picture at the sharp view's places: another part of the picture, enlarged wrongly. `GlassPatch` (`ryty_vr_focus.cpp`) gives them a picture of the sharp view's own, moved to where
the view looks now. `SHADGT_VR_GLASS=0` or the word `oldglass`: as before.

**Rims (GFX-GT7-453).** A turning rim is a new pattern in every picture, and the game's motion for it is the car's, without the turning. The smoothing limits the old colour to what is
around the pixel now, so with dark and bright spokes in turn there was nothing left to blend: white, dark, white. `vr_taa.frag` now remembers, in the channel that keeps the speed, how
far a pixel's colour swings from one side of its limits to the other, and lets the old colour go past them by the mean swing around it. Only for things that move by themselves, from
about 1.5 to 130 m. A swing counts from three tenths of the contrast around it, so that edges uncovered by a moving car leave no echo. In a simulation (`taasim2.py`) a rim keeps 11 %
of its flicker, 79 % before. Words: `turnpaint` (where the rule acts), `noturns` (without it). In full sun some grain is left.

**Square shadows (GFX-GT7-454).** Past the shadow cascades the game has two maps of a whole track: the circuit's (5120) and one of the surroundings (2048), which the hills read with a
single sample. A tree's shadow was a texel or two. The surroundings' map is now held at 8192 (`kept_shadow_map.h`, `SHADGT_GT7_FAR_SHADOW`), the shaders read it by fractions
anyway: trees on the hill have shadows in their shape. The circuit's map keeps its size: a compute pass carries it over texel by texel (FIX-212); enlarged, only the first quarter
was filled and the woods went dark. Word `farmap` saves the maps the scene reads (`farview.py`).

**Signs that ghost when glanced at (GFX-GT7-455).** After a jump of the gaze, the part of the sharp view that the picture before did not have was drawn out into streaks for some
pictures: `vr_taa.frag` asked whether the old place was still inside the picture before it added the view's own move, and past the edge the look-up repeats the border. Now it asks by the
place it reads. The word `gazejump` (15 degrees, eight times a second) shows it in the first picture after a jump; with the gaze still or gliding nothing is to be seen. What the
driver saw is more likely the next one. Something else remains: at 76 to 80 pictures a second every eighth refresh or so shows a picture twice while the car turns on, and the runtime
has no extension to fill that in (`xrext.py`).

**Signs behind other cars' windows (GFX-GT7-456).** Glass writes its car's motion over that of what is seen through it, so the smoothing looked a sign behind a window up where the car had been:
the arrow signs after the first corners of Lago Maggiore were smeared into stripes through the rear window of the car ahead, in every picture while the cars turn. That fits the report best (a sign,
in a turn, on this track); it isn't proven to be the one the driver saw. Glass is drawn twice: a tint that only darkens (Zero / SrcColor, no depth write), then with the same triangles its
reflection (One / OneMinusSrcAlpha, depth write). `glass_motion.h` takes the motion target's write mask away from draws mixed into the picture that write no depth, and from the reflection of
triangles tinted before. `SHADGT_VR_GLASS_MOTION=1`: as the game does. What the glass reflects now smears a little instead.
So could solid print on it, a race car's windscreen banner say, while that car turns: not seen yet, the test races have road cars only. A Demio's heater wires, a pixel thin, stay sharp, but they
run along the movement. `RepeatDraw` leaves a draw to the full way only if its motion would be written otherwise than the last draw's; refusing all of them cost 120 to 270 full draws a frame.
Ways that did not do: only the draws without depth write (windows write it); all mixed draws (a fence's mesh near by falls to pieces, its wires are looked up where the hill was); by each pixel's
opacity in the shader (the mesh's wires are thinner than a pixel, so they lost their motion as well, at any limit that let the windows through).

**Open: signs behind a wire fence.** The mesh covers every pixel with its own motion, so a sign seen through it still smears (the GRAN TURISMO sign on the wall before the bridge in Tokyo, 25 s into
the race). Both motions would have to be kept, the mesh's and that of what is behind it, for the smoothing to choose from.

Speed of 452 to 455, release builds on the stand-in headset at 90, the car driving itself, one run each: Lago Maggiore 88 to 91 pictures a second after the start (without these changes 82 to 91), Tokyo
83 to 91 and 74 for two seconds near the end (85 to 91); 75 to 195 MB more video memory in use.

Build 584 (with 456) at Lago Maggiore: 71 to 84 in the pack for the first 16 s, then 85 to 91, on the Varjo itself; 75 to 84, then 84 to 90, on the stand-in. The stand-in is no
faster than the headset in the same race. Races differ by more than builds do: 570, 86 to 91 in one run, did 67 to 83 in the next.

### Slower because of other programs, not the builds (2026-12-22)

A drop in speed was looked into on the Varjo, race start at Lago Maggiore, the car driving itself, first 15 s in the pack:

| what else ran | pictures a second in the pack | runs |
|---|---|---|
| another program with an animated window, 4 to 5 % of the card by itself | 77.7 to 80.7, mean 79.4 | 9 (builds 506, 547, 584) |
| the same without the animation, or closed | 83.4, 86.5, 87.5 | 3 (build 584) |
| a script on all processor cores | 18 to 55, and 54 to 64 | 2 |

After 20 s all are at 88 to 90. The three builds do not differ. Tokyo, where the card has room left, lost nothing measurable to the animation (87.3 and 87.9 with it, 87.3 and 88.8
without). The settings added on the 21st (`SHADGT_VR_SHARPEN=0.3`, `SHADGT_TEXTURE_LOD_BIAS=-0.5`, `SHADGT_VR_SHARP_DENSITY=1.5`) cost nothing measurable either, one to two runs each. In the
pack at Lago Maggiore the card is the limit (92 to 93 % busy), so each program that draws all the time takes pictures from the game. Before measuring, look at what else uses the card and the
processor, and compare builds in turn, never against numbers of another hour.

### Both eyes in one command, pipelines remembered (PERF-GT7-714 to 719, 2026-12-22)

On busy tracks the threads set the pace, not the card. The game hands in the next main list only when the last one is recorded, so the recorder's time is the picture's length.

- **714:** most of the game's draws come once for each eye. The shaders of the eyes now read their flat words by the eye they draw (EyesPatch), and the recorder puts the right eye's draw into the left one's as
  more instances: 1,050 to 1,800 commands a picture less. The number of words belongs to the pipeline, not to the shared shader; kept in the shader it gave black pixels in the right eye (build 706).
  `SHADGT_VR_PAIRS=0`: off.
- **715 to 717:** the card's progress has its own cache line; descriptor writes are made in place; pages covered by a picture aren't read and sorted again.
- **719:** the choice of a pipeline was remembered for about 45 % of the draws, now for 92 to 96 %. The rest differed in things no pipeline depends on: register 0xC248, the programs of stages a plain draw
  has not (0x2C80 to 0x2D7F) and exact buffer sizes. `SHADGT_VR_CHOICES=0`: off. `SHADGT_DRAW_REPEAT=c` compares with the full choice: 17.6 million choices, 18.2 million repeated draws and 8.2 million
  selections, none differ. `RYGT_VR_CHOICE_LOG=1` counts what differs between choices that were not remembered.

Blue Moon Bay at dusk, 12 cars, on the Varjo, pictures a second over the last 60 s of the race, mean and least:

| build | runs |
|---|---|
| before | 75.4/58, 78.0/61, 70.2/29, 78.4/50 |
| 708 (714 to 717) | 78.5/60 |
| 710 (with 719) | 85.9/53, 85.9/74 |

The command thread now waits a quarter of its time. The recorder is still 65 to 98 % busy at about 1.6 us a job, and no single function in it stands out.

### Shaders that are still being built (DIAG-GT7-700, 2026-12-22)

A track raced for the first time builds 200 to 500 pipelines during the race, and pictures drop meanwhile. The log counts by the second the pipelines the driver compiled, those taken from the store and the
draws left out, and one line says when it is over. Speeds are given apart for the time before and after that line; only the time after it says how fast a track is.

### Open: a start that ends by itself (2026-12-21)

One start of 104 (later found to be ended by a test script, not by the game) since the wheel code of GT7-450 ended within a second, without an error or a crash event, the last line of its log being the wheel's settings ("[wheel] strength ..."). So between that and
the hooks in `dinput8.dll` (`ryty_wheel.cpp`, `Start`), or something else at the same time. The same start worked twice right after.

### The card is lost now and then: a draw of far too many instances (FIX-GT7-459, FIX-GT7-460, 2026-12-22)

Two runs of 2026-12-21 lost the device, build 547 at Lago Maggiore and a test in Tokyo: "the GPU did not finish a frame in 5 s", some 400 running waves in a program of 0x49d0 bytes, no
bad address. **The program is found and its draws have a limit now. Why a count was wrong is not proven.**

**The program** is vertex shader `bfa922ca` in both. The report's instruction addresses were laid over the compiled code of the captured shaders: the places where waves wait must be places where that
code can wait. It fits at 8.7 and 9.8 standard deviations, the best of 2,796 wrong places at 4.3. Its two address windows are one program, not two; the guesses of before (cs `b8d2d8f4`, `905f97a8`)
were wrong. Two losses of 2026-12-19 were its relatives: `ddf8e513` (10.7) and `aa11f7b2` (8.8). **It has no loop.** What can keep it busy for seconds is a draw of far too many instances.

**Where the count comes from.** GT7 culls on the GPU, on a compute queue, about 17 rounds a frame: `5972569e` counts what is seen, `9c199f98` adds up, `7dd8d7b6` makes the list, `542d1c1c` copies the
counts into the draws' arguments, with no upper limit. All draws of `bfa922ca` take their count from there.

**The limit (FIX-GT7-460).** The translated `542d1c1c` writes 0 instances where the count is 65,536 or more or the draw has 4,194,304 indices or more (`SHADGT_LIMIT_DRAW_COUNTS=<n>`, 0: none). The most
seen in one draw is 523. A wrong count of billions now leaves an object out of a picture. A wrong count below the limit still draws; it is far from what holds the card for 5 s.
Tried with a limit of 2 (build 610): no draw had more than 1 instance after it. The limit guards the count where it is made, not bytes that go over it later; FIX-GT7-459 does that.

**A fault found on the way (FIX-GT7-459).** The arguments lie in the per-frame memory, so in its copy in video memory (PERF-GT7-303). That compute queue runs ahead: more than half of these draws (87,039 of
141,052 in Tokyo) read arguments recorded before the flip of the frame before. The copy left what the GPU wrote alone for two frames, counted from the writing, so it gave them up while the GPU could still be
at the draws that read them, and when their page was copied again just then, the game's old bytes went over them: about 100 sets of arguments in the first 40 s at Lago Maggiore, 1 to 62 in Tokyo. Now such
a range stays for a frame after the one that read it, and a page is copied again only when the GPU is done with the frames that read it (`SHADGT_GT7_FRAME_COPY_WAIT=0`: does not wait). **This is not shown to
be the cause of the losses:** the old bytes were 0 in every case, and over whole runs the game's bytes under these draws, when they were recorded, had a count other than 0 for 16 to 92 draws, the largest 1. That leaves an
object out for one picture; it does not hold the card.

FIX-GT7-458 closes the same kind of hole in the regions (a page the CPU writes was copied over what the GPU had written there); found by reading the code, no case seen. `SHADGT_KEEP_CARD_WRITES=0`: as before.

**Where a count of billions could come from.** The game uses this memory again at once, for floats: read as an instance count, -1.0 is 3.2 billion, with as many indices. In build 611 358,852 draws had such
bytes under their arguments later, 26,846 of them already one frame after the draw, but none while the card was not done with them. So all hangs on the game being told of a frame's end only when the card is
done, and on the copy not taking the new bytes in too early; without the fix it took some in too early a few times a run (`[cull] CHANGED BY THE GAME`), 0 each time. That fits the losses and nothing else found
does, but it was never caught in the act. The losses of 2026-12-19 would fit too: then the game was told of a frame's end before the card was done (PERF-GT7-316).

**Also open:** some counters are not 0 before the culling, and some add up to more than the groups can count (up to 17,659), probably because several rounds add into the same ones; who clears them was not found.

**At the next loss** the log tells, in all builds: when a frame takes 5 s, and again in the fault report, DIAG-GT7-460 writes the largest draws the card was not done with, with the
arguments as they are in video memory at that moment (indices, instances, shader). A huge count there: the limit was passed by, look at who wrote it after `542d1c1c`. All counts ordinary: another cause.
DIAG-GT7-458 and 459 say how often each fix had work to do. `RYGT_CULL_WATCH=1` in test builds checks the culling's numbers all the time.

**Runs with it** on the Varjo, wheel without force: release build 612 (commit 8f0842189), Lago Maggiore three times and Tokyo twice, 45 s of race each: no lost device, 80 to 89 pictures a second at Lago Maggiore
and 88 to 90 in Tokyo after the first seconds, as build 584. Before that 16 races with test builds 603 to 611, none lost. The loss is rare, so this does not prove that it is gone. One run had
loaded another track; the scripts now compare the number of the course's textures (Lago Maggiore 378) and leave such a run out.

### Rain (PERF-GT7-723, 2026-12-22)

Red Bull Ring (1 8, layout 0) with 12 cars, 90 s, the same start: dry 89.5 pictures/s, wet 67 to 80. The card was not the reason (10.0 to 10.4 ms a frame wet, 8.1 to 8.3 dry; the frames overlap), the game's own waits were.

**What waits.** In the rain two chains of GT7's jobs spin until the card has written a count: the drops around the car (`27914ee1`, asked for by the job at 0x20088b0) and the drops on the windows (`323618e9` adds
new ones, `a0a712ee` moves them, `092c91ee` sorts them; jobs 0x24dc0e0 and 0x24dc290, one after the other). Nothing is drawn before both have ended. All of it goes through the game's compute queue 3, which also carries
the culling (`5972569e`, `9c199f98`, `7dd8d7b6`, `542d1c1c`) and so stays with the graphics: the simulation was recorded 2 ms after its submit, behind the draws, and answered another 3.5 ms later, up to 9 ms into the frame.

**The rain's own lane.** A command buffer that has these four programs and no other counts as a guest queue of its own (31; the game uses eight): it passes the draws waiting to be recorded, runs on the card's compute queue, and
its own label is told from there. The queue's shared label ("this submit is done") keeps its place among the graphics' labels. Where the programs lie in guest memory is learnt when the first one is recorded.
`SHADGT_VR_RAIN_LANE=0` turns it off.

| Red Bull Ring, wet, one run each | while shaders load | settled |
|---|---|---|
| lane off | 67.5 | 79.6 |
| three programs (`323618e9` missing, so heavier rain still waited) | 71.9 | 84.7 |
| all four | 81.6 | **87.9** |

An earlier short run seemed to show 69 to 81 from three programs alone; most of that was the place on the track.

**How to look at this again:** `queues.py` (programs and answer times by guest queue) and `rainl.py` (each step of the rain's answers) on a timeline (word `times`); `SHADGT_VR_TASK_TIMES=1` for the jobs. A job that waits hundreds of
microseconds in one weather only is the first thing to look for.

### Less work for the recorder (PERF-GT7-720 to 722, 2026-12-22)

- 721: the pages the GPU wrote are kept in a flat table instead of a tree of ranges; the recorder's hot maps are robin maps; descriptor lists are prefetched. `SHADGT_GPU_WRITE_TABLE=0`,
  `SHADGT_LIST_PREFETCH=0`, `SHADGT_OWNER_TABLE=0`: as before.
- 722: the recorder takes its own lock without a locked instruction (only that thread takes it often); finished draw jobs go back to the command thread, so their memory does not move between the cores'
  caches. `SHADGT_RECORDER_LOCK=0`, `SHADGT_RETURN_JOBS=0`, `SHADGT_LAYER_LOOK=0`: as before.
- 720: pictures written back to guest memory are not copied into the regions a second time. 96 % of some 380 pages a picture at Kyoto Driving Park; 0.4 ms of the card. 1.8 million pages
  compared (`SHADGT_HELD_DOWNLOADS=c`), none differed. On; `n`: as before.

On the Varjo, Blue Moon Bay at dusk, 12 cars: 85.9 -> about 88 pictures a second; a job costs the recorder 1340 ns instead of 1570.

### A course whose far view was coarse everywhere (FIX-GT7-736, 2026-12-22)

Road Atlanta looked as if all of it were drawn at the wide view's resolution. Its haze is pixel shader `86833379`, for courses whose sky does not move (the sky comes from one 512x256 picture), not
`fe46fd51` as elsewhere. The sharp view replays only full-screen steps it knows (`kSteps` in `ryty_vr_focus.cpp`); an unknown one that writes the whole picture makes it take the wide view's, enlarged. The new
step has its words for the pixel's place at 4 to 7, not 32 to 35. **To find such a course without looking at each picture:** a script compares the fine detail of the sharp view with
that of an enlarged wide view (sharp courses 6 to 11, Road Atlanta 15 to 20 before the fix).

### What the card was at when it got lost (DIAG-GT7-737, 2026-12-22)

The card was lost once more, at Goodwood in the dry, 40 s into a race at 87 to 91 pictures a second, build 715, with the limit of FIX-GT7-460 on. The report was different: one running wave, not some 400. That
points to one shader that does not come to its end rather than to a draw of too many instances. The same race ran through on the next try.

`SHADGT_VR_TRAIL=1` (`ryty_gpu/native/card_trail.h`): the card itself notes the start and end of each pass and compute job, the start of each draw and the end of every eighth (`VK_AMD_buffer_marker`). When a frame
takes 5 s, and when the device is lost, the log names all that had begun and not ended, with the shaders (`[trail] begun, not ended`). Unlike `SHADGT_GPU_MARKERS` it leaves the draws' ways of being recorded alone.
Cost at Goodwood: 82.3 against 85.0 pictures a second while shaders load, 90 both after. The kinds: `P` a pass (width, height, layers<<16 | colours), `S` the same in the sharp view, `M` 32 commands of it, `D` a draw, `C`
compute, `I` compute with its size from memory. Test word `trail` prints the report on demand.

### The course's own detail divisor, the right eye's lamps (GFX-GT7-739, FIX-GT7-738, FIX-GT7-740, 2026-12-22)

- 739: in VR the game divides the distances of all models by a number of the course's own (lodVRHq.discreteBase): Le Mans, Mount Panorama 3.9; Spa, Goodwood, Kyoto 2.6; Autopolis 1.8; Alsace 1.56; Lago Maggiore,
  Grand Valley 1.5; Yas Marina 1.2; Sainte-Croix 0.78; Nuerburgring, Red Bull Ring 0.75; Montreal, Road Atlanta, Sardegna, Trial Mountain 0.52. `SHADGT_VR_EVEN_DETAIL=1.5` (default) is the most it may be in the
  eyes' views. Mount Panorama: the pit wall's fence keeps posts and mesh to its end instead of 20 m; card 66 -> 65 %. Kyoto: 87 -> 86 %, posts there too. 0.75 shows no more. `0`: as the game.
- 738: a lamp's cover looks at a copy of the picture behind it; in the sharp view both eyes got the left one's. The copy has two layers now.
- 740: the sharp view's own full-screen programs go to the front of the build queue (`SHADGT_VR_STEPS_FIRST=0`: not).
- Kyoto at dusk, 12 cars, one run, the card's ms a picture: eyes 4.1 (1290 draws), barriers and copies 1.8, compute 0.8, shadows 0.2, mirrors 0.15; 8.8 in all of 11.1. Fully optimised pipelines
  (`SHADGT_NO_LIBRARIES=1`) take the same 3.1 us a draw: nothing to gain.
- `SHADGT_VR_SHOOT_AT=3,10,20` (development builds): headset pictures at these seconds of the race's clock, so two runs show the same place.

### High Speed Ring in the rain, 12 cars (DIAG-GT7-749, PERF-GT7-750 to 758, 2026-12-22)

Compared inside one race (`RYGT_VR_AB=<letter>`, development builds: old and new take turns every half second):
- 752: GT7's light pictures of 256 to 512 KB (bloom levels, blurs, the reflection cube) went back to game memory after every draw, since FIX-SGT-309 raised the limit for a thumbnail of another format.
  They stay on the card now: 0.4 ms of the card a picture, pictures/s +9.5 % (+-1.6). `SHADGT_GT7_WRITEBACK_HDR=1`: as before.
- `SHADGT_TARGET_ORDER`: no barrier between passes that draw into the same pictures. +5.6 % (+-1.4) and +5.4 % (+-1.1), so on by default; outside Vulkan's rules, only on NVIDIA's cards, which keep the order.
- 750: the driver's optimizer for the falling rain's hull shader: 0.48 -> 0.33 ms for the same number of draws (one run each, the rain is not the same in both).
- `SHADGT_VR_SHADOW_TILE`: +0.5 % (+-0.8), nothing; stays off.
- `SHADGT_DIAG_GPU_FRAME=1` with `SHADGT_DIAG_GPU_TIME=1`: a picture's steps in order, with the pictures written back.
- 755: the moving shadow map (5120x5120) is used in two forms by turns, and each was thrown away and filled again (52 MB) when the game went on to the other. Both stay now (`SHADGT_KEPT_MAP_TWINS=0`: as before):
  78 -> 8 uploads in a race, long steps from it 63 -> 2.
- 756: the culling's guest queue (found by its program `5972569e`) runs on the card's compute queue, beside the drawing (`SHADGT_VR_CULL_QUEUE=0`: with the graphics). The rain comes in the same submits as a lane of
  its own (723), but the submit's shared label belongs to the culling's queue. When some rain work had to go with the graphics, that label was told before it, the game used the memory again, and something wrote (5, 5)
  over an object of the game (most likely that late work; the writer was not caught): a crash in its thread "PCL Event" (libc +0x21c44) after 60 to 190 s, three runs of three. The culling's labels now wait for the rain's graphics work too: two races of 240 s without it, and one of 200 s
  with the sides alternating: pictures/s +10.7 % (+-1.3), between +6 % and +11 % on the way.
- 758: the six faces of the sky cube (`a39432c1`) are made side by side; each waited for the one before (`SHADGT_VR_SKY_FACES=0`: as before).

### The frame's build let go early, safely (PERF-GT7-397, FIX-GT7-763, 764, PERF-GT7-769, 2026-12-22)

`SHADGT_VR_BUILD_EARLY` is on again: the game builds frame F+1 as soon as F-1 is recorded, though the card is still at it and its memory is taken over. High Speed Ring in the rain, sides alternating in one race:
+2.8, +5.8, +4.3 %, and with the guards below +4.9 % (+-0.9). Separate launches showed more (74.7 against 83.0), but launches of one build differ that much by themselves.
What has to be over first: the command thread's copies of the frame's constants (763), its compute lists (764: the particle programs read their emitters where the game wrote them), an open one included. And:
- a frame that made a mirror, gathered views, or read per-frame memory that `per_frame_shadow.h` did not copy counts as recorded only when the card is done with it (`ryty_vr_early.h`): some 2 % of frames.
- a page of the per-frame copy that the last frame's *draws* may still read and that is due again: compared with the copy, and only if it changed the recorder waits for the card (0 to 10 of 600 frames).
  `SHADGT_VR_BUILD_EARLY_WAIT=0`: it doesn't.
- memory outside it that the card reads in place: `SHADGT_VR_WATCH_IN_PLACE=1` (development builds; with `SHADGT_BUFFER_BIND_MEMO=0`) hashes it when recorded and when the card is done. After 764 nothing changed in between.
Development builds write `[early]` lines with the counts. Pictures: word `flash`, 150 s of Tokyo and 100 s of High Speed Ring, before the last guards: no surface out of place.

### The recorder in the pack (PERF-GT7-761, 765 to 768, 2026-12-22)

At High Speed Ring's start in the rain the recorder sets the pace: 12.3 to 13 ms a picture, idle for 0.7 to 1.1. Launches of one build differ (78 to 90 there): the windscreen's drops (`f13d135c`) take 0.24 to 0.93 ms.
- 761: draws whose numbers the card worked out are recorded from the one before too: a job -7.4 %, pictures +-0. 11 million compared, none differed. `SHADGT_VR_REPEAT_INDIRECT=0`: as before.
- 765: the depth and colour picture of one address remember each other; the lookup's shared lock was 2.6 % of the recorder. `SHADGT_TWIN_MEMO=0`: as before.
- 766: a filter by 256 KB blocks before the ranges the compute queue writes. 767: a shorter hash for the texture memo; idle pictures looked for in 4 of 64 parts a frame, not 8.
- 768: a repeated draw with other vertices or tables but the same pictures keeps them. 12 million compared, none differed. `SHADGT_REPEAT_PICTURES=0`: as before.
- 765 and 768 together, sides alternating in one race: a job -7.2 % (+-0.7), pictures +-0; the recorder is busy 50 to 75 % of the time in the pack instead of 83.
- A higher priority for the compute queue is refused by Windows.

### A wrong surface for one picture (FIX-GT7-778, 779, DIAG-GT7-777, 2026-12-22)

At Fuji a picture in two to three minutes had spikes across the sky or a huge wrong surface (both eyes, the next one right again). Not new: build 726 had it too, and it stays with `SHADGT_VR_BUILD_EARLY=0`. The word `flash` finds them
(`flashkind.py`: "SURFACES"); at each one the log now lists what the renderer did in the 150 ms before (`ryty_vr_events.h`, "[events]"), and every 1500 pictures the same without a flash, to compare. Two gaps are closed:

- **778** A mirror is filled by a copy in the graphics list, but the list for the compute queue goes to the card first: the culling could read a mirror not filled yet, or copy the CPU's pages into one the graphics were reading. A compute
  list now takes a mirror only when it is clean and its last copy is done; else it reads the memory where it is. Seen to happen: 9 to 13 times in 150 ms after one mirror was made.
- **779** The per-frame copy: a page due again that had not changed was still copied, later, by the command thread, when the game may have filled it for the next frame. It is left as it is now. Readers are remembered for two frames, and
  dispatches in the graphics list count as readers. An open-ended read past the end of the mapped memory no longer refuses the whole read, which had held back up to 162 of 600 frames.


### Counters that did not start at zero (FIX-GT7-785, DIAG-GT7-782, 784, 2026-12-22)

About once in 200 s at Fuji a surface was wrong for one picture: spikes, or a large flat area. **Found and mended.**

**How it was found.** `SHADGT_VR_PROBE=1` (development builds) puts a check at the end of every vertex and tessellation evaluation shader: a vertex with w 0, not a number, further than 1e6, or x and y both 0 is written to a buffer the CPU reads,
and the word `flash` prints the last five pictures' entries by shader. In a picture that was 10 % wrong the shaders `bb4d7c31` and `d34078bf` put some 16,000 vertices at (0, 0, 0, 0), in ordinary moments none. Their instance numbers were 14,505 and 13,087;
the list of matrices they read (144 bytes each, in the per-frame memory) had 765 entries. Past the end a buffer reads as 0.

**Why.** `5972569e` adds to a table of {count, place}, `9c199f98` sums it up, `542d1c1c` takes the counts and places into the draws' arguments. None of them clears the table. The game's CPU stores zeros there. What the card counted never went back to
guest memory, so there was a 0 already, and a region that takes in a page the CPU wrote keeps the card's words the CPU did not change (FIX-GT7-458, before that FIX-173). The old counts stayed and the new ones went on top.
In 50,000 rounds guest memory was 0 at the start of every one.

**The fix.** `ClearCullCounters`: the first culling of a round (a table not summed up yet) clears the table with a fill. `SHADGT_GT7_CLEAR_COUNTERS=0`: as before. In one race each with the watcher: the highest first instance 1,662 (before: 20,856, in an earlier race 64,997), the most
instances of one draw 338 (before: 694).

**Runs** at Fuji, 100 s each, wrong surfaces: five with the fix, none. Without it: one in two races, three large ones in seven races before. Three longer ones after that were clean too: 849 s in all, where about four were to be expected (chance: 1 or 2 in 100).

**Not it:** FIX-GT7-781, a try that kept the compute queue from making regions, is taken out again: its reason (a new region takes in its neighbours) was wrong, only overlapping ones are taken in. Provoked on purpose without more faults: regions remade, mirrors dropped, cullings moved to the graphics queue.

**Open:** whether the lost cards come from the same counts (a table used before for floats could give a huge count) is a guess. Two gaps seen while reading (the first mended by FIX-GT7-794, the second by FIX-GT7-892): a CPU write while `MakeRegion` runs leaves no copy of the page before it; a region made without an overlap is not
refreshed before its first use.

### Loops without an end (FIX-GT7-774, 2026-12-22)

Six losses of the card from 12-20 to 12-22 have the same report: one running wave (once two), no wrong address (Goodwood, Tokyo Expressway twice, three not known). Two of them were without the compute queue and late completion.
In 28,924 stored shaders two kinds of loops go round 2^32 times when a count read from memory is 0, which is also what a read outside a buffer gives: `i < count - 1` in the culling (`5972569e`) and the
particles (`328363fd`, `a9b05c52`, `6acda3e7`, `323618e9`), and `do ... while (count-- != 1)` over a patch's control points in 1,664 hull shaders. `LoopLimits` in `vk_shader_util.cpp` ends the first after 2^20 turns
and the second at 0; every other count runs as before. `SHADGT_LOOP_LIMITS=0`: as the game has them. **Not proven** that it was one of them: no report named the shader. `SHADGT_VR_TRAIL=1` would, at the next loss.

### Spray, reflections, mirrors (GFX-GT7-795 to 802, FIX-GT7-794, 2026-12-23)

- **801** The game draws spray, smoke and dust into a small picture per eye and picks one of six sizes (480x640 down to 160x213 of 1280x1280) anew for each frame (`0x34ae50a`): what the particles cover stays below half an eye's pixels. In the rain
  the size changed 129 times in 2,800 frames, 39 times for three frames or fewer; that is what looked like a low frame rate. The sum behind it (+0x298, filled in `0x34ac050`) is now set so that the size changes slowly: coarser after 6 frames,
  finer after 60. The budget is 4 eyes instead of 0.5, so that thick spray is drawn finer: 0.13 ms a frame for both eyes measured with 6.7 eyes covered at the finest size. `SHADGT_VR_SPRAY_SIZE=0..5` holds one, `game`: as before; `SHADGT_VR_SPRAY_BUDGET`.
- **795** The effects count each frame as 1/60 s, at 90 a second everything flew 1.5 times too fast. They now get the race's own step: 1.00 s a second measured, before 1.50. `SHADGT_VR_EFFECTS_CLOCK=0`: as before.
- **796** `SHADGT_VR_PUDDLE_RATE=30|60`: splashes from puddles start more often than each 1/15 s. Off: almost none were asked for in the race measured.
- **802** A rival within 30 m mirrors the live surroundings, one beyond a fixed picture of 128x128 made for that part of the track (`0x2598017`, one number for all, no blend). The limit is 60 m now: `SHADGT_VR_CAR_CUBE_RANGE`. Neither picture is
  corrected for the place of the car; much further, a rival in a tunnel would shine with the light outside.
- **797** The live surroundings are drawn with sides of 512 pixels, not 256 (+40 MiB). `SHADGT_VR_CUBE_PIXELS=256`: as before.
- **798** `SHADGT_VR_GLINT=1..64`: small bright spots on paint survive the smoothing. Off (1): no clear gain in pictures of one race.
- **799** The mirrors' glass takes 16 looks at its picture: the fence behind sparkles less, lamps keep their glow (Daytona at night). `SHADGT_VR_MIRROR_AA=0`: as before.
- **794** While a region is made, the pages the CPU writes are kept and pictures in it are taken back first (`SHADGT_REGION_MAKE_SAFE=0`: as before). 1,200 regions remade on purpose in 150 s of rain: nothing broke, pictures a second the same.

- **805** Watkins Glen fell to 5-45 pictures/s about every ten seconds, and the headset missed refreshes too. A track's meshes lie one after the other in memory; each one drawn for the first time shared a page with the region
  behind it, so the region grew by a few KB at its front, and all 879 MB were made and copied again, up to 17 times in a quarter of a second. A region that grows towards the front gets 8 MB of room there now
  (`SHADGT_REGION_GROW_FRONT_MB`, 0: as before). Three races before: least 5 to 41, 55 to 62 big regions made; after: least 82, none. Test builds print `[made]` (large or slow allocations), `[grown]` (regions from 64 MB) and `[late]` (pictures after 60 ms).
- **803** `SHADGT_VR_RAIN_CULL` (on since 849, 0: off): falling rain (hull 11dde19e, ps 1448492e) too faint for the pixel shader's own limit or outside the view is left out in the hull shader.
  `SHADGT_VR_RAIN_FINE=1..5` with it: narrower streaks in the sharp view (another look).
- **804** Dev word `passavg`: a frame in ten is timed again and again, every 12 the mean of each step (named by its last draw's pixel shader) and of the gaps between steps. **A step's time holds what it waited for**: the drops on the windscreen
  (f13d135c) showed 1.8 ms a frame, but a race with them hidden every other turn (`abw.sh`, word `hide=`) gained 1.5 to 2.6 pictures/s; the falling rain showed up to 1.2 ms and gave 2.1 +-3.7. Only believe a cost after that test.
- The game picks other rivals and another sky for each start of the same race, so two launches of High Speed Ring in rain differ by up to 20 pictures/s with the same build. Compare inside one race.

### On a monitor (PERF-GT7-321, 2026-12-23)

What serves a monitor as well asks `RytyVr::SceneRuns()` instead of `InStereo()`: without a headset that is GT7 in a race or a replay. It is in builds without OpenXR too (`gt7_scene.cpp`, `gt7_stars.h`).

- On as in the headset, with the same switches: 401, 408, 411 (waits), 734 (`SHADGT_TARGET_ORDER`), 332 (`SHADGT_VR_STAR_SKIP`), 388 (only without DLSS, FSR 3 and frame generation in the presenter).
- With `SHADGT_VR_PARTICLE_QUEUE=1`, the default on NVIDIA (PERF-GT7-329): 318, 398, 399, 723, 756, and occlusion counts without a wait (351). `2`: the frames take turns of 16 with and without the compute queue, the times of both are logged every 10 s.
- Left to the headset: a frame's end told early (395, 397, 769: tried on a monitor, flickers and gains nothing), the copy of the per-frame memory (303: bindless draws have one of their own, `frame_copy.h`; off, `SHADGT_GT7_FRAME_COPY=1` turns it on and `3` takes turns of 16 frames and logs both times), draws repeated from the one before and remembered choices (384, 396, 404, 714: they need descriptor sets, a monitor runs bindless), larger far shadows (454: `SHADGT_GT7_FAR_SHADOW` works there), and what is about two eyes.

### Switches to try, all off (GFX-GT7-731 to 735, PERF-GT7-734)

Cost with release 813 (23 December, Varjo, last 45 s of a race, mean / least pictures/s). Red Bull Ring in rain: none 89.0 / 86; TREES, CROWD=2, BLOOM_FINE, VIRTUAL_PROBES, MIRROR_GLARE and FAR_HEADLIGHTS together 89.3 / 87; SHADOW_MAP_SIZE=2048 89.1 / 87;
MIRROR_SCALE=1.5 88.9 / 85; EYE_PIXELS=1536 87.2 / 82. High Speed Ring in rain: the first two groups 89.8 / 86, with the mirrors 84.6 / 80. Seen once with the first two groups (Montreal, low sun): a row of bright dots across the road, cause unknown.

Better: `SHADGT_VR_TREES`, `SHADGT_VR_GRASS` (does nothing on the six courses looked at: they ask for full grass already), `SHADGT_VR_MIRROR_GLARE`, `SHADGT_VR_FAR_HEADLIGHTS`, `SHADGT_VR_VIRTUAL_PROBES`,
`SHADGT_VR_SMOOTH_WET`, `SHADGT_VR_DARK_GAIN=<stops>`, `SHADGT_VR_MIRROR_SCALE=1.5|2`, `SHADGT_VR_BLOOM_FINE=1`, `SHADGT_VR_FOG=1`, `SHADGT_GT7_SHADOW_MAP_SIZE=2048`. Faster: `SHADGT_VR_SKY_HALF=1`,
`SHADGT_VR_SHADOW_TILE=1|2`, `SHADGT_VR_WET_ROAD=1` (visible), `SHADGT_VR_PLAIN_TWINS=1`.

### GT7 1.73 on the Varjo (2026-12-23)

- Works: stereo, sharp view, mirrors, head pose, Sophy, the Power Pack, the 90 Hz race step.
- Rainy Suzuka in the pack: 62 pictures/s, as 1.71 with the same build. The first drive on a track builds what only 1.73 uses
  (some 270 pipelines there, about 12 a second); the second had 160 left. 1.71's shader store works: copy `shaders` whole.
- 1.73 has no texture limit for Suzuka (course +0x1abc: -1, 1.71: 3); the offset is the same.
- A 1.71 save must be converted (`SaveImport173.Change`, a fresh 1.73 save as the template): unconverted, 1.73 starts a new game and writes over it.
- FIX-GT7-825: opening the Power Pack closed the game (`St11logic_error: sceWebBrowserDialogTerminate: not initialized or still running`): RyGT's
  `libSceWebBrowserDialog.prx` of 2026-12-17 throws; the source has the cure (FIX-RT-171), the released library not. The renderer puts right ones over
  its six functions, for 1.71 too. Log: "closing a web page can't end the game (6 of 6 functions)". `SHADGT_GT7_DIALOG_FIX=0`: the library's.
- FEAT-GT7-824: 1.73's five retry waits, in the renderer. `RYGT_GT7_RETRY_WAIT=1`: the game's waits.
- The flat race view's own field of view (FEAT-GT7-202/258) comes from the renderer when libScePad is older than 1.73's support (FIX-GT7-900; nothing in the headset). Still off: the preparation tour, the game log.

### SUGO, and what 1.73 does differently on the card (2026-12-23)

SUGO (new in 1.73) ran at 0 to 10 pictures/s. Its culling runs once a mesh: 400 jobs of `5972569e` and 400 of `7dd8d7b6` a frame in some
22 rounds, where Suzuka has 15 of each. Four things of ours cost time per job. At night, 16 cars, stand-in headset, mean pictures/s:

| | pictures/s | card busy |
|---|---|---|
| before | 0 to 10 | |
| PERF-GT7-818: a range the card wrote is compared with the game's bytes once an upload epoch, not once for each of its pages | 44 to 48 | 90 % |
| PERF-GT7-826: the card's own ranges in the per-frame copy may be 8 MB (its lists are 1.15 to 1.3 MB; over 1 MB they stayed in the PC's memory, and each frame was held back until the card was done) | 47 to 49 | 89 % |
| PERF-GT7-833: one snapshot and one write-back a culling round instead of one a job, each with three full barriers | 60 to 62 | 66 % |

- Now the recorder sets the pace there. The compute queue's answers to the culling came after 6 ms, now after 0.4.
- The game does rewrite memory the card wrote in the same frame (26 times in one race start). Leaving out the comparison for large ranges
  within a frame lost the device: draws took their instance counts from old bytes.
- PERF-GT7-833 holds the write-back in `Stream::open_writeback`; `GlobalBarrierWith` closes it before anything else is recorded.
  `SHADGT_GT7_CULL_WRITEBACK=0`, `SHADGT_GT7_FRAME_COPY_LARGE=0`: as before.
- How it was found: `SHADGT_DIAG_GPU_TIME=1 SHADGT_DIAG_GPU_FRAME=1` (test build too now). The graphics queue had 9 ms of work in a frame of 21
  and one hole of 11 ms. `[ga]` lines time the compute queue's lists job by job; the word `times` prints `[ascb]` lines: what orders a job after
  the one before, and where each of its buffers lies (R region, F per-frame copy, M mirror, G guest memory).

Also found:

- FIX-GT7-830: `s_cmpk_*_u32` takes its constant without a sign. 1.73's four light filters of the reflection probes ask
  `(word & 0xffff) != 0xffff` (has this lamp a pattern?); against 0xffffffff that was always so, and each plain lamp was multiplied by another
  lamp's pattern. Wrong lamp light in reflections on 1.73 only: at night, in tunnels, under track lamps. Stored translations with such a
  constant are made again (fix bit 8192). `1efca59c` (`s3 >= 40000`) changes in both versions.
- FIX-GT7-831: in a third of the launches a small mirror beside a buffer the card writes was made and dropped again every other frame, and each
  such frame was held back (PERF-GT7-769 off for 45 to 67 % of the frames). No mirror is made there for a while now.
- PERF-GT7-832 (`SHADGT_VR_LANE_RING=1`, off): the compute queue's lists get a ring of their own, so that they do not wait behind draws in the command
  thread's. At Suzuka in the rain the five lists the game's build waits for lie there some 3 ms a frame. Not measured yet.
- 1.73's own content at Suzuka: 5 to 8 % more draws, no texture limit, a map of the surroundings of 8192x8192 (GFX-GT7-454).
- `SHADGT_ASYNC_COMPUTE=1` (PERF-SGT-496) needs bindless and does nothing in a headset.

### SUGO's culling jobs, comparisons in one race, cheaper rain (2026-12-24)

- PERF-GT7-834: the command ring is held for a whole repeated job, so its few commands are handed over at once.
- PERF-GT7-835 (`SHADGT_REPEAT_JOBS`, `SHADGT_REPEAT_JOBS_DIRECT`): a culling job that differs from the one before only in its constants is recorded from that one: a job of
  the recorder -8 to -10 % at SUGO, pictures +2 %. `=check` records each in full too and compares: 2 of 2.3 million differed, both a large list copied for one job whose mirror was
  ready at the next. The bytes were the same; such a job is not repeated any more (PERF-GT7-843). Others differed because another thread changed something in between.
- PERF-GT7-836 (`SHADGT_VR_FAST_CULL=1`, off): culling jobs overtake the draws before them. No gain (SUGO -1 % +-1.4, rainy Suzuka +0.9 % +-1.0): the game then waits elsewhere.
- PERF-GT7-837 (`SHADGT_VR_JOIN_AHEAD`): the right eye's draw joins the left one's before it is queued: -2.7 % a job. PERF-GT7-838 (`SHADGT_VR_KEEP_SETUP=1`, off): -1.5 % a job.
- FIX-GT7-839: `retired_samplers` has a lock of its own. The recorder and the binder waited for each other after some minutes and the game froze. The fault came with FEAT-SGT-022.
  `SHADGT_TEST_SAMPLER_LIMIT=256` brings it on within half a minute without the fix.
- PERF-GT7-842: a write-back plan compared each of its pages with all others. In one race a culling job went from 9 to 73 us that way. Test builds print `[plan]` lines.
- DIAG-GT7-844: `RYGT_VR_AB=<letters>` compares several things by turns in one race; capitals hide the pixel programs of `RYGT_VR_AB_HIDE=<hash>,..`; `RYGT_VR_AB_FROM=<s>` leaves the
  start alone. A script gets the speed, the comparisons, the recorder's profile, the chain of waits and the card's steps from one start.
- **What a thing costs in truth is told by hiding it.** Rainy Suzuka, pictures/s without it: falling rain +5.4 % (+-1.7) and +3.1 % (+-0.8), drops on the windscreen +4.2 % (+-1.1), the
  smoothing over time +3.6 % (+-0.8). `passstats` for one picture: the rain's 28,181 streaks shade 157 of the sharp view's 227 million pixels.
- PERF-GT7-845 (`SHADGT_VR_SOFT=1448492e`, off): those are shaded once for 2x2 pixels (a shading rate for that pass, in both views): +1.4 % (+-0.8) on top of `SHADGT_VR_RAIN_CULL=1`.
  Passes of one layer are the right eye's; without them only the left eye had it.
- The recorder's profile at SUGO: 14 % of its time it is out of work, 5 % it waits for the card; nothing else takes more than 4 %.
- **847** `RYGT_VR_AB_HIDE` also takes `p<W>x<H>` (all passes of that size), `sharp` (the sharp view) and `q<n>+<m>` (the compute jobs of those guest queues). Rainy Suzuka, pictures/s without: the 1280 passes +13.1 % (+-1.2),
  the sharp view +18.1 % (+-2.1), the mirrors +0.5 % (+-0.9), queue 9 +1.2 %, queues 1 and 2 +5.8 % (+-1.0), queue 8 +1.6 %. SUGO: none of them gains anything, only the processor limits it.
- **848** In a race in the headset the game keeps to one half of a processor with two groups of cores; the recorder, the decoder, the binder and the command thread get a core each on the other (`SHADGT_VR_PLACES=0`: as before;
  needs `SHADGT_VR_HELPERS_AWAY=1`). In one race: SUGO +4.1 % (+-1.8) near the 90 limit (69-75 before, 84 after at the start of a race), rainy Suzuka +4.4 % (+-0.8).
- **849** The cheaper rain (803) is on by default: how much falls differs from start to start, 7 to 314 million of its pixels a picture in the sharp view. In one race at Suzuka +3.2 %; no difference seen in daylight or under lamps.
- **FIX 850** The descriptor pools have a lock of their own (the rarer freeze of 839's kind); the binder is only waited for when samplers are dropped. Compiled and raced, not provoked.
- **851** (`SHADGT_VR_COMPUTE_PRIORITY=default|high`, off): the compute queues' priority is not what makes their lists slow; `high` is refused without administrator rights.
- **852** (`SHADGT_VR_DROP_WAITS=0`: off): a submission does not wait for work of the card's other queue that is done already: rainy Suzuka +1.5 % (+-0.65), SUGO -1.3 % (+-1.1).
- **853** (`SHADGT_VR_LEND_COUNTERS=0`: off): the particles' and the rain's jobs count each living particle in the game's own memory, a trip over the bus each. In a compute list they count in the card's
  memory, with a copy before and after. Job 8f9bc4ac: 0.75 ms on average (2.5 at most) before, 0.09 after. Only from four groups up. Rainy Suzuka +5.8 % (+-0.8) and +5.7 % (+-0.7), SUGO +0.2 % (+-1.0).
- **854** (`SHADGT_VR_EXACT_USES=1`, off): a compute list waits only for draws of the very bytes it writes: +0.5 % (+-0.5). With none of these waits at all (letter y): -1.7 % (+-0.6), so nothing is to be had there.
- **855** (`SHADGT_VR_RAIN_FAINT=<opacity>`, off): nearly every streak of falling rain is 0.1 to 0.4 % opaque, some 28 of them over each other. Of those fainter than the limit some are drawn, as strong as the limit, by their number
  in the draw (the same in both eyes and views): the light stays the same. With 0.004 to 0.02 the rain's pixels go from 25-30 to 6-13 million in the wide view. Not compared within one race: a limit is a constant of the shader.
- **856** (`RYGT_VR_LEVEL=1`, test builds; the test scripts set it): a headset that lies on the desk is tilted, and the sharp view then looked at the windscreen's edge: 10 or 250 million pixels of rain in it from start to start. Now
  the way it lies at the start counts as straight ahead and level, the tracking stays on. **Numbers from before are too good or too bad by that much.** How hard it rains at Suzuka differs from start to start too (60 or 80 pictures/s).
- **857** (`SHADGT_VR_FRAME_COPIES=3`, off): three copies of GT7's per-frame memory take turns, so that the recorder does not wait for the card to be done with a page (190 waits of some 3 ms in 600 frames before, 25 after). Suzuka in rain
  -1.1 % (+-0.7). With 836 and 832 again (+0.0 and -0.8 % +-0.8) and 854 that is the fourth wait that gains nothing there: the card's graphics queue is the limit (10.5 ms of lists, some 1.9 ms of Varjo's compositor).
- In the driver's view, Suzuka in rain, pictures/s without: the drops on the windscreen +3.1 % (+-0.7), the falling rain +2.9 % (+-0.7), the whole sharp view +10.8 % (+-0.9).
- **858** The decoder reads the queue's wake-up flags without taking the recorder's cache line. Not measured alone.
- **859** The usage profile (PGO) can come from VR races on 1.73: SUGO twice, Suzuka and Tokyo in rain. The merge of 23 December had brought upstream's, from flat
  GT Sport, into the release builds. SUGO: a job 1,423 -> 1,336 ns, slowest seconds 72-75 -> 80-84 pictures/s.
- `twinlog`'s record of what each pass reads took a lock for every binding in test builds: only with `RYGT_VR_TWINLOG=1` now.
- **860** (`SHADGT_VR_JOIN_CLEARS=1`, off): clears and whole copies straight after one another share a barrier: Suzuka in rain -1.4 % (+-0.4), Tokyo in rain -2.1 % (+-1.2). The fifth of the waits that gains nothing.
- Lead, not done: in Tokyo at night one pass of the sharp view (264 draws, 1.6 ms at worst) shades every pixel four times, 32.9 for 8.4 million. Elsewhere hardly any overdraw (Suzuka: at most twice, in cheap passes). Drawing near things
  first would give 0.4 to 0.8 ms there, but the order of coplanar draws (road markings) must stay.
- A race counts only while the headset is awake: "900 frames not shown" in the log means its compositor slept. Another window over the preview is enough to make it sleep.
- **SUGO in the headset is not the stand-in's SUGO**: 78 pictures/s and the card 94 % busy (stand-in 88, the processor the limit), in rain 66. Varjo's compositor takes a steady 8.6 % of the card whatever layers it gets (without the counter 8.4,
  without the sharp view 8.6), the desktop 3 %. With the whole sharp view hidden SUGO gains only 1 % (+-3): the frame is a chain of some 3.4 answers the game waits for.
- **854 is on now.** One particle job a frame (`e91f7a6f`) waited up to 9 ms for drawing by the block rule, and the culling behind it in the same queue with it: 2.1 ms a frame. Exact rule: SUGO in the headset +3.1 % (+-1.0). Tried again there and still
  off: 836 +1.2 % (+-0.9), the lane ring -0.9 % (+-0.9), 857 -2.1 % (+-1.5).
- **861** (`SHADGT_GT7_LIST_WRITEBACK=0`: off): the jobs of `7dd8d7b6` in a round share one write-back plan as those of `5972569e` do (833).
- **FIX 862** (`SHADGT_PERFRAME_LOOK_AGAIN=0`: as before): the per-frame memory is mapped in blocks of 2 MB, now and then a later one first. A write there made a region, which grew over the culling's tables and stayed: a job of `7dd8d7b6` took 61 us
  instead of 3, SUGO ran at 45 (37 of 2,013 test logs have the sign, "end kept"). Such a block counts as per-frame memory at once now. `RYGT_TEST_PERFRAME_HOLE=100` brings the case on: 44 pictures/s before, 78 and 85 after.
  A half cure (the end known later, the region still there) lost the card: writes went to the per-frame copy, reads took the region, so counts were stale. The loss at Grand Valley on 23 December has the same sign in its log; over all logs
  the losses are not more frequent with it, so this explains one of them at most.
- **The monitor's picture costs 3.5 %** in the headset: by turns of 3 s (`RYGT_TEST_MONITOR=1`) with it 74.5 and without 77.1 at Suzuka in rain, 83.5 and 86.4 at SUGO (+-0.7 to 1.4). `RYGT_VR_AB` cannot tell: its count of pictures
  hangs on that step. Default unchanged.
- 915: the check of repeated jobs with 854, 861 and 862: 3.4 million at SUGO, none differs.

### Stored pipelines and NVIDIA's own cache; the reflection cubes (863 to 868, 2026-12-24)

- FIX-GT7-863: every file of a stored pipeline holds a 2 MB block that only fits the base in NVIDIA's own cache on the disk (`%LOCALAPPDATA%/NVIDIA/GLCache`). That
  cache was emptied after it had grown to about 10 GB, and from then on the driver refused all files: 246 ms each instead of 0.3. It gives back what it was started with,
  so a refused file was never replaced. Now it is dropped, and written anew at the next start. `KeyVersion` 3 makes a finished precompile count as not done; it does not
  change the keys, so old files have to be moved away by hand.
- PERF-GT7-865: the driver's own cache is off in GT7 on NVIDIA (`SHADGT_DRIVER_SHADER_CACHE=1`: on). The files hit just as well (4,960 of them, 0.3 ms) and the cache no longer
  grows. It does **not** help when that cache is emptied: with its file moved aside all were refused again.
- FIX-GT7-897 (`SHADGT_CACHE_BASE_GUARD=0`: off; written, not yet built or tried): the start asks whether the driver still takes the files. It makes up to 8 compute pipelines from the
  very files that were taken at the last good start (`base.txt` in the pipelines folder). One taken: all is well. All refused, at least 4: everything is built once more on the splash
  screen into files with a number in their names (`<key>-g1.vkpc`); nothing is deleted, and an earlier generation is used again when its files are taken again. Generation 0 is the
  names and the precompile record of the builds before. With bindless on (GT7 on a monitor) there are no recipes to ask with; the generation in `base.txt` is used unasked.
  All refused but no room for new ones (less than 20 GB free), another copy of the game writing the store, or `base.txt` not writable: nothing is built, and for that start no refused
  file is removed or written over and no compute pipeline gets a new file, so the store stays whole and the next start notices the loss again. Until there is room the shaders are
  compiled in the race at every start; the log says so.
  A build of more than 5,000 pipelines now says on the splash screen why it is made and about how long it takes (`SHADGT_SPLASH_BUILD_TIME=0`: off; both games).
- PERF-GT7-864 (dropped): pipeline binaries. Each loaded one keeps 2 MB of memory; 30 GB half way through.
- PERF-GT7-866: the second face of the sky cube no longer waits for the first (`SHADGT_VR_SKY_FIRST=0`: off). 0.03 ms by the card's times; not seen in pictures/s.
- PERF-GT7-867: the jobs that make the smaller levels of the reflection cubes read and write the cube itself (`SHADGT_CUBE_IN_PLACE=0`: off). Before, each level of each face
  was a picture of its own, copied out, cleared and copied back. Suzuka in rain, headset: **+2.31 % (+-0.41)**, twice what the steps' times promised. `RYGT_TEST_CUBE_CHECK=1`
  makes some jobs again the old way: 9,305 levels, none differs.
- DIAG-GT7-868: every second cube left out (`RYGT_VR_AB_HIDE=h1+2`, `j1+2` the two relit ones alone). Suzuka in rain +3.4 % (+-0.8) and +0.3 % (+-0.9), SUGO +0.5 % (+-0.9) and
  +1.6 % (+-1.1): it is the car's own cube that costs. Not built as a setting: its reflections would move at half the rate.
- PERF-GT7-869: levels that the game draws one by one (car reflections, mirrors, light probes) are drawn into the picture that holds them (`SHADGT_LEVELS_IN_PLACE=0`: off). Headset:
  Suzuka in rain **+1.81 % (+-0.44)**, SUGO +1.01 % (+-0.81); 4,400 draws made both ways (`RYGT_TEST_LEVEL_CHECK=1`), none differs. A first comparison said -2.5 % and -11 %: letter `m` also ran
  the test of DIAG-GT7-780, which throws memory mirrors away. Such tests need `RYGT_TEST_STRESS=1` now. Look for a letter in `g_what ==` as well as in `Side(`.
- The card at both tracks: 95 % busy, but 250 W. A picture is some 340 steps that wait for each other (SUGO 250); taking such full stops out gains more than the steps' own times say.
- `SHADGT_PREWARM_LIMIT=4000` in tests: no wait on the splash screen while the store is not complete.

### The VR part itself (2026-12-24)

- **A lookup at every draw**: `LevelInPlace::On()` asked `getenv` outside of its static: 1.6 us for each full draw, SUGO 74 to 78 instead of 84, and `SHADGT_LEVELS_IN_PLACE=0` did not help.
  Found by comparing the machine code of two builds and the `[jobs]` lines (draws dearer, everything else not). Switches belong inside the static's initialiser.
- **Another program that asks for the headset's cameras** during a race probably costs speed (not measured); Varjo's log shows it: `Feature VideoRendering: ON/OFF`.
- **The headset asleep:** Varjo's compositor stops ("Compositor standby: OFF -> RENDER") when nobody wears it and no window shows its view. Keeping Varjo Base's window, or its pop-up, in front is enough.
- **Without eyes the sharp area is 44 degrees wide** in the middle, with them 30 around the gaze, both 2048 pixels. SUGO: words `dense gazeswing` 82.6, without 79.3 (one race each). Tests use the words now.
- PERF-GT7-870 (`SHADGT_CORNER_IN_PLACE=0`: off): the glow's small pictures go straight into the textures the next step reads. Suzuka in rain +1.1 % (+-1.0), SUGO +2.1 % (+-1.9, headset asleep); 2,800 draws compared, none differs.
- PERF-GT7-871 (`SHADGT_VR_STEP_CONSTANTS=1`) and 872 (`SHADGT_VR_EMPTY_SPRAY=1`): off. SUGO +1.5 % (+-2.3) and +1.1 % (+-1.8): right (21,000 and 80 compared), but not proven to gain.
- Not worth it: leaving out what the lenses hide (17 % of the wide view's width, but 0.05 ms, its cost is triangles); the frame counter as a quad (0.05 ms). The headset takes four views as one layer already.
- **The display panel that jumps** (DIAG-GT7-873, `RYGT_TEST_HUD_LOG=1`): for one picture it stands about 0.23 m ahead. Seen in two races (928, 933), not in five others; the game's own values were right in 7,400 passes, but in races without a jump.
- SUGO's slow first ten seconds are the track's first upload, not its finish line: on lap 2 the car crosses it at 86 to 90.

### Slow starts, the jumping display, the headset's pace (2026-12-24)

- **Why one SUGO start in five was slow, and the display's panels jumped:** a mirror widened to 4 MB (PERF-GTS-388) over the heap with cars and cameras (ec064 to ec06b here), kept although written each frame (PERF-GT7-193).
  Signs: `[watch]` calls 33,000 instead of 13,000 in 5 s with places at ec06...; the tick needs 40 us instead of 2 from the cars' switch to the camera's; `[hud] off` lines, all BETWEEN. 78.5 instead of 84 pictures/s.
  PERF-GT7-880 (`SHADGT_MIRROR_NARROW=0`: off) makes such a mirror anew without what nobody reads; `[narrow]` lines tell. Seen to work in two starts. Not raced yet: Tokyo for long (FIX-180, mirrors without slack), the monitor.
- FIX-GT7-874 (`SHADGT_VR_HUD_STEADY=0`: off): the panels take the car of the camera's tick. `RYGT_TEST_HUD_GAP=400` brings the fault about at will: 1,338 wrong updates without, 0 with it. With a pause and Retry (gap 400): one picture wrong around the pause (its three panels), none in 40 s after Retry. Replay not tested.
- FEAT-GT7-881: number, Sophy sign and test title on one card. **No second quad layer:** with two, Varjo's compositor went to half its refreshes now and then ("refresh told 11.11 to 22.22 ms", 714 to 851 of 900 used), 74 instead of 84. Each alone cost nothing.
- The headset's pace, by turns at SUGO (`RYGT_VR_AB_STRETCH=10`): 875 (`SHADGT_VR_HEAD_AT_SHOW=1`, `_AHEAD_MS=15`) head's age 16.2 +-4.8 ms instead of 18.4 +-8.2, same speed; 876 `SHADGT_VR_DELAY_KEEP=360` 0.64 wrong pictures a second instead of 1.58, but with 875 on 2.45 instead of 1.15: off; 877 clock lock 1.19 and 1.29: off; `SHADGT_VR_WAIT_LATE_MS=3` 1.73 instead of 0.50: worse.
- PERF-GT7-879 (letters, hulls as repeats): 120,000 compared, none differs; -3.2 % and -2.0 % ns a job, +0.4 % (+-1.1) and +1.0 % (+-1.3) pictures: off.
- 875 is on by default, 15 ms ahead: 4.4 ms give or take instead of 7.8, 15.6 ms old instead of 22.2. Its price: 1.2 wrong pictures a second instead of 0.8. Not judged by a wearer yet.
- **Spa's starts differ because it rains in some of them** (time 2): 70.5, 78.8, 78.7 with rain, 81.6 without. Card, last 3 blocks of `SHADGT_DIAG_GPU_TIME=1`: 9.35 ms in rain, 8.95 dry; rainy SUGO 10.63. "1280x1280x1" on a GPU-KIND row is the size of the segment's LAST pass (the right eye's drops), the name its largest draw: the scene is not drawn one eye at a time. The drops (f13d135c, vertex 9dec127e) cost 0.05 ms in 11 starts and 0.4 to 1.2 in 8, also where they shade no pixel: DIAG-GT7-883 tells the memory of their lists.

### Small tables beside what the card writes, and what joining can still bring (PERF-GT7-885, DIAG-GT7-886, DIAG-GT7-887, 2026-12-24)

- The drops on the windscreen (pixel f13d135c, vertex 9dec127e) cost 0.05 to 0.1 ms a picture in most starts, 0.8 to 0.9 in some. In those the game's 4 KB table (slot 3) shares a 16 KB page with a list the card writes each
  frame: it counted as just written and was read over PCIe, not copied. Seen in five starts of five of that kind. A second kind (0.4 to 0.6 ms with the table copied) is not explained.
- PERF-GT7-885 (`SHADGT_GPU_WRITE_EXACT=0`: off): the record of card writes keeps the first and last byte written in each page, for spells of eight frames. Inline writes (WRITE_DATA) and pictures waiting to go back are noted
  too now: the coarse pages had hidden that they were not. By turns (letter z): +2.0 % pictures (+-0.9) at rainy SUGO, +1.2 % (+-1.0) at rainy Suzuka; 1 to 2 reads a picture are concerned, 1,200 read what the card did write.
- DIAG-GT7-886 (`RYGT_TEST_JOIN_CHECK=1`): is the word that tells the eyes of a joined draw (714, 837) always the same one of its program? Yes, in 7.7 million joins of 951 programs (rainy SUGO, Nuerburgring).
- DIAG-GT7-887 (`RYGT_TEST_CEILING=1`, letter x): joins the eyes of card-counted draws with the wrong words, to see the most that could bring: a job -2.8 % (+-0.8), pictures +0.2 % (+-0.9) at rainy SUGO. Not built.
- PERF-GT7-882 (`SHADGT_VR_USE_TABLE`): the larger table never ran full in rain and brings nothing there (+0.15 % +-1.27).

### Rain and culling back beside the drawing (PERF-GT7-888, 889, 2026-12-24)

- PERF-GT7-854 notes the bytes the graphics work uses, but only the frame of the use: each use of this frame counted as one of the list being recorded, though that one had gone out long ago. A rain job that writes such a list
  went with the graphics, and all later jobs of its guest queue followed, the culling too: at rainy SUGO half of 92c91ee's and 2 to 49 % of 5972569e's, 0.25 to 0.45 ms of the graphics queue a picture.
- PERF-GT7-888 (`SHADGT_VR_USE_LISTS=0`: off; letter e): the use has its list's number, as the block rule before 854 had. None of them goes with the graphics any more. By turns: rainy SUGO +4.6 % (+-1.3) and +3.2 %
  (+-1.2), rainy Suzuka +2.9 % (+-0.8). Rainy SUGO 82.8 and 83.7 pictures/s, rainy Suzuka 85.0 (build 950).
- PERF-GT7-889 (`SHADGT_GT7_WRITEBACK_SPRAY=0`: on): larger RGBA16F steps of exposure and spray stay on the card: -1.0 % (+-0.9), off.
- The error given with [ab] is too small: a race with both sides alike (letter `-`, with the card's time measured) gave -2.2 % (+-1.0). Below 3 % repeat, or take several tracks.
- `SHADGT_DIAG_GPU_KINDS=600`: more rows than the 70 largest, which hold 80 % of the time. The rest at rainy SUGO: 1.8 ms in 900 small kinds, among them 0.23 ms for the light's small steps (160 to 16 pixels, 17 passes).
- After a review (build 953): reads in place that no memo answers, reads over 64 MB (only their overlap with the lanes' lists) and inline writes are noted too, and the rule holds in the headset only: on a monitor planned buffers
  and vertex records are bound without a note. By turns again: rainy SUGO +4.7 % (+-0.8), Spa in rain +1.0 % (+-1.3).
- `RYGT_TEST_USE_CHECK=1` (DIAG-GT7-890, test builds): keeps what shaders and vertices really bound and tells of each lane let through over a use nobody waited for. None in 473,000 writes at rainy SUGO and 417,000 at rainy
  Suzuka (953); with every eighth note lost on purpose (`=lose`) some 30 in 600 frames. It does not see indices and arguments, which GuestBuffer notes for every draw.
- No class members behind `RYGT_VR_DEV`: it is set for some files only, and the class then differs between them (951 crashed at the start; three older ones are mended too).

### Fixes of 2026-12-24 (builds 955 to 958)

- FIX-GT7-891: a list for the second queue still open goes out before a lane is told to wait for it; lane, side list and main list could wait for each other for good (second queue only, a monitor's default; never seen).
- FIX-GT7-892: a region made without an older one under it takes in what the CPU wrote meanwhile before its first use.
- FIX-GT7-894: cs 0x850c97f9's list length is limited to 4096 (`SHADGT_LOOP_LIMITS`). With 0x3f800000 forced (`RYGT_TEST_LIST_COUNT=1`, test builds) the race goes on.
- FIX-GT7-895 (`SHADGT_VR_RACE_PHYSICS`, 0 until driven): the original project's corrections for more than 60 steps a second, by our fixed step. 1: pedals, damage, slipstream, referee and other counters; 2: driveline and contacts too.
  `RYGT_TEST_STEP_COUNTS=1`: the slipstream counted 90 a second, 60 with it. Rainy SUGO 82.9 off, 80.3 and 81.6 on (one start each), the same work a job.
- FIX-GT7-896 (`SHADGT_VR_CENTRE_ON_WEAR`): one recentre when the headset is put on. Tested with the stand-in (`FAKEHMD_WEAR=20`).
- FIX-GT7-897 (`SHADGT_CACHE_BASE_GUARD`), FIX-GT7-898 (`SHADGT_DRIVER_CACHE_DIR`, or `driver-cache.txt` beside the stored shaders): NVIDIA 617.42 obeys `__GL_SHADER_DISK_CACHE_PATH`. Files copied into that folder are
  thrown away at the start, with a higher size limit too, so a copy can't restore a lost cache; a folder the driver filled itself is taken again at every start (18,526 of 18,527 stored pipelines).
- Tried and taken back: the kept shadow maps (755) for SUGO's 3584 and Trial Mountain's 3840 as well: no longer made anew, but dry SUGO 78.0 and 78.9 against 83.1 and 83.2 without. At larger maps (Nürburgring, rainy Suzuka) it costs nothing.
  PERF-GT7-879 at rainy Spa: no gain, stays off.
- Rainy Spa, 14 to 26 s after the start, has twice the objects: `SHADGT_VR_CAR_LOD` 3.4 -> 2.2 with `SHADGT_VR_EVEN_DETAIL` 1.5 -> 2 gives 86.9 instead of 81.3 (one race each). Not a default: visible.

### More fixes of 2026-12-24 (builds 959 to 964)

- FEAT-GT7-899: `SHADGT_VR_CAR_LOD` is 3.4 unless set; the launcher's Graphics page has it and `SHADGT_VR_EVEN_DETAIL` (`loader/VrDetail.cs`).
- FIX-GT7-900: the flat race view's field of view on 1.73 (exe 0x1cfb592) by the renderer when libScePad answers Unavailable. Seen at 100 and 130 %.
- FIX-GT7-901: in the flat seconds before the start the game counts two refreshes a picture, so `SetEffectsPicture` must not count the steps again: 2.00 s of effects a second before, 1.00 now.
- PERF-GT7-902 (`SHADGT_RACE_PRELOAD_AHEAD`): the preload's shader modules are made by its readers; the lookup lock is held 0.27 to 0.48 s a race instead of 2.1. Loading stays 1 to 2 s longer
  than without the preload (9.8 against 7.5 to 8.7 s, GAME-002 to GAME-006), also with 8 or 4 workers.
- FIX-GT7-898 in use: 217,450 pipelines built in 35 minutes into `SHADGT_DRIVER_CACHE_DIR`; the driver's own part stays at 3 MB.
- DIAG-GT7-903: GT7's script engine (thread ADTsk) crashed on 1.73 too, 2 s into loading Tokyo Expressway (exe 0x293b1cd: a call through the vtable of something that is not the object
  expected). Test builds write `crash.dmp`.
- Pull request 422 (PERF-SGT-498 to 500) raced in the headset: 498 is what 316 and 395 do here already; 499 by turns +0.2 % (+-0.8) at rainy SUGO, +0.2 % (+-1.1) at rainy Suzuka; 500 has nothing
  to do, the CPU culls in the headset (with `SHADGT_GT7_OCCLUSION=gpu` 64.7, with the lane 55.1). Not merged.
- Speed of 964, first 38 to 47 s: rainy SUGO 82.6, dry SUGO 82.3, rainy Suzuka 83.7, rainy Spa 84.3, rainy Tokyo 88.8.

### Replays, a crash while loading, vertex records (2026-12-24, builds 965 to 978)

- FIX-GT7-905, a rare crash while a race loads (7 of 1,837 test starts): when a piece of game memory is imported for the card (`vkAllocateMemory` with a host pointer), Windows reads the first byte of each 4 KB page and writes it back.
  A byte the game writes in between is lost. `renderer/tests/import_hold_test.cpp` shows it on its own: 150,000 to 180,000 bytes lost in 3 s, all at offset 0 of a page. Now the pages of the piece are
  read-only for the import (`video_core/buffer_cache/import_hold.h`): the game's writes wait in the fault handler (6 to 13 a race start, 2.2 ms at most), changes of protection wait too, and what
  Windows itself writes (ReadFile below the runtime's fread, recv) fails and is repeated with the piece to itself. Windows has two errors for that, 998 and 1784. `SHADGT_IMPORT_HOLD=0` is the old way.
  About 0.05 ms more for each import. The first form, a shared mutex, stood still once in the opening screens; the cause was not found. A wait of more than 0.5 s now names both threads in the log.
- FIX-GT7-906 (`SHADGT_VR_REPLAY_60=0`: off): a race in the headset has 90 steps a second and wrote a frame of its replay at each, while the player shows 60. With it the recorder and the ghosts go by the
  race's clock, as at other rates on a monitor (FEAT-GT7-317). Counted in `replay_a.dat` while a race ran: 90.0 before, 60.0 with it. Seen: a replay of three laps is 4:34 long like the race and
  its clock runs at real speed; a ghost goes on by 60 frames in 90 updates with 2 mm between two steps at most (DIAG-GT7-908, `RYGT_TEST_GHOST_LOG=1`); leaving a race sets 60 steps back at once.
  Replays recorded before stay wrong.
- PERF-GT7-907 (on; `SHADGT_VERTEX_RECORDS=0`: off): the vertex buffers of a draw from its record (FEAT-SGT-090), for repeated draws too; a hit now also notes the use of the range for the
  async lanes (888), what was asked of a mirror (880) and pictures held back (720). `=c` compares every hit with the lookup (the buffers, not the notes): 1,800 to 2,700 a
  picture at rainy Spa and SUGO, 0 differed. By turns (build 975): rainy Spa a job 1653 -> 1547 ns, -6.3 % (+-0.9), pictures +2.3 % (+-1.4); rainy SUGO -0.4 % (+-0.8), +0.7 % (+-0.8). Draws whose buffers
  lie in listed memory or are read in place can have no record and are left alone for 120 pictures.
- DIAG-GT7-904: `lodpair` and `lodside` take turns between car detail 3.4 and 2.2 in a race. Car detail alone gave nothing that can be measured (rainy Spa +0.4 % +-1.4, rainy SUGO -3.3 % +-1.3; whole races 86.0 and 77.9).
- Speed of 969: rainy SUGO 83.6, rainy Suzuka 87.9, rainy Spa 85.3.
- PERF-GT7-909 (`SHADGT_VR_KEEP_SETUP`, still off): a job beside the drawing that writes where a target of the kept pass lies ends that pass; `=c` with `SHADGT_MEMO_COUNTS=1` counts and compares.
  0 of some 1,500 states and 3,800 passes a picture differed at rainy Spa and SUGO. DIAG-GT7-910: `copied late` in the `[early]` lines, 0 there.
- FIX-GT7-911, after a review for players without a headset: `SHADGT_VR_EXACT_USES` (854) holds in the headset only, as planned buffers are bound without a note on a monitor; a pipeline whose refused file
  was taken away (863) stays out of the precompile's record, so the next start writes it; 863 looks at NVIDIA's files only; 865 only where pipelines are kept as files.
