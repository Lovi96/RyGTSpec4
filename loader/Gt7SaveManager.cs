// SPDX-License-Identifier: GPL-2.0-only
// Save maintenance is offline. Everything under the title directory travels together.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

namespace RyGT
{
    partial class LoaderForm
    {
        internal static partial class SaveImport173
        {
            internal enum SaveKind { Empty, Old171, Legacy173, Current173, Mixed, Both173, Unknown }
            internal static string Offline(string slot) { return Path.Combine(slot, "_sd", "gt7offline"); }
            static string FileAt(string slot, string name) { return Path.Combine(Offline(slot), name); }
            static string MainSave(string slot) { return FileAt(slot, "gt7save.bin"); }
            static string Legacy(string slot) { return FileAt(slot, "gt7s173.bin"); }
            static void Stopped()
            {
                if (IsGameRunning()) throw new InvalidDataException("Close GT7 before changing saves.");
            }
            // FEAT-GT7-312: Change rechecks the selected save strictly before any migration.
            internal static SaveKind Inspect(string slot, bool forPlay = false)
            {
                if (!Directory.Exists(slot)) return SaveKind.Empty;
                if (!forPlay) CheckPath(slot, Path.GetDirectoryName(slot));
                if (!Directory.Exists(Offline(slot))) return SaveKind.Empty;
                if (!forPlay) CheckPath(Offline(slot), Path.GetDirectoryName(slot));
                bool current = File.Exists(MainSave(slot)), legacy = File.Exists(Legacy(slot));
                if (legacy && (forPlay ? Gt7SaveLayout.ProbeForPlay(Legacy(slot)) != true : !Gt7SaveLayout.Is173(Legacy(slot))))
                    throw new InvalidDataException("gt7s173.bin is not a recognized 1.73 save.");
                if (!legacy && File.Exists(FileAt(slot, "milest_173.bin")))
                    throw new InvalidDataException("Found milest_173.bin without its matching gt7s173.bin.");
                if (!current && legacy && File.Exists(FileAt(slot, "milestones.bin")))
                    throw new InvalidDataException("Unpaired milestones.bin found. Keep both originals and check the saves.");
                if (!current) return legacy ? SaveKind.Legacy173 : SaveKind.Empty;
                bool? newer = forPlay ? Gt7SaveLayout.ProbeForPlay(MainSave(slot)) : Gt7SaveLayout.Is173(MainSave(slot));
                if (!newer.HasValue)
                {
                    if (legacy) throw new InvalidDataException("Unknown gt7save.bin alongside gt7s173.bin. Keep both originals and check the saves.");
                    return SaveKind.Unknown;
                }
                if (newer.Value) return legacy ? SaveKind.Both173 : SaveKind.Current173;
                return legacy ? SaveKind.Mixed : SaveKind.Old171;
            }
            // A damaged or newer active layout must not lock a player out of rollback.
            // Copy as opaque data only. Inventory still refuses links and unfinished writes.
            internal static SaveKind ArchiveKind(string slot)
            {
                try { return Inspect(slot); }
                catch (InvalidDataException)
                {
                    Inventory(slot);
                    return SaveKind.Unknown;
                }
            }
            internal static string Describe(SaveKind kind)
            {
                switch (kind)
                {
                    case SaveKind.Unknown: return "Unrecognized progress (archive only)";
                    case SaveKind.Old171: return "1.71 (38 records)";
                    case SaveKind.Current173: return "1.73 (42 records)";
                    case SaveKind.Legacy173: return "Older 1.73 filenames (gt7s173.bin)";
                    case SaveKind.Mixed: return "1.71 and an older 1.73 save";
                    case SaveKind.Both173: return "Two different 1.73 save filenames";
                    default: return "No offline progress file";
                }
            }

            // File paths and record headers are hints. A container can exist with zero user items.
            internal static string Media(string slot, string root)
            {
                int paint = 0, photos = 0, replay = 0, opaque = 0, exports = 0;
                if (Directory.Exists(slot))
                {
                    foreach (var p in Inventory(slot).Where(x => x.Value > 0))
                    {
                        string n = p.Key.ToLowerInvariant();
                        if (n.Contains("livery") || n.Contains("liveries") || n.Contains("decal") || n.Contains("carstyle")) paint++;
                        if (n.Contains("photo") || n.Contains("scapes") || n.EndsWith(".jpg") || n.EndsWith(".jpeg") || n.EndsWith(".png")) photos++;
                        if (n.Contains("replay") || n.EndsWith(".rpl") || n.EndsWith(".rpy")) replay++;
                        if (n.StartsWith("download0" + Path.DirectorySeparatorChar)) opaque++;
                    }
                }
                string folder = Path.Combine(root, "Photos");
                if (Directory.Exists(folder))
                {
                    try { exports = Inventory(folder).Count(p => p.Value > 0); }
                    catch (Exception) { exports = -1; }
                }
                var headers = new List<string>();
                foreach (string f in new[] { MainSave(slot), Legacy(slot) })
                    if (File.Exists(f)) headers.AddRange(Gt7SaveLayout.MediaHeaders(f));
                return String.Format("File hints   Liveries {0}    Photos {1}    Replays {2}\n" +
                    "download0 files {3}    Exported Photos {4} (outside the save, untouched)\n" +
                    "Nonempty records   {5}\nThese are indicators only. Verify actual items in the game.",
                    paint, photos, replay, opaque, exports < 0 ? "unknown" : exports.ToString(),
                    headers.Count == 0 ? "none detected" : String.Join(", ", headers.Distinct()));
            }

