# Carrying patches over to a game update

RyGT's patches name places in the game's program by their address, and check the bytes there before they change
anything. An update moves nearly all of them. `places.py` (FEAT-RT-172) does the tedious part of the search:

- `places.py find` looks for the places of an old program in a new one,
- `places.py check` tells whether the places in a source file fit a program,
- `make.py` (FEAT-GT7-820) writes `renderer/ryty_gpu/ryty_vr_places.inc` from tables of proven pairs.

It needs Python and the two programs, nothing else: the `.exe` that Set up makes, or the `eboot.bin`. **Keep the old
program before you update**, Set up replaces it. With LLVM's `llvm-objdump` (on the path, in `LLVM_ROOT`, or in the
toolchain Set up put beside a game) places are shown as instructions, otherwise as bytes. The programs are only read.
Never put code of the game into the repository: addresses and the few bytes a patch checks are all it needs.

## Find

```
python tools/gt7-places/places.py find <old program> <new program> 0x1edf2b8:16 0x3f4f510
python tools/gt7-places/places.py find <old program> <new program> renderer/ryty_gpu/gt7_race_rate.inl --column 2 --out race.tsv
```

What to look for is an address (with `:` and its number of bytes), a source file, or a text file with an address on
each line. Addresses are the eboot's, as in most patches; the `.exe` has everything 0x10000 higher, and a place that a
source file names that way is recognised by its bytes. In a source file it takes every address that is in the old
program, and leaves out those whose bytes in the source are not the old program's. Where two updates stand side by
side, `--column 1` or `2` says which one is the old program.

| | |
|---|---|
| `same` | The same code, and it is in the new program only once. |
| `moved` | The same but for addresses in it, such as calls. Variables, constants and functions are found by the instructions that name them. |
| `changed` | Found, but with other registers, fields or instructions. The patch's bytes, and maybe its own code, have to change. |
| `about` | Not certain. Either the code is there more than once (GT7 has whole functions twice) or it has changed too much. The likeliest place is shown. |
| `lost` | Not found. |

Only the last three are shown, with the code of both programs side by side; `--all` shows all of them. `--out` writes a
table that `make.py` reads: `same` and `moved` are `proven` in it, everything else is `look` until somebody has.

Tried on GT7's update from 1.71 to 1.73, whose answers were known: of the 142 places of the race frame rate it found 120
for certain, of the 309 of the headset 280, and none of these was wrong. It took one and two and a half minutes.

## Then

1. Take over `same` and `moved`. Look at every other one.
2. Put the new update's addresses beside the old ones instead of replacing them: players have both. `gt7_race_rate.inl`
   shows a way, it takes the update whose bytes all match and leaves any other program alone.
3. Check the result with every program that the file is for:

   ```
   python tools/gt7-places/places.py check renderer/ryty_gpu/gt7_race_rate.inl --program <1.71> --program <1.73>
   ```

   It says which places fit which program, and fails if one fits none, if two overlap, or if the game jumps into the
   middle of one: a hook there would send it into half an instruction. (A place that fits none can also be one for which
   the source gives only a part of the bytes. Files with places of both games need GT Sport's program too.)
4. Play it. What no search can see: offsets in the game's objects that only the patch's own code uses, and new code of
   the update that does the same thing in another place.

The tests are in `ci/tests/test_gt7_places.py`; they use small programs made up for them.
