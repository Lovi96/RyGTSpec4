# Changelog

Releases before 1.0.7 predate this file; their history lives in the commit
log and the existing documentation.

## Unreleased

* FIX-GT7-343: RyGT's bronze trophy picture no longer covers every third picture of the game, seen now and then until the game was started again. The thread that loads the trophy pictures and the one that shows the game's pictures took descriptor sets from the same Vulkan pool without a lock; when both did so at once they could get the same set, and one of the three frames then showed the cup.
* FIX-SGT-515: a crash when a game closes the on-screen keyboard, seen in GT7 after a name for a race preset or a livery was typed. The keyboard's panel was deleted at once while the present thread could still have it on its list of things to draw. The panel is now kept and only emptied.
* FEAT-GT7-341: any button skips the cameras that show the grid before a Power Pack race. GT7 has this skip itself, but only on F1 in its debug build. Introductions the game marks as long rolling ones still play in full, as the game's own skip leaves them out. `SHADGT_GT7_SKIP_GRID_SHOWCASE=0` turns it off.
* FIX-GT7-338: Sophy drives on every layout of the Power Pack's races. Eight of them are not in the list of her training, so the game's own drivers raced there: Tokyo Expressway Central Clockwise, Grand Valley Highway 1 and South, Daytona Tri-Oval, Willow Springs Big Willow, Sardegna Windmills (both directions) and Lake Louise Long Track. `SHADGT_GT7_SOPHY_ALL_TRACKS=1` is no longer needed for them.
* FIX-GT7-353: Sophy takes the chicane near the end of Tokyo Expressway's South Clockwise without its two sausage kerbs. She sees the track's edges but not a kerb's height, and here the edges include the kerbs: she cut across the first at 145 km/h, which threw the car into the air and into the barrier behind the second. The edges end before the kerbs for her now (`SHADGT_GT7_SOPHY_KERB_MARGIN_RIGHT`, 0.3 m, for the first and `SHADGT_GT7_SOPHY_KERB_MARGIN`, 1.4 m, for the second), and her cars slow down to 80 km/h for the chicane (`SHADGT_GT7_SOPHY_KERB_SPEED`, `0` turns that off).
* FEAT-GTS-537: GT Sport 1.69 has GT7's settings for reflections and shadows. `SHADGT_GTS_CUBE_PIXELS` (64 to 1024 instead of 256): the picture around the cars that their paint and glass mirror. `SHADGT_GTS_SHADOW_MAP_SIZE` (512 to 8192 instead of 1024): the real-time shadows. `SHADGT_GTS_WET_MIRROR_SMOOTH` (4 to 32): the picture a wet road mirrors is drawn with that many samples for each of its 1024x512 pixels, from 16 on at 2048x1024, so the light of far lamps does not come and go (as FEAT-SGT-511); `SHADGT_GTS_WET_MIRROR_STEPS=-1` halves it. `SHADGT_GTS_NO_SPECTATORS=1`: tracks load without their crowds. All off by default.
* FEAT-SGT-514: lower settings in GT7, for weak graphics cards. `SHADGT_WET_REFLECTIONS=0` leaves out the reflections on wet roads, as in GT Sport (GTS-007). `SHADGT_GT7_CUBE_PIXELS` also takes 64 and 128, `SHADGT_GT7_SHADOW_MAP_SIZE` 512, and `SHADGT_GT7_WET_MIRROR_STEPS=-1` halves the picture a wet road mirrors. Larger car reflections (FEAT-SGT-513) also work at render resolutions above 1080p: there the launcher makes the picture that holds them taller, and the check for its height left them at 256.
* FIX-SGT-525: a crash to the desktop when GT7 goes back to its menus after a race, now and then. A game thread that ends can still write to memory the renderer watches, at a point where the renderer had already put away what it keeps for that thread; its handling of the write then failed again and again until the thread's stack was full.
* FIX-SGT-524: kerbs under the right wheels rumble on the right side of a USB DualSense, in GT Sport and GT7. Such a kerb was felt on the right for a moment and then on the left: the game also sends its own rumble, which RyGT gave to the controller's motors. A DualSense switches the HD rumble off while its motors run, and its heavy motor is on the left. While driving with HD rumble, the game's rumble is now played as part of it, on the side where the road is rough, or on both sides on an even road; HD rumble's Overall setting scales it too. In menus, over Bluetooth, on other controllers and with Overall at 0 the motors play it as before.
* FIX-SGT-512: the light of far lamps on GT7's wet roads is made of all of the reflection. The game makes smaller and smaller copies of the picture a wet road mirrors, for its soft glow; the first copy took one pixel of each four instead of their average, because Vulkan chooses the filter for enlarging where the shader names level 0. `SHADGT_LEVEL0_SHRINKS=0` is as before.
* FIX-GT7-337: cars further away than 30 m are no longer black in the shade on some tracks (seen at Autopolis on 1.73). Beyond 30 m GT7 lights a car from the track's baked light probes, which it draws once while the track loads. The race first reads them a few seconds later; by then the renderer had dropped them (unused for 120 frames, and not in use for 60 before that), and made them again from guest memory, which holds zeros. Such arrays (square colour pictures of more than 64 layers, 94 MB at Autopolis) now stay in video memory, within the 512 MB for kept pictures, until something else writes their memory. `SHADGT_KEPT_LIGHT_PROBES=0` turns it off.
* FEAT-SGT-513: `SHADGT_GT7_CUBE_PIXELS=512` or `1024`, the launcher's Car reflections on GT7's Graphics page: the picture around the cars that their paint and glass mirror, and the wet road in a rear-view mirror, has sides of that many pixels instead of 256, in PS4 Pro mode. 1024 is expensive: some 1 to 2 ms a picture on an RTX 4070 Laptop. GT7 has these sizes itself but asks for 256 in a race; flyingkangooroo found the place for the headset (GFX-GT7-797).
* FEAT-GT7-349: GT7 shows the units of measurement the player chooses, whatever its language is (launcher: Display page, "Units"; `SHADGT_GT7_UNITS`): km/h or mph, kg or lbs, PS, HP or kW, kgfm, Nm or ft-lb, fuel economy, temperature and car dimensions. The game had them follow its language only. Units left at "Set by game language" stay as they were. Works on 1.71 and 1.73.
* FEAT-SGT-511: `SHADGT_GT7_WET_MIRROR_SMOOTH`, the launcher's Wet road reflections on GT7's Graphics page: the lights of far lamps on a wet road no longer come and go as the car moves. The picture such a road mirrors has 512x256 pixels, and a lamp smaller than one of them was in it or not. With `4` or `8` it is drawn with that many samples a pixel, and its smaller copies, for the soft glow, are made with a wider filter. From `16` on it is larger too, for sharper reflections: `16` and `32` are 1024x512 with 4 and 8 samples, `64` is 2048x1024 with 4. Off by default.
* FEAT-GT7-340: Gran Turismo 4's menu music in GT7's menus, from your own PS2 copy of GT4 (launcher: Game page, "GT4 music folder"; `SHADGT_GT7_GT4_MUSIC_DIR`). The world map, home, GT Auto, licence centre, missions, café, scapes, dealers and the course lists each play the tunes of their counterparts in GT4. GT4 keeps these as notes and samples for the PS2's sound chip; RyGT plays them itself. With your own files of the official soundtrack's first disc ("GT4 soundtrack CD"; `SHADGT_GT7_GT4_CD_DIR`), the nine menu tunes on it are its recordings. The tunes loop where they do in GT4 (the CD's too, whose fade-out is undone; tracks 10, 11 and 16 end too early and need the PS2 folder for their last seconds), and GT7's song label names them, with (PS2) or (CD) behind the name. The first start converts them in the background (some minutes, 200 MB in user\gt4_music), with a count at the bottom right as for shaders; until a tune is ready GT7's own songs play. The songs are swapped one by one, so those of the menus that GT7 also uses in replays are GT4's there too. RyGT holds no music of either game. GT4's music is as loud as GT7's own in the same menu, and the Showcase lists each of GT4's songs once, with its own length and genre.
* FEAT-GT7-342: Gran Turismo 4's race music in GT7's races, with the same setting as its menu music (FEAT-GT7-340). The recordings in your copy's `bgm\us` take the places of the 61 songs of GT7's race playlists, each with its own length, title and artist; the few songs both games have stay themselves. GT7 also draws on these songs in replays and Music Rally.
* FIX-SGT-509: compute shaders whose groups have fewer than 64 threads get the barriers between writing and reading their shared memory that groups of 64 had already, where the graphics card needs them (NVIDIA, RX 7000 and 9000). On the console such a group runs in one go and needs none. One shader of GT7 that makes lists is concerned; its stored translation is made again once.
* FIX-GT7-340: RyGT checks Sophy's commands before a car gets them. One car with an invalid value in its data can make the steering and pedals of every car she drives invalid. Such a car now goes back to the game's own driver until she has a valid command again, and one line a race in stderr.log names the values.
* FIX-GT7-339: Sophy waits for the start. RyGT gave her the cars as soon as a race was loaded, so in the Power Pack's races she revved the engines and turned the wheels while the cameras still showed the grid. She now takes over with the countdown, as on the PS5. She also leaves cars in the pits alone: parked there in practice and qualifying, they revved and turned their wheels until they were sent out.
* FIX-GT7-350: Sophy drives in the fast forward of practice and qualifying. The game makes eight race steps a picture there, but she still decided ten times a real second, so her cars hit the walls within a second and shuffled. She now decides every six race steps, as at normal speed, several times a picture if need be, and fast forward keeps its eight times the speed when the frame rate drops.
* FEAT-GT7-333: Sophy stays off the tracks GT7 never offers with her (launcher: Game page, "Sophy only on official layouts", on by default). Of the 46 layouts she was trained on, ten are in neither the game's Sophy races nor the Power Pack: High Speed Ring, Deep Forest, Trial Mountain, both Dragon Trail layouts, Eiger and Nürburgring Endurance reversed, Tokyo Expressway East Counterclockwise, Fuji's Short Course and Autopolis' Shortcut Course. On High Speed Ring reversed her cars weave and spin. The game's own drivers race there now. `SHADGT_GT7_SOPHY_OFFICIAL_TRACKS=0` lets Sophy drive on them as before, and `SHADGT_GT7_SOPHY_ALL_TRACKS=1` still means every track.
* FIX-SGT-506: the compute shaders kept from earlier sessions are built at the start again (PERF-GT7-037) with bindless on, the default in both games. None of them was, so after an update of the graphics driver each was built when the game first asked for it, the game waiting. `SHADGT_WARM_COMPUTE=0` builds none ahead.
* PERF-SGT-507: outside of races, a compute shader seen for the first time no longer holds back the shaders of all draws behind it. The renderer still waits for it, but others are compiled meanwhile; before, none of them was started until it was done. Only with shaders the PC has not compiled yet. `SHADGT_COMPUTE_WAIT_UNLOCKED=0` turns it off.
* PERF-SGT-505: on a first start, the shaders of the opening and the menus compile with all the workers meant for them. Only a race holds the builds to two at a time, for its frame rate; until now slow frames anywhere did. A cold GT7 start shows some 26 pictures a second in its opening, passed for a race, and had several hundred pipelines of the first menu wait behind two workers. On a Ryzen 7 7745HX the driver compiles 11.5 of GT7's pixel shaders a second that way, 29 with a menu's workers and 42 with every core. For both games; races are as before, and so is a game whose shaders are stored already. `SHADGT_RACE_ONLY_NARROW=0` turns it off.
* FIX-GT7-352: Sophy starts properly from the back of the grid on Watkins Glen's short course. RyGT gave her a lap 37 m too short on tracks whose centre line has no distance at its end. The cars that start behind the missing part braked and turned into the wall there.
* PERF-SGT-503: the jobs of GT7's culling are recorded from the one before with bindless too, the default on a monitor (PERF-GT7-835 did so only without it). In a wet race with some 600 compute jobs a picture on an RTX 4070 Laptop, 0.7 ms a picture (+/- 0.3), by turns within the race. `SHADGT_REPEAT_JOBS=0` turns it off, `check` records each in full too and compares.
* PERF-SGT-502: on a monitor the copies of game memory in video memory are kept as before FIX-GT7-831 and PERF-GT7-880, which are for the headset: with the two a dry race on an RTX 4070 Laptop ran at 115 fps instead of 128. `SHADGT_MIRROR_CARD_WRITES` and `SHADGT_MIRROR_NARROW` set them by hand.
* PERF-SGT-501: in offline races above 60 fps (FEAT-GT7-317) GT7 hands its next picture over while the graphics card still draws the last one, so the card is no longer left without work at the start of each. What a finished picture frees still waits for the card, so no more of the game's memory is in use. The pictures keep an even pace: two on their way at once would travel as a pair, 6 and 13 ms apart in turns. Together with PERF-SGT-500, races on an RTX 4070 Laptop at 1080p ran at 124 fps on average where they had 113, measured by turns within the same races. Made after flyingkangooroo's PERF-GT7-316 and 395 for the headset, which keeps its own. `SHADGT_RACE_AHEAD=0` turns it off; `2` takes turns of 128 pictures and logs both times.
* PERF-SGT-499: GT7's particles run on the card's compute queue (PERF-GT7-329) with every shadow resolution. Their job reads the sun's shadow maps, one of which keeps its size when the launcher's Shadow resolution is raised, and then the job stayed behind the drawing.
* PERF-SGT-500: in those races GT7's depth grid has a lane of its own on the card's compute queue (NVIDIA, as PERF-GT7-329). The game cannot finish a picture before the grid's answer, which stood behind all of the last picture. The memory the grid writes to is checked to the byte and no longer by blocks of 256 KB, where mere neighbours held it up: 129 fps instead of 122 on average, again by turns. The signals of each of the game's compute queues are told in its order now, whether they come from the compute queue or the graphics; one told too early let GT7 reuse memory that was still to be written to (a crash in its "PCL Event" thread in a test build). `SHADGT_GRID_LANE=0` leaves the grid to `SHADGT_ASYNC_COMPUTE`; `2` also checks the order of its signals.
* FIX-SGT-504: RivaTuner Statistics Server's overlay can show in GT7 and GT Sport. The renderer keeps overlay layers of Vulkan out since they have hung the game on exit, and let only Steam's in; now RivaTuner's too. `DISABLE_RTSS_LAYER=1` keeps it out, which DLSS sets by itself, both the older plugin and NVIDIA's Streamline, since that layer has once crashed the game's start with DLSS on, and a `VK_LOADER_LAYERS_ALLOW` of your own still replaces the list.
* FEAT-GTS-536: GT Sport's offline races can run above 60 fps at their normal speed (experimental): the launcher's Graphics page has a Race frame rate for GT Sport too, with 60 (the game's own, still the default), 90, 120, 144 and 240 (`SHADGT_RACE_RATE`). As in GT7 (FEAT-GT7-317) every picture shows a race step of its own that is as long as the pictures are, so nothing is blended and no delay is added. GT Sport's physics have the length of a step as a constant in some sixty places; those get the real one, and what counts in steps goes by the race's clock. The computer's drivers and the race's rules keep to 60 a second. Menus, replays and online races stay at 60, and a PC that is too slow for it goes on with the game's own 60. RecompLauncher has the same choice. GT7 and GT Sport share how the pictures come about (`race_rate_frames.inl`); GT7's own changes are the same as before.
* FIX-GT7-852 (PR 421): on 16:10 screens, GT7 keeps the paused race at full height behind Settings. The scrolling help text in Controller Settings stays intact, and strips of the track no longer show through the results or the Try Again panel. Drift Trial flags and scores no longer split across the HUD.
* FIX-GT7-331: with GT7's Race frame rate above 60 (FEAT-GT7-317), the track cameras of the countdown, a pit stop and after the finish no longer drop to 9 fps, and the pit stop's buttons are there again. Those cameras show 30 pictures a second, and the game then waits for more refreshes with each than the race's clock gave it, until that clock's limit of 100 ms ran out. While such a camera is shown the game now has its own 60 refreshes a second, and the wanted rate again after it. With replays at 60 fps (`SHADGT_NEO_EXTRAS=replays60`) these cameras were not affected.
* PERF-SGT-497: the compiler's profile of the renderer (`pgo/renderer.profdata`) is recorded anew from GT7 1.73 and GT Sport on the code of the release of 2026-12-24. At least 36 functions in the busiest files had changed since the last recording and were built without one; now all of theirs fit again.
* FEAT-RT-174: the sounds GT7 plays through the controller's speaker come out of a USB DualSense's speaker. The PS4 game opens a sound port of its own for them (`sceAudioOutOpen` type 4, its mixer's `PadSpeaker` output), which the runtime played on the default sound device. Without a DualSense on USB they stay in the main output, and they move over when one is plugged in. A DualSense sends its sound to its headphone jack until it is told otherwise, so RyGT switches its speaker on (and back to the jack while headphones are plugged into it). `RYGT_PAD_SPEAKER` sets their volume in percent (0 to 400, default 100; 0 keeps them in the main output).
* PERF-GT7-329: GT7 uses the card's compute queues by default on NVIDIA (1.71 and 1.73, on a monitor, with bindless). Its depth grid (`SHADGT_ASYNC_COMPUTE`, PERF-SGT-496) and the work it waits for several times a frame, its culling and the rain's simulation (`SHADGT_VR_PARTICLE_QUEUE`, PERF-GT7-321) run beside the drawing instead of between the draws. On an RTX 4070 Laptop at 1080p the Tokyo cockpit replay in the rain, paused in its heaviest tunnel, reaches 60 fps with both (16.75 ms a frame on 1.71, 16.69 on 1.73). `0` turns either off. On other cards they stay off until somebody has tried them there: `1` turns them on.
* FEAT-GT7-326: RyGT's online sign-in also works on GT7 1.73. The hooks for the game's network log, sign-in and server record, and the skipped retry waits of PERF-GT7-261, only knew 1.71's addresses, so on 1.73 nothing was installed (`GT7 game log: logger not found`). The addresses are now a table per update, chosen by the code at two of them; other builds are left alone.
* FIX-GT7-863, PERF-GT7-865: stored shaders that NVIDIA's driver no longer takes (its own cache on the disk was emptied) are written anew instead of being compiled at every start, and GT7 no longer fills that cache (`SHADGT_DRIVER_SHADER_CACHE=1`: as before). After this update the splash screen goes through all stored shaders once, in both games; good ones are only read.
* FIX-GT7-905: a rare crash while a race loads (7 of 1,837 test starts): handing a piece of the game's memory to the graphics card could undo a byte the game wrote at that moment. Such writes wait now (`SHADGT_IMPORT_HOLD=0`: as before).
* FIX-GT7-830: reflections in GT7 1.73 have the right lamp light. The light filters of its reflection probes compare a value with an unsigned constant, which the shader translation took as a negative number, so each plain lamp was multiplied by some other lamp's pattern (at night, in tunnels, under track lamps). Stored shaders with such a constant are translated again once.
* FIX-GT7-320: a ticket that can only give a Brand Central invitation no longer crashes GT7 (integer division by zero) while you already hold a valid invitation. The game found nothing to give in that case; it now draws from the invitations you do not hold yet. If you hold them all, the ticket falls through to the game's own last prize. Tickets with other prizes too can now also give an invitation while one is held. 1.71 and 1.73; the code is patched only where its bytes match.
* PERF-GT7-321: what the headset's work made cheaper for GT7 also works on a monitor, in races and replays: the short waits between the game's queues (PERF-GT7-401, 408, 411), no barrier between passes that only draw into the same pictures (NVIDIA, PERF-GT7-734), the stars nobody can see are not drawn (PERF-GT7-332: some 280 draws a frame at any hour, by day too), and the recorder no longer waits for the command thread at a frame's end when no upscaler or frame generation is on (PERF-GT7-388). `SHADGT_VR_PARTICLE_QUEUE=1` also sends the work the game waits for several times a frame, its culling and the rain's simulation to the card's compute queue there (PERF-GT7-318, 398, 399, 723, 756); the default on NVIDIA (PERF-GT7-329), `2` takes turns of 16 frames and logs both times.
* PERF-SGT-496: `SHADGT_ASYNC_COMPUTE=1` (the default on NVIDIA, PERF-GT7-329) runs the jobs of GT7's depth grid on the card's compute queue, beside the drawing instead of between the draws. On an RTX 4070 Laptop at 1080p the paused Tokyo cockpit replay in the rain took 17.47 ms a frame instead of 17.92. `2` takes turns of 16 frames and logs both times. `SHADGT_VR_PARTICLE_QUEUE` does the same for other jobs (particles, culling, rain); both may be on.
* FEAT-GT7-317: GT7's offline races (updates 1.71 and 1.73) can run above 60 fps at their normal speed (experimental): the launcher's Race frame rate also offers 90, 120, 144 and 240 (`SHADGT_RACE_RATE`, 30 to 240 pictures a second at most; 60 is the game's own). GT7 takes one race step of a fixed 1/59.94 s per vblank, so 60 Hz was the most it could show and a faster vblank only sped the race up (120 Hz doubled it). Now each picture has a race step of its own, as long as the pictures are, so the physics really run in finer steps: GT7 gets the vblank of a screen with a variable refresh rate, which comes when the renderer can begin the next picture and no sooner than the chosen rate allows. A PC that reaches the rate shows equal steps in every picture, and one that does not still moves the race evenly at its normal speed. Two parts of GT7's physics only suit its own step. One is how the driveline twists between engine and wheels: with more than 60 steps a second the driven wheels swung against the road, which was heard as a judder of the engine, the computer's cars shifted up and down all the time, and at full throttle the revs swung into the limiter. That is now worked out as with the game's own step. The other is what a car touches: GT7 works with a single point where two cars meet, and with its own step they are some way in each other by then, so that it is near the middle of the door and the hit pushes the car aside. With shorter steps it was where they touched first, which turned the car, and what was in each other was thrown apart. Contacts are now looked for and solved once per 1/60 s, and only the motion has every step, so hits end as they do at 60. After a hard hit with a wall ahead the game also turns the player's car away from it, by some more with each step for a quarter of a second, which spun it at more than 60; that now goes by the length of the step. Counters that took a step for 1/60 s now go by the race's clock, among them the path behind each car that gives others its slipstream: with 240 steps it was a quarter as long. The race's clock keeps ticks of 1/60 s, which rules and replays count; whatever moves by it also gets the time since the last tick, and a replay gets a frame for each tick with the cars as they were then, also where the tick falls between two pictures. Lap times have a counter of their own, which left out what a step has over whole 1/3000 s: up to four hundredths of the time at 240, by which laps were too short. Now it counts all of it, and where in a step a car crosses the line is worked out from the step's length. A ghost moves on with every picture, also between two frames of its replay; it had stood still and skipped, and fell behind until the next frame that says where it was. The warning about the wrong way, how long a car is off the course or stuck until it is put back, how long light damage and a timed nitro last, drift trials and a count in races with Sophy take as long as at 60. The race's referee goes back over its last steps to judge flags, overtaking and hits, and gets one per 1/60 s. How far the throttle, the brake and the handbrake go in a step is a table that GT7 makes when it sets a race up, with its own step: at 240 the brake was all the way down in 25 ms instead of 100. The table is now made anew for each length of a step. Traction control goes by how fast a car's slide changes from one step to the next, and at more than 120 steps a second it took the throttle for a spin with every push a car gets along a wall; that is now spread over 1/60 s. Spray, smoke, sparks and the smoothing of the pedals take as long as at 60. The way and most of the places in the game are flyingkangooroo's, who made this for the 90 Hz of a headset (PR 405). `30` is for graphics cards that do not reach 60: each picture has two of the game's own steps, and one that is shown longer has as many as that takes, so the race moves evenly at its normal speed down to 15 pictures a second. Behind the pause menu the game has its own 60 updates a second, so what is held there repeats as fast as ever. A PC whose updates are too slow for more than 60 pictures a second goes on with the game's own 60. Menus, replays and online races stay at 60. Hooks go in only where all of the bytes of one of the two updates match.
* PERF-GT7-318: GT7 uses everything of the renderer's new draw path by default. Shaders find textures and buffers through one big table instead of having them bound for every draw (bindless), the PS4's multiply-add instructions run as one operation (NVIDIA only), and draws that come again every frame are recognised instead of being worked out anew. On an RTX 4070 Laptop at 1080p the Tokyo cockpit replay in the rain keeps 60 fps while playing; paused in its heaviest tunnel it reaches 55 to 56 fps. The first start translates the shaders again, into a store of their own, so expect stutter until they are there. A GPU that lacks what bindless needs keeps the old path. `SHADGT_BINDLESS=0`, `SHADGT_JOINED_MAD=0` and `SHADGT_SEEN_SELECT=0` turn the parts off.
* PERF-GTS-534: GT Sport recognises the draws that come again every frame and no longer looks up their pipeline settings anew (about 85% of them in motion, 96% in a paused scene). In a wet Tokyo replay a frame takes 17.1 ms instead of 17.8 on average, and 19.1 instead of 21.3 where it is heaviest. `SHADGT_SEEN_SELECT=0` turns it off. It needs the bindless mode (PERF-GTS-533).
* PERF-GTS-535: textures loaded while very many others were still held (a replay or a track right after another one) no longer have to be looked up again for every draw that uses them until they are dropped.
* PERF-GTS-533: GT Sport uses the renderer's bindless mode by default and no longer prepares its draws on the game's job threads. Shaders find textures and buffers through one big table instead of having them bound for every draw. The first start translates the shaders again, into a store of their own. A GPU that lacks what this needs keeps descriptor sets and prepared draws, as does `SHADGT_BINDLESS=0`.
* FEAT-GT7-316: GT7 1.73 fills screens that are not 16:9, as 1.71 does. The renderer's frame layout, race signal (GAME-002), mirror size and Rewards page only knew 1.71's addresses, so on 1.73 an ultrawide Screen shape gave a wide scene with no 3D picture in it. The addresses are now a table per update; the update is told by the race code's entry, and every site's bytes are still checked before anything is changed. The wide menus also know 1.73's new title art (measured on a 1440-row display; on others they start after the existing 5400-frame wait).
* FIX-RT-171: leaving a web page the game opened no longer closes the game. `sceWebBrowserDialogTerminate` threw an exception once a page had been opened (seen in GT7); it now ends the dialog, and calls in the wrong order get the PS4's error codes. `libSceMsgDialog.native` had the same exceptions and answers the same way.
* FIX-GT7-296: DualSense HD rumble, adaptive triggers and in-race DLSS frame generation work on GT7 v1.73 too. They all hang off a hook on GT7's `SimulatorInterface::update` (renderer FEAT-GTS-436, FIX-GT7-197), which was found only at v1.71's addresses; v1.73 moved the function (exe RVA 0x1b2bd00) and its virtual slot (0x57ebb60), so the hook never installed and only the game's own motor rumble was left. The hook now tries each version's addresses, each checked as before (slot points at the function, packet magic store at +0x43). Confirmed in game on v1.73; v1.71 is unchanged.
* FEAT-SGT-475: DLSS frame generation on RTX 20/30 (experimental): a player-placed `dlss\MFGUnlocker.dll` ([MFG-Unlocker](https://github.com/dashdogy/MFG-Unlocker) 1.7.3, third-party, not shipped or downloaded by RyGT) is loaded before Streamline, only if its size and SHA-256 match the pinned 1.7.3 build. Otherwise it is skipped with a log line. It is never loaded under Wine. With Hybrid HDR on, Streamline isn't used and the hybrid DLSS-G path still needs an RTX 40, so RTX 20/30 get no frame generation there. Without the file nothing changes.
* FEAT-RT-169: the launcher's DLSS frame generation label (GT Sport and GT7) says RTX 20/30 work with MFG-Unlocker 1.7.3 placed in the dlss folder. The launcher doesn't download it.
* FEAT-GT7-301: `SHADGT_DEBUG_SETTINGS=1` shows GT7 1.73's Settings > Debug tab (add tickets, cars and the like), which 1.71 players had through the offline patch's former "Debug Settings" group. The Adhoc bindings `IsDebugSettingEnable` (eboot 0x252ca0) and `IsDebugSettingAvailable` (0x267d40) return true, each patched only where its bytes match up to the call. With the retail build (FIX-GT7-300) the in-race debug menus stay hidden. Off by default.
* FIX-GT7-300: GT7 1.73 is a retail build again (GTS-012). The 1.73 eboot ships the product setting `VersionBuild` as `"debug"` (1.71 ships `"release"`), and GTS-012 only matched 1.71's code, so on 1.73 the game showed its developer UI: the in-race "Detailed Settings (Debug Only)" car settings entry, the sky debug menu (生成天球デバッグ) in the race menu, floating reward notifications such as `CCRaceReward ... acquired.` in the menus, and Japanese placeholder step text with a "DEBUG" stamp in the Café menu books. On 1.73 the value itself becomes `"release"` (eboot 0x5cfc750, checked byte for byte first; the lookup is inlined in five places there). 1.71 is unchanged; `SHADGT_DEBUG_BUILD=1` still keeps "debug".
* FEAT-GT7-322: GT7 can load its tracks without spectators (the launcher's Graphics page, `SHADGT_GT7_NO_SPECTATORS=1`; off by default). It uses the game's own way of loading a course with no crowd, so nothing of it is loaded, animated or drawn. Works on 1.71 and 1.73.
* FEAT-GT7-311: GT7 1.73 starts straight to the menus. The opening-movie option (eboot 0x2da5630) always reads off, which skips the PlayStation Studios clip and the opening movie, and a new save's first-start Music Rally flag (eboot 0x2db9cac) reads as done, so a new save goes from the display settings and start menu to the World Map. Each check is patched only where its bytes match. `SHADGT_GT7_SKIP_INTRO=0` turns it off.
* PERF-SGT-432: the shader preparation before the precompile counter no longer reads every stored shader record when the `<serial>-programs` folder holds no programs (`.bin`). With nothing to translate, PB-1 read all of GT7's 208,786 records (3 GB) for nothing: about 2 minutes of "Compiling shaders - preparing" from a cold disk. The log now says `PERF-SGT-432: no programs in ...: PB-1 skipped`.
* FEAT-RT-154: the launcher's Game page sets the player's name (`General.player_names`, the user service's user name) and country (player 1's `np_country` in `user/users.json`, which the NP libraries give the game while signed in online). Offline, GT7 fell back to `UN` (a globe) for the player's country; a `SHADGT_PATCH` entry from the launcher makes that fallback write the chosen country (eboot 0x3946750), so its races, results and helmet show the flag. RyGTServer's GT7 sign-in takes a two-letter country from GT7's `user_info` when it holds one, and logs the keys it got; GT Sport's rankings still show `us`.
* FEAT-GT7-259: GT7's driving cameras are set in the camera menu (F4) as GT Sport's are: the cockpit, chase, bumper and bonnet views each take a field of view of 30 to 100 degrees (or the game's own) and a height and distance in metres, for every car, saved in `user/camera_presets.json` apart from GT Sport's presets. The menu follows the view chosen in the game; the replays' passenger view and the TV cameras stay as they are. No per-car presets and no chase-camera orbit yet. See `docs/user/CAMERA_MANAGER.md`.
* FEAT-GT7-258: GT7's race view has an adjustable field of view, set while playing in the camera menu (F4; renderer FEAT-SGT-316): 50 to 150 % of the game's own view, for every race camera and replays, saved in `user/camera_presets.json`. `RYGT_GT7_FOV=0` keeps the game's view. See `docs/user/CAMERA_MANAGER.md`.
* FIX-GT7-314: the camera menu (F4) works on GT7 1.73. Its Driving Cameras and All Race Cameras tabs only knew 1.71's addresses and said they were unavailable.
* FIX-GT7-327: GT7 1.73's race view has the right proportions on screens that are not 16:9, as 1.71's does. On a 16:10 screen it keeps the 16:9 width and shows more above and below (FEAT-GT7-202). The runtime only knew 1.71's three places with the game's 16:9 aspect, so on 1.73 the race cameras and replays were drawn for 16:9 and stretched in height to fill the screen (`GT7 ultrawide: aspect 1.600 at 0 of 3 places` in the log). Each update now has its own three places, checked by their bytes before anything is changed; 1.71's are the same as before.
* FIX-GT7-328: the rear-view mirror of GT7 1.73's bumper and bonnet views has its 16:9 shape on a 16:10 screen again. Since FIX-GT7-278 the menus and the track have one layout there, and the mirror was only set when the layout changed (FIX-SGT-242), so 1920x1200 showed it 142 lines high instead of 128, stretched by 11%. It is now set when a race's code runs, also with DLAA on taller screens. 1.71 is left as it is. `RYGT_GT7_MIRROR_16_9=0` keeps the game's mirror.
* FIX-GT7-324: GT7 1.73's picture clears work again. The game clears many of its pictures with a small library shader, which the renderer knew by its 1.71 hash only, so on 1.73 a picture kept what an earlier pass had left in it: tyre spray built up in a paused replay, and red and green car rims flashed over the screen in the rain. Only the half of the hash that both versions share is compared now. `SHADGT_NATIVE_GT7_FILLS=0` ignores these clears, as before.
* FEAT-RT-057: `ryty-input.ini` accepts `Handbrake` from joystick sources only in RyGT: `JOYAXIS:<n>[:INVERT][@<devicename>]` is analog, while `JOYBUTTON` and `JOYHAT` are digital. The strongest active binding reports the Fanatec handbrake value (released `0xff`, fully pulled `0x00`); clutch stays separate. GT7 reads clutch and handbrake from bytes 7 and 10; GT Sport keeps the original order (handbrake byte 7, clutch byte 10). `KEY`, `MOUSE` and `WHEEL` handbrake bindings are not supported yet and are logged when ignored. Config only; the launcher has no handbrake row.
* FEAT-RT-057: `ryty-input.ini` accepts `Gear1` through `Gear7` and `GearR` from `JOYBUTTON` (or `JOYHAT`) with `@<devicename>`; the pressed gears are reported in the Fanatec H-shifter gear byte, and neutral when none is held (checked in GT7 with a TH8 shifter; GT Sport not separately confirmed).
* Merged upstream Ryty 2.0.0-2.2.0 (aarvsn/Ryty `7c01144`): the relinker CLI gains batch mode, `--config`, `--verify`, `--dry-run`, `--version` and the Apple/iOS targets; JIS 106-key `sceKeyboardGetKey2Char`. RyGT keeps its own HTTP bridge, JPEG encoder (4:2:2 for GT7 gallery export), PE flags without ASLR and the console subsystem as the Windows default.
* FEAT-GTS-280: DualSense HD rumble and adaptive triggers that follow the car (renderer shadGT FEAT-GTS-436), tuned in the launcher's new Controls > HD rumble & adaptive triggers window: a slider per effect (engine, road and kerbs, wheel slip, gear changes, rev limiter, impacts; trigger strength, brake and accelerator resistance, how much it follows the car, ABS and wheelspin vibration), 0-200% with 0 turning it off, applied while playing, each with a Test button that plays it on the controller through `tools\ryty-feel-test.exe`. HD rumble needs the DualSense connected by USB cable.
* FEAT-GTS-263: CI packages no longer use the October 25 runtime archive. The converter and the wheel probe are built from this source with the pinned runtime compiler, `adcpatch` from its pinned upstream sources and this repository's patches (its output is byte-identical to the archive's), and AMD's FidelityFX runtime is downloaded from FidelityFX SDK v1.1.4 (byte-identical); the launcher background, default config and notes come from this repository. The unused `dlss/RyGT_dlss.dll` is no longer packaged.
* FEAT-GTS-261: The 27 placeholder libraries GT Sport loads but RyGTS does not implement (NP and PSN dialogs, USB, VR, camera, trophies, FreeType helpers, `libSceGnmDriver`, ...) are built from source (`core/libs/placeholders`) instead of being copied from the October 25 archive. Their export lists were recovered from the archive's binaries; each function still reports `[stub] <library> <NID>` and returns 0. `libSceSsl2.prx` is built as a copy of `libSceSsl.prx`, the same API under the PS4's second module name.
* FIX-GTS-262: CI packages build `libSceAjm`, `libSceNgs2`, `libSceAudio3d`, `libSceZlib`, `libSceDiscMap`, `libSceScreenShot` and `libSceNpAuth` from the renderer repository, as ryGT7's CI does, instead of taking them from the October 25 archive. Packages built since FEAT-GTS-260 had shipped this source's much smaller `libSceAudio3d` and `libSceNpAuth` in place of the renderer's implementations; the renderer's are packaged again.
* FEAT-GTS-260: CI packages now build the runtime libraries (`libs/*.prx`) from the same revision as the launcher and renderer, with a pinned MSYS2 UCRT64 GCC 16.2.0 (`ci/runtime-toolchain.json`), instead of taking them from the October 25 archive. Only libraries this source does not build stay from the archive, and packaging fails if any packaged module imports a function another one does not export.
* FEAT-GTS-259: The game reads `/app0` straight from the game and update folders (`game=` and `update=` in `RyGT.ini`) instead of from links in `RyGTS\app0`, which Explorer counted as a second copy of the game. `RyGTS\app0` now only holds the converted `sce_module`; the update's files win over the base game's, folder by folder and file by file. The game can no longer change, delete or rename the player's game files (EROFS, as on a PS4). The RyGTS folder no longer has to be on the game's drive, and Developer Mode is never needed.
* Enable shader precompilation and persistent pipeline caching in packaged defaults, including the 16 GB preset inherited from the runtime bundle.

### Renderer streaming and CPU recording
* Prevent duplicate full-texture uploads within one drain when CPU streaming writes arrive during a snapshot; retain the write for the next image use.
* Avoid eager uploads when discarding large texture backing, reuse upload resources, and retain GPU-owned texture data.
* Update renderer preparation, shader-store loading and descriptor host updates, with deterministic GPU and queue regression coverage. Remaining frame-time spikes are still under investigation.
## 2.2.0

### Version

* Every component now reports `2.2.0`: the CLI (`--version`), the Qt6 GUI,
  the RytyNet bridge (`RYTNET_VERSION`, `User-Agent`), the Metal bridge
  capability value and the Apple `LC_SOURCE_VERSION` payload (`2.2.0.0`).

## 2.1.0

This release focuses on Intel CPU support: the AMD-only instruction lowering
behind `--to-intel` is now verified end to end and the CLI guides Intel users
towards it.

### Verified Intel lowering

* **Residual verification**: after `--to-intel` conversion the ported image is
  re-scanned and any AMD-only instruction that survived lowering fails the port
  with its name and file offset (exit code 2) instead of producing a binary
  that traps on an Intel host. The scan runs on the finished Linux ELF, after
  the writer has placed the out-of-line stubs.
* **Conversion scanner API**: `Codegen::IAmd64OnlyConverter` gained
  `ScanResidual`, which lists every AMD-only instruction the converter
  recognizes in a set of code segments. `Convert` plus `ScanResidual` is the
  contract the CLI relies on: a converted image leaves no site behind.
* **Intel host guidance**: the CLI detects the host CPU vendor with CPUID
  (`Cli::HostCpuVendor` / `Cli::HostIsIntel`). On an Intel host without
  `--to-intel` it prints a warning and records one in the porting report.
* **Scheme and report**: the porting scheme and the `ryty-port-report/2` and
  `ryty-batch-report/1` reports carry the new `toIntel` field, and the
  one-line scheme description appends `Intel lowering (--to-intel)`.
* **Verbose confirmation**: `--to-intel --verbose` prints
  `Intel verification: no AMD-only instructions remain in the ported image`
  once the finished image passes the residual scan.

### Version

* Every component now reports `2.1.0`: the CLI (`--version`), the Qt6 GUI, the
  RytyNet bridge (`RYTNET_VERSION`, `User-Agent`), the Metal bridge capability
  value and the Apple `LC_SOURCE_VERSION` payload (`2.1.0.0`).

## 2.0.0

### Expanded macOS support

* **Universal binaries**: `--universal` (macOS) wraps the ported game in a
  fat (`0xCAFEBABE`) Mach-O with two slices: a native arm64 launcher and the
  x86_64 guest slice. On Apple Silicon the launcher re-execs the x86_64 slice
  through Rosetta 2 (`/usr/bin/arch -x86_64`, the same posix_spawn binary
  preference `arch(1)` uses) using only raw BSD syscalls - the arm64 slice
  links against nothing. When Rosetta is missing it prints a diagnostic that
  names the `softwareupdate --install-rosetta` command and exits 1.
* **Entitlements**: `--entitlements <file.plist>` embeds the plist as a
  `CSSLOT_ENTITLEMENTS` SuperBlob entry (slot type 5) and reserves special
  slot -5 with its SHA-256 digest, matching the layout `codesign -s -`
  produces.
* **Entitlements presets**: `--entitlements-template <preset>` embeds a
  built-in plist for the common porting cases - `macos-app-sandbox` (App
  Sandbox plus user-selected file and network grants), `macos-jit`
  (hardened-runtime JIT exceptions), `ios-device` (distribution style,
  `get-task-allow=false` plus the increased-memory-limit kernel entitlement)
  and `ios-debug` (development style, `get-task-allow=true`). An unknown name
  fails with the list of valid presets; the flag cannot be combined with
  `--entitlements`.
* **Hardened runtime**: `--hardened-runtime` sets the `CS_RUNTIME` flag
  (`0x10000`) in the CodeDirectory.
* **Configurable deployment target**: `--macos-min <major.minor[.patch]>`
  encodes the LC_BUILD_VERSION `MinOS` (default stays 11.0); the SDK field
  never drops below the minimum.
* **Custom identifier**: `--identifier <id>` sets the CodeDirectory
  identifier (default `ryty.bundle`).
* **.app bundles**: `--bundle` (macOS/iOS) writes `Name.app` with
  `Contents/MacOS/<Name>`, a generated `Info.plist` (CFBundleExecutable,
  CFBundleIdentifier, LSMinimumSystemVersion, NSHighResolutionCapable, ...),
  `PkgInfo` and the guest `libs/` inside the bundle so the default
  `@executable_path/libs` rpath works unmodified.
* **Signature-aware verification**: `--verify` now parses the embedded
  ad-hoc SuperBlob of Apple outputs and recomputes every 4096-byte page hash
  plus the entitlements special-slot hash, and additionally walks the load
  commands to check the `LC_BUILD_VERSION` platform and deployment target
  against the requested options, the `MH_PIE` flag on arm64 slices and the
  CodeDirectory identifier; universal binaries verify each slice. A single
  flipped byte fails the port with exit code 2.

### New iOS target (experimental)

* **`--target ios` / `--ios`**: produces a signed arm64 Mach-O guest
  container: `CPU_TYPE_ARM64`, `MH_PIE`, `LC_BUILD_VERSION` platform 2 with
  `--ios-min <ver>` (default 14.0), 16 KB segment alignment, unversioned iOS
  framework imports (Metal, MetalKit, UIKit, QuartzCore, libSystem) and the
  mandatory ad-hoc code signature. The ported x86-64 guest image rides in a
  read-only `__GUEST` segment; executing it on device requires the A64
  translation runtime, which ships separately.
* **Entitlements in the arm64 signature**: `--entitlements` and
  `--entitlements-template` plists are embedded into the arm64 container's
  SuperBlob exactly like the macOS writer does (previously the entitlements
  options only reached the x86_64 slice).
* **.ipa packaging**: `--ipa` (iOS device target) zips the `.app` bundle into
  `Name.ipa` (`Payload/Name.app/...`) with a dependency-free stored-format
  ZIP writer (`Io::ZipWriter`).
* **Provisioning profiles**: `--provision <file>` copies a `.mobileprovision`
  into the bundle as `embedded.mobileprovision`. The profile is validated
  before any output byte is written - it must be an XML plist or a CMS/DER
  container, and a plist profile whose `application-identifier` does not
  cover the bundle identifier prints a warning (a trailing `.*` wildcard
  covers prefixes). Device deployment still requires re-signing with
  `codesign`/`ldid` and a provisioning profile - the embedded ad-hoc
  signature covers simulator and sideloading preparation workflows.

### New iOS Simulator target (experimental)

* **`--target ios-sim` / `--ios-simulator`**: builds the same arm64 guest
  container but declares `LC_BUILD_VERSION` platform 7
  (`PLATFORM_IOSSIMULATOR`), which is what Xcode's simulators expect. The
  `--ios-min` deployment target applies, `MH_PIE` is enforced and the
  unversioned iOS framework imports are identical to the device target.
* **Provisioning-free bundles**: `--bundle` on the simulator writes an
  `Info.plist` with `CFBundleSupportedPlatforms = iPhoneSimulator` and no
  `PkgInfo`, so the `.app` drops straight into a simulator without any
  signing or profile work; the device-only options `--ipa` and `--provision`
  are rejected up front with a clear message.

### Unified porting scheme (all platforms)

* **Resolved scheme descriptions**: every port now follows a resolved,
  per-target scheme - output format, architecture, loader entry, signature,
  on-disk layout and library search path - built by a dedicated `PortScheme`
  layer shared by the CLI, the JSON reports, the batch runner, the GUI and the
  web studio, so all front ends describe a port the same way. The CLI prints
  `Porting scheme: ...` for every run and once per batch; every
  `ryty-port-report/2` and `ryty-batch-report/1` document records the plan
  under `"scheme"`.
* **Linux**: the loader path is configurable with `--interp <path>`
  (default `/lib64/ld-linux-x86-64.so.2`; musl hosts use
  `/lib/ld-musl-x86_64.so.1`), every port emits a non-executable
  `PT_GNU_STACK` declaration (NX stack), and `--rpath ""` now omits
  `DT_RUNPATH` from the executable and every guest module instead of
  baking an empty path. The deep `--verify` pass walks the program header
  table and validates the interpreter, `PT_DYNAMIC`, the run path and the
  NX stack.
* **Windows**: the deep `--verify` pass validates the COFF machine (x86-64),
  the PE32+ optional header, a non-zero entry point and the requested
  subsystem (GUI/console).
* **Apple**: `--min-os <ver>` sets one deployment target for whichever Apple
  target is selected (macOS or the iOS family); it cannot be combined with
  `--macos-min`/`--ios-min` and is rejected on non-Apple targets. Explicit
  `--identifier` values are validated up front (letters, digits, dots,
  hyphens), and the automatic `com.ryty.port.<name>` default is sanitized so
  awkward input file names can never produce an invalid bundle identifier.
  An explicit empty `--rpath ""` now also omits `LC_RPATH` from macOS images
  instead of falling back to `@executable_path/libs`.
* **GUI**: a live scheme line under the options previews the resolved plan
  (format, architecture, platform, signature, layout) as options change;
  every target is passed through the same `--target <name>` flag; the Apple
  deployment target and the Linux ELF interpreter have dedicated persisted
  fields.
* **Web studio**: a porting-scheme card in the summary tab, a live one-line
  scheme preview under the settings, per-target writer notes in the port log
  (`[linux]`, `[windows]`, `[apple]`), interpreter and run-path inputs, and
  the same `scheme` object in the generated JSON report.
* New config-file keys: `min-os`, `interp`; `rpath` now accepts the empty
  value.

### Command line interface

* **Batch mode**: `ryty --batch <dir> [--batch-out <dir>]` ports every ELF
  image in a folder into its own subfolder of the output directory, prints a
  per-file summary table (console, result, stubs, guest modules, elapsed time)
  and writes a `ryty-batch-report/1` JSON report plus per-file
  `ryty-port-report/2` reports. Non-ELF files and Ryty metadata files are
  skipped automatically; a failing file never stops the batch (exit code 1)
  and `--report` combined with `--batch` fails fast with a clear message.
* **Options files**: `--config <file>` applies INI-style options
  (`to-intel = true`, `unused-filter = 1`, `rpath = ...`, sections and
  comments allowed) at the position the flag appears, so later command line
  flags still win. Unknown keys or invalid values fail with the offending
  line number instead of being ignored.
* **`--version` / `-V`**: prints `ryty 2.0.0` and exits.
* **`--verify`**: re-reads the finished output from disk and validates its
  structure against the resolved scheme: ELF64 x86-64 header and program
  headers plus the Linux interpreter/dynamic/NX-stack checks, the PE32+
  machine/subsystem/entry checks, or the Mach-O header plus the Apple
  signature/build-version checks described above; failures abort the port
  with exit code 2.
* **`--dry-run`**: runs the complete pipeline without writing the executable,
  guest modules, registry or marker files; reports are still written and
  record `"dryRun": true`. Incompatible with `--autorun`.
* **`--verbose`**: prints the input digest (SHA-256), per-site lowering
  details, registry path, elapsed time and output size.
* `--target` accepts `linux`, `windows`, `macos`, `ios` and `ios-sim`; the
  target flags are mutually exclusive and validated up front, as are
  target/option combinations (`--universal` macOS only, `--ipa`/`--provision`
  iOS device only, `--bundle`/entitlements/hardened runtime Apple targets
  only, `--provision` requires `--bundle`, `--entitlements-template` conflicts
  with `--entitlements`).
* New config-file keys: `ios`, `ios-simulator` (alias `target-ios-sim`),
  `universal`, `bundle`, `ipa`, `hardened-runtime`, `macos-min`, `ios-min`,
  `identifier`, `entitlements`, `entitlements-template`, `provision`.
* `--autorun` rejects Apple targets (the output is not a host executable)
  instead of failing at launch time.
* The porting pipeline was factored into a reusable `PortOneFile` entry point
  shared by single-file and batch modes, so both paths behave identically.
* The JSON porting report moved to schema `ryty-port-report/2` and now
  carries `version`, `inputSha256`, `outputSha256`, `elapsedMs`, `dryRun`,
  `verified` and an `apple` section (`platform`, `universal`, `identifier`,
  `minimumOsVersion`, `entitlements`, `entitlementsTemplate`,
  `hardenedRuntime`, `bundle`, `ipa`) for Apple-target ports.

### Qt6 GUI (ryty-gui)

* **Dark / light theme** with a View menu toggle; the choice persists and
  `--dark` / `--light` command line options override it for one launch.
* **Drag & drop**: dropping an ELF file fills the input row (and suggests an
  output name); dropping a folder switches to batch mode automatically.
* **Live progress**: a progress bar driven by real CLI milestones, an elapsed
  time readout and a Cancel button that terminates the running port.
* **Batch mode checkbox**: the GUI passes `--batch` / `--batch-out` when
  enabled, so folder-wide porting works without the terminal.
* **Target system**: Linux, Windows, macOS, iOS and the new iOS Simulator
  entries; the Apple-only options enable automatically per target.
* **Apple options**: universal binary, `.app` bundle and hardened-runtime
  checkboxes plus an **entitlements preset** combo (None,
  `macos-app-sandbox`, `macos-jit`, `ios-device`, `ios-debug`); all
  persisted with the other options.
* **Log export** saves the colored porting log to a text file; window
  geometry, every option and the last paths persist across sessions via
  QSettings. Tooltips explain every option; Help > About shows the release
  notes.

### Web porting studio (demo/web)

* **Section header viewer** with decoded section types and per-row hex
  shortcuts.
* **Hex viewer**: canonical offset + hex + ASCII dumps of any segment,
  section or raw file offset, with a jump-to-offset field and selectable
  byte ranges.
* **Live NID filter**: substring or `/regex/` filtering with a match counter.
* **Compare tab**: diffs a second ELF against the loaded one - console
  target, entry point, needed libraries and the exact added/removed NID sets.
* **Apple target selector**: macOS, iOS and iOS Simulator entries plus an
  entitlements preset selector; Apple ports log the Mach-O
  `LC_BUILD_VERSION` platform and embed the chosen preset in the report's
  new `apple` object.
* **Offline PWA**: `manifest.webmanifest` and a precaching service worker
  (`sw.js`) make the studio installable and fully usable without network
  after the first visit; caches are versioned per release.
* **Dark / light theme** toggle persisted in `localStorage`, defaulting to
  the OS preference. Copy-report button (with selection fallback), honest
  metadata+binary export, DT_SYMTAB/DT_SYMENT-bounded symbol scanning (up to
  4096 entries), and an accessible dropzone (keyboard focus, ARIA label).

### Runtime components

* **macOS / iOS**: `LC_SOURCE_VERSION` reports 2.0.0.0
  (`0x0002000000000000ULL`).
* **libRytyNet**: bridge version 2.0.0 (`0x00020000u`); HTTP requests
  identify as `User-Agent: RytyNet/2.0.0 (experimental)`.
* **Metal bridge**: `RytyMetalGetDeviceCapabilities` reports 2.0.0
  (`0x00020000`), including the non-Apple test stub.

### Tests and infrastructure

* New C++ unit tests: Apple version encoding (LC_BUILD_VERSION and
  LC_SOURCE_VERSION packing), ad-hoc signature build/verify including
  tamper detection and entitlement special slots, arm64 launcher/iOS guest
  image structure, the iOS Simulator container (platform 7, entitlements in
  the arm64 SuperBlob) and the entitlements presets.
* New integration suite `apple_target_tests` (28 checks): universal slice
  verification, `--macos-min`/`--identifier`/`--entitlements`/
  `--entitlements-template`/`--hardened-runtime` fields, `.app` bundle
  layout and Info.plist content, iOS arm64 container with framework
  imports, iOS Simulator platform/PIE/provisioning-free bundles, `.ipa` ZIP
  contents with provisioning profile, provisioning validation (garbage,
  mismatch warning, wildcard coverage), config-file keys and all
  target/option validation errors.
* New unit/integration coverage: config file parsing (including unknown-key
  rejection), SHA-256 (FIPS 180-4 vectors plus incremental update), the new
  CLI flags, `--version`, report version/digests/verify, `--config` (apply +
  reject), `--dry-run` writes nothing, and batch mode (happy path with
  per-file reports and a failure path with exit code 1).
* The macOS signature suite and CLI integration tests track version 2.0.0.

## 1.1.2

### Versioning and Maintenance
* **Version Update**: Bumped project version to 1.1.2 across the relinker CLI, Qt6 GUI (`ryty-gui`), Metal API bridge (`core/libs/metal`), RytyNet online bridge (`libRytyNet`), web porting studio (`demo/web`), macOS `LC_SOURCE_VERSION` (`1.1.2.0`), and test suites.

## 1.1.1

### Bug Fixes and Coverage Patch
* **Windows PE Subsystem**: Default PE subsystem set to GUI mode (`IMAGE_SUBSYSTEM_WINDOWS_GUI`) to prevent console windows from launching when running games; added `--windows-console` flag for explicit console output.
* **libSceJpegEnc Subsampling**: Returns `SCE_JPEG_ERROR_UNSUPPORTED_SAMPLING` (`0x80650105`) for 4:2:2 and grayscale encoding requests, documenting `stb_image` limitations in `TechnicalDebt.md`.
* **libSceKeyboard Layout Handling**: `sceKeyboardGetKey2Char` returns `KEYBOARD_ERROR_INVALID_ARG` for Japanese 106-key layout (`KEYBOARD_ARRANGEMENT_106`) instead of throwing `std::runtime_error`.
* **libSceAudiodec PCM Word Size**: `validateWordSize` returns `SCE_AUDIODEC_ERROR_INVALID_WORD_LENGTH` (`0x807F0010`) for 24-bit PCM (`iBwPcm == 0`) instead of throwing.
* **libScePlayerInvitationDialog ABI**: Promoted to silent stubs list and added `NotImplemented_nid_no_patch` on `scePlayerInvitationDialogOpen`.
* **RytyNet TLS Handling**: `libSceHttp` and `libRytyNet` return `ERROR_SSL` (`0x80432021`) when `https://` is requested with RytyNet enabled, logging `[rytynet] HTTPS not supported`.
* **Version & Coverage**: Updated version string to 1.1.1 across CLI, Qt6 GUI, Metal bridge, RytyNet, web studio, macOS `LC_SOURCE_VERSION`, and unit tests. Updated `COMPATIBILITY.md`.

## 1.1.0

### Versioning and Infrastructure Cleanup
* Bumped project version to 1.1.0 across all components, including the relinker CLI, Qt6 GUI (`ryty-gui`), Metal API bridge (`core/libs/metal`), RytyNet online bridge (`libRytyNet`), web porting studio (`demo/web`), and macOS patcher `LC_SOURCE_VERSION` (`1.1.0.0`).
* Updated test assertions in C++ unit tests and Python signature validation suite for version 1.1.0 compatibility.
* Reviewed and updated repository documentation (`TechnicalDebt.md`, `GPU_SUPPORT.md`, `RYTNET.md`, `docs/README.md`) to reflect full AMD instruction lowering coverage and current architecture specifications.

## 1.0.9

### Relinker Hardening
* String parsing in `GuestImageReader.cpp` is strictly bounded by `strSize`, ensuring malformed offsets or missing NUL terminators cannot cause buffer reads past the dynamic string table.

### Web-Based Porting
* Added an interactive web-based porting application in `demo/web` inspired by AnyPS5 demo/web. Features client-side ELF header parsing, dynamic tag and NID analysis, auto console target detection (PS4 vs PS5), target architecture selection, instruction lowering controls, JSON report generation, and porting metadata export.

### Expanded macOS Support
* `MacOsElfPatcher` now sets `LC_SOURCE_VERSION` to 1.0.9.0 (`0x0001000000090000ULL`) and supports multi-RPATH runtime search paths. Extended Metal API bridging context in `RytyMetalRenderer`.

### Improved NVIDIA GPU Support
* Enhanced Vulkan shader recompiler device targeting for NVIDIA GPUs (`0x10DE`), incorporating Ampere/Ada/Hopper architecture optimizations, wave32 subgroup width pinning, and vendor pipeline state flags.

### Improved RytyNet Service
* Updated `libRytyNet` bridge to version 1.0.9 (`0x00010009u`). Enhanced HTTP header handling (`Authorization`, `Accept-Language`, custom headers), request timeouts, and option settings in `libSceHttp`. Added unit tests for bridge request and status operations.

## 1.0.7

### Increased macOS support

* Ports made with `--macos` now carry a real **ad-hoc code signature**: the
  writer embeds a `LC_CODE_SIGNATURE` SuperBlob with a CodeDirectory v0x20400
  whose SHA-256 hashes cover every 4096-byte page of the finished image
  (previously the blob helpers existed but were never attached, and unsigned
  Mach-O executables are killed by the kernel on launch). `LC_SOURCE_VERSION`
  reports 1.0.7.0.
* The signature structure and every page hash are validated on every platform
  by the new `macos_signature_tests` ctest (parses the SuperBlob and compares
  against an independent SHA-256).
* New `macos-release` CMake preset; SDL on Apple now configures the
  Cocoa/Metal video path (X11/Wayland off instead of the Linux defaults);
  the GUI runs `macdeployqt -codesign=-` when available so `ryty-gui.app`
  bundles the Qt frameworks with an ad-hoc signature.
* Guest `sce_module` PRXs stay runtime-loaded ELF objects by design; the
  rationale and the path to Mach-O modules are documented in the technical
  debt list.
* CI gained a **macos** job (macos-14: build, full ctest, CLI zip) alongside
  linux, windows and linux-cli.

### NVIDIA GPU support

* **Vendor-aware physical device selection**: candidates are scored (discrete
  over integrated over virtual) instead of taking the ICD's first match, with
  per-candidate logging. `RTY_GPU_VENDOR` and `RTY_GPU_INDEX` control mixed-GPU
  systems; out-of-range index requests fail with a clear message.
* **Subgroup sizes are pinned**: `VK_EXT_subgroup_size_control` (Vulkan 1.2
  core) is enabled when advertised, and every compute pipeline pins
  `requiredSubgroupSize` to the width the recompiler generated for. This makes
  the wave32/64 emulation deterministic on NVIDIA (always 32 lanes) and keeps
  variable-width schedulers honest elsewhere. `APS5_NO_SUBGROUP_PIN=1` opts
  out.
* **Per-vendor shader variants**: `SpirvTarget` now carries the PCI vendor id
  and the pinned subgroup configuration; the recompile cache key, the
  serialized request format (v6, backward compatible read) and the module
  preamble (`OpModuleProcessed` `ryty-target-vendor:...`) key and label every
  variant, so a cache directory can be shared across machines without a
  variant compiled for one vendor serving another.
* Vendor support matrix, requirements and controls are documented in
  [GPU support](docs/dev/GPU_SUPPORT.md).

### RytyNet (experimental online mode)

* New runtime module **libRytyNet** implementing the online-mode bridge:
  a blocking HTTP/1.1 client over the host's TCP stack (status line, headers,
  Content-Length and chunked responses), and the enablement policy.
* **libSceHttp** routes `sceHttpSendRequest`/`sceHttpReadData`/
  `sceHttpGetStatusCode`/`sceHttpGetAllResponseHeaders` through the bridge
  when enabled; request headers, URLs and bodies are captured from the
  existing create/add-header calls. Without the bridge the library keeps its
  previous offline behaviour byte for byte.
* **libSceNpManager** reports the user as signed in with the local identity
  `RytyPlayer` while the bridge is active (state, online id, NpId, account
  id/country/age/language, reachability), so titles that stall while signed
  out can reach their menus. No PSN service is behind it.
* Opt-in from three places: `RTY_NET_ENABLE=1` at runtime, `ryty --rytynet`
  at port time (writes an `<output>.rytynet` marker, records `"rytyNet"` in
  the JSON report, adds an experimental warning), and the GUI's
  "RytyNet online mode (experimental)" checkbox.
* Diagnostics: `RTY_NET_LOG=1` logging, `RytyNetIsEnabled`/`RytyNetVersion`/
  `RytyNetGetStatus`/`RytyNetSetEnabled` exports. HTTPS, HTTP/2, proxies,
  keep-alive and UDP P2P are explicitly not part of this release and are
  listed in [RytyNet](docs/user/RYTNET.md).

### GUI

* Version 1.0.7; new experimental RytyNet checkbox that passes `--rytynet`.

### Infrastructure

* `.github/workflows/CI.yml` recreated with a **macos** leg (build + full
  ctest + CLI zip) in addition to linux, windows and linux-cli, and release
  zips for all three desktop platforms.
* Documentation: new [RytyNet](docs/user/RYTNET.md) and
  [GPU support](docs/dev/GPU_SUPPORT.md) pages; BUILDING, USAGE,
  COMPATIBILITY, CI and the technical debt list updated.