            static string Seal(string source)
            {
                var text = new StringBuilder();
                foreach (var item in Inventory(source).OrderBy(p => p.Key, StringComparer.Ordinal))
                {
                    text.Append(Convert.ToBase64String(Encoding.UTF8.GetBytes(item.Key))).Append(' ');
                    text.Append(item.Value < 0 ? "dir" : Gt7Update173.FileHash(Path.Combine(source, item.Key))).Append('\n');
                }
                return GameLayout.Sha256(Encoding.UTF8.GetBytes(text.ToString()));
            }
            static void Verify(string path, string seal)
            {
                if (Seal(path) != seal) throw new InvalidDataException("The save changed or its backup failed verification.");
            }
            internal static string Archive(string slot)
            {
                return Path.Combine(Path.GetDirectoryName(slot), "RyGT-Backups", GameLayout.TitleId);
            }
            static string NewBackup(string slot, SaveKind kind)
            {
                string folder = Path.Combine(Archive(slot), DateTime.UtcNow.ToString("yyyyMMdd-HHmmss", System.Globalization.CultureInfo.InvariantCulture) +
                    "Z-" + kind + "-" + Guid.NewGuid().ToString("N").Substring(0, 8));
                SafeCreate(folder, Path.GetDirectoryName(slot));
                return folder;
            }
            static void SafeCreate(string path, string stopBefore = null)
            {
                string existing = path;
                while (!Directory.Exists(existing))
                {
                    existing = Path.GetDirectoryName(existing);
                    if (String.IsNullOrEmpty(existing)) throw new InvalidDataException("Storage is unavailable.");
                }
                CheckPath(existing, stopBefore);
                Directory.CreateDirectory(path);
                CheckPath(path, stopBefore);
            }
            static void SealBackup(string folder, string digest)
            {
                using (var f = new FileStream(Path.Combine(folder, "snapshot.sha256"), FileMode.CreateNew, FileAccess.Write))
                using (var writer = new StreamWriter(f))
                {
                    writer.WriteLine(digest);
                    writer.Flush();
                    f.Flush(true);
                }
            }
            internal static string Backup(string root)
            {
                Stopped();
                string slot = Slot(root);
                var kind = ArchiveKind(slot);
                if (kind == SaveKind.Empty) throw new InvalidDataException("No GT7 progress to back up.");
                return CopyBackup(slot, slot, kind);
            }
            static string CopyBackup(string slot, string storage, SaveKind kind)
            {
                string digest = Seal(slot), folder = NewBackup(storage, kind);
                string copy = Path.Combine(folder, GameLayout.TitleId);
                SafeCreate(copy, Path.GetDirectoryName(storage));
                CopyVerified(slot, copy, Inventory(slot));
                Verify(copy, digest);
                Verify(slot, digest);
                SealBackup(folder, digest);
                return folder;
            }
            internal static string Snapshot(string folder, string liveSlot = null)
            {
                folder = Path.GetFullPath(folder).TrimEnd(Path.DirectorySeparatorChar);
                bool local = liveSlot != null && String.Equals(Path.GetDirectoryName(folder), Archive(liveSlot), StringComparison.Ordinal);
                CheckPath(folder, local ? Path.GetDirectoryName(liveSlot) : null);
                string file = Path.Combine(folder, "snapshot.sha256");
                if (!File.Exists(file) || (File.GetAttributes(file) & FileAttributes.ReparsePoint) != 0 ||
                    new FileInfo(file).Length > 100)
                    throw new InvalidDataException("Select a dated backup folder with snapshot.sha256.");
                string slot = Path.Combine(folder, GameLayout.TitleId);
                Verify(slot, File.ReadAllText(file).Trim());
                if (Inspect(slot) == SaveKind.Empty) throw new InvalidDataException("This backup has no progress.");
                return slot;
            }

