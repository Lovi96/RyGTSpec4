# Bundled GT7 Offline mode patch

`CUSA24769.xml` is the `Offline mode` group of Proper Offline Patch v1.0's
ps-patch-system patch definitions, unmodified, provided with releases so **Set up** can
apply the dealership fix without a separate download or manual copy. The upstream
file's other groups (DLC unlocks, store rotation, debug settings) are not included.
The existing executable compatibility check still applies.

Source: https://github.com/jimnastic89/gt7patcher/blob/e49e2db1fed54fb7b46a666a1c889d821c5903af/xmlpatches/CUSA24769.xml

The accompanying `Proper-Offline-Patch-README.txt` retains the upstream
documentation and credits. Its console installation instructions do not
apply to RyGT7: use the launcher's **Set up**, then **Play**.

The upstream patch definitions were AI-generated and released without author
attribution. They build on the offline-patch work of High-Speed007 and
PSVIETHOA, with testing credited to Dr.Yenyen. The upstream third-party
notices state that no explicit software license or redistribution terms
accompanied the patch XML; RyGT7 does not assign its own license to this file.

Upstream notice: https://github.com/jimnastic89/gt7patcher/blob/e49e2db1fed54fb7b46a666a1c889d821c5903af/THIRD_PARTY_NOTICES.md

## Experimental GT7 1.73 setup

FEAT-GT7-275 requires a matching local `patches/CUSA24769-01.73.xml` and the Windows
MOZA placeholder built from this revision. Leave the bundled `CUSA24769.xml` in place
for 1.71. Renaming that file cannot produce the 1.73 profile. The 1.73 profile is
not distributed in this change.

The local profile uses the existing byte-write XML format, title CUSA24769, one
`Offline mode` group for `eboot.bin`, `PatchVer="1.73"` and console addresses based at
`0x400000`. The launcher only accepts verified input and prepared ELF fingerprints.
It reserves one extra page for the first segment and applies the profile before
conversion. Set up rejects changes to the resulting guest code or overlapping PE
relocations. A version field of 13.37 only selects these checks.

Run **Set up** when switching game versions. The `Offline mode` patch applies to
the working copy of `eboot.bin`. It leaves RyGT's [Online play](../loader/GT7-LAUNCHER.md#online)
setting alone. Switch Online play on or off before **Play** without running setup
again. Hosting and joining on 1.73 still need live testing.

The offline profile uses separate progress and nickname files. Other data under
the same title ID can still be shared. Back up the title's data and saves before
testing. The MOZA placeholder permits startup without a wheel and does not drive
hardware.
