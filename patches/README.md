# Bundled GT7 Offline mode patch

## GT7 1.71

The 589 entries in the `Offline mode` group of `CUSA24769.xml` match the corresponding
group in Proper Offline Patch v1.0. **Set up** applies the dealership fix automatically.
The original optional DLC, store rotation and debug groups are absent.

[Original 1.71 definitions](https://github.com/jimnastic89/gt7patcher/blob/e49e2db1fed54fb7b46a666a1c889d821c5903af/xmlpatches/CUSA24769.xml)

The accompanying `Proper-Offline-Patch-README.txt` retains the upstream
documentation and credits. Its console installation instructions do not
apply to RyGT7: use the launcher's **Set up**, then **Play**.

Original work by High-Speed007 and PSVIETHOA,
with testing by Dr.Yenyen.

The [upstream notices](https://github.com/jimnastic89/gt7patcher/blob/e49e2db1fed54fb7b46a666a1c889d821c5903af/THIRD_PARTY_NOTICES.md)
describe the patch definitions as AI-generated and released without author
attribution. They state that the patch XML came without explicit software
license or redistribution terms. RyGT does not assign a license to that XML.

Set up applies the group to two 1.71 executables. The CUSA24769 one used so far differs from
the original in 28 places in its code, an earlier offline modification of unknown origin. The
original one of CUSA24767 (FEAT-GT7-319) has none of them. The upstream README asks for the
original executable, and none of the 589 entries jumps or calls into those places.

## Experimental GT7 1.73 setup

The launcher uses only `patches/CUSA24769.xml` for GT7 1.71 and 1.73.
It ignores version-specific XML files. Updates and rollback do not create them.

**KingStrikerz** adapted the 1.71 Offline mode work for GT7 1.73 with AI assistance.

Original work by High-Speed007 and PSVIETHOA,
with testing by Dr.Yenyen.

The earlier conversion tools used the RyGT 1.71 Offline mode XML as input and
mapped corresponding game functions, calls and data references in 1.73.
The later 1.73 implementation in `loader/GT7Setup.cs` of the local test build
also handled save names, local player profiles and liveries. Replaying the
writes in source order reproduces all 27,445 final bytes in the 70 XML entries.
Of those bytes, 23,120 come from the original port data, 26 from name changes,
1,943 from the profile routine and 2,356 from the livery routine. This establishes
which source reproduces the group. It does not establish who authored every byte
of the earlier port or whether an intermediate executable was used to derive it.

| XML field | GT7 1.71 | GT7 1.73 |
| --- | --- | --- |
| Group | `Offline mode` | `Offline mode (1.73)` |
| AppVer | `01.71` | `01.73` |
| PatchVer | `1.0` | `1.73` |
| Byte writes | 589 | 70 |

For a reproducible comparison, number the `Line` elements in each group from 1.
Decode each `Value` from hex and concatenate in document order. Entries 405–589
in 1.71 and 65–68 in 1.73 contain the same 11,813 bytes. Both sequences have
SHA-256 `c18f1cebe978a749b0f2ad5b211a48c0e2788abfcaac447447d31381f1e87e3d`.
This compares the data only. Each version has its own destination addresses.

All 70 entries match the final bytes of the earlier local implementation.
None matches both the address and the value of an optional 1.71 DLC, store
rotation or debug entry. Equivalent effects on 1.73 remain unverified.
No separate public source or explicit redistribution terms for the 1.73
adaptation have been verified.

The European edition (CUSA24767) uses the same 1.73 group (FEAT-GT7-315). The original
bytes under its 70 entries are the same in both editions. Set up checks the European
executable against its own fingerprints and accepts only the unmodified dump.

Run **Set up** when switching game versions. The `Offline mode` patch applies to
the working copy of `eboot.bin`. It leaves RyGT's [Online play](../loader/GT7-LAUNCHER.md#online)
setting alone. Switch Online play on or off before **Play** without running setup
again. Hosting and joining on 1.73 still need live testing.

Both versions use the same active save filenames. Use the
[GT7 save manager](../loader/GT7-LAUNCHER.md#import-an-offline-save) to back up,
convert or restore a complete snapshot before switching versions.
The Windows MOZA placeholder permits startup without a wheel and does not drive hardware.