            // The original directory becomes the dated backup, never a conversion target.
            // Keep a write-ahead marker across both renames so a crash cannot start a blank save.
            static string Marker(string root) { return DefaultSlot(root) + ".switching"; }
            static void Mark(string root, string message)
            {
                using (var f = new FileStream(Marker(root), FileMode.CreateNew, FileAccess.Write))
                using (var writer = new StreamWriter(f)) { writer.WriteLine(message); writer.Flush(); f.Flush(true); }
            }
            internal static string Change(string root, SaveKind expected, string template, string restore = null,
                                          bool useStandard = false, string expectedSlot = null)
            {
                Stopped();
                string slot = CheckedSlot(root, expectedSlot);
                if (Directory.Exists(Path.Combine(root, "_sd")) || Directory.Exists(Path.Combine(root, "download0")))
                    throw new InvalidDataException("Resolve the old root-level save folders before changing saves.");
                if ((restore == null ? Inspect(slot) : ArchiveKind(slot)) != expected) throw new InvalidDataException("The save changed. Check it again.");
                bool legacy = expected == SaveKind.Legacy173 || expected == SaveKind.Mixed || expected == SaveKind.Both173;
                if (restore == null && expected != SaveKind.Old171 && !legacy)
                    throw new InvalidDataException("No save requires conversion.");
                if (restore == null && (expected == SaveKind.Mixed || expected == SaveKind.Both173) && !useStandard && template != null)
                    throw new InvalidDataException("Choose just one save.");
                if (useStandard && expected != SaveKind.Mixed && expected != SaveKind.Both173)
                    throw new InvalidDataException("No filename conflict to resolve.");
                if (useStandard) legacy = false;
                byte[] reference = null;
                if (restore == null && !legacy && expected != SaveKind.Both173)
                {
                    if (String.IsNullOrEmpty(template)) throw new InvalidDataException("Choose a fresh 1.73 save.");
                    CheckPath(Path.GetDirectoryName(Path.GetFullPath(template)));
                    if (!Gt7SaveLayout.Is173(template)) throw new InvalidDataException("A 42-record 1.73 template is required.");
                    reference = Gt7SaveLayout.Read(template);
                }
                string source = restore == null ? slot : Snapshot(restore, slot);
                if (restore != null && (Inside(source, slot) || Inside(slot, source)))
                    throw new InvalidDataException("A backup must be outside the active save.");
                SafeCreate(slot, Path.GetDirectoryName(slot));
                string before = Seal(slot), original = restore == null ? before : File.ReadAllText(Path.Combine(restore, "snapshot.sha256")).Trim();
                string stage = slot + ".copy-" + Guid.NewGuid().ToString("N");
                string backup = NewBackup(slot, expected), kept = Path.Combine(backup, GameLayout.TitleId);
                SafeCreate(stage, Path.GetDirectoryName(slot));
                bool moved = false, marked = false;
                try
                {
                    CopyVerified(source, stage, Inventory(source));
                    Verify(stage, original);
                    Stopped();
                    if (slot != Slot(root)) throw new InvalidDataException("Storage changed. Try again.");
                    Verify(slot, before);
                    Mark(root, "Original folder: " + kept + Environment.NewLine + "Active: " + slot + Environment.NewLine + "Staging: " + stage);
                    marked = true;
                    Directory.Move(slot, kept);
                    moved = true;
                    Verify(kept, before);
                    SealBackup(backup, before);
                    // Only change the staged copy after the original is safely archived.
                    if (restore == null)
                    {
                        if (legacy)
                        {
                            File.Delete(MainSave(stage));
                            File.Delete(FileAt(stage, "milestones.bin"));
                            File.Move(Legacy(stage), MainSave(stage));
                            if (File.Exists(FileAt(stage, "milest_173.bin")))
                                File.Move(FileAt(stage, "milest_173.bin"), FileAt(stage, "milestones.bin"));
                        }
                        else
                        {
                            File.Delete(Legacy(stage));
                            File.Delete(FileAt(stage, "milest_173.bin"));
                            if (reference != null)
                            {
                                var result = Gt7SaveLayout.Upgrade(Gt7SaveLayout.Read(MainSave(stage)), reference);
                                File.WriteAllBytes(MainSave(stage), result);
                                if (!Gt7SaveLayout.Read(MainSave(stage)).SequenceEqual(result))
                                    throw new IOException("Converted save verification failed.");
                            }
                        }
                        if (Inspect(stage) != SaveKind.Current173) throw new InvalidDataException("Unexpected conversion result.");
                    }
                    else Verify(stage, original);
                    Stopped();
                    Directory.Move(stage, slot);
                    moved = false;
                    return backup;
                }
                finally
                {
                    if (moved && !Directory.Exists(slot))
                    {
                        Directory.Move(kept, slot);
                        moved = false;
                        // Remove only the failed operation's own seal, never a save.
                        File.Delete(Path.Combine(backup, "snapshot.sha256"));
                    }
                    if (marked && !moved) File.Delete(Marker(root));
                    if (!moved && Directory.Exists(stage)) Directory.Delete(stage, true);
                }
            }
        }
    }
}
