// GT7 setup regression checks (from ryGT7, FEAT-GTS-290). Built with test-launcher.cmd; uses synthetic dumps beside its folder.
// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Text;
using Saves = RyGT.LoaderForm.SaveImport173;
using Kind = RyGT.LoaderForm.SaveImport173.SaveKind;

namespace RyGT
{
    static class GT7SetupTests
    {
        [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
        static extern bool CreateHardLink(string link, string existing, IntPtr security);

        static int checks;
        static void Check(bool value, string message)
        { checks++; if (!value) throw new Exception(message); }
        static void Reject(Action action, string message)
        { try { action(); } catch (InvalidDataException) { checks++; return; } throw new Exception(message); }
        static void Put(string root, string name, string value)
        {
            string path = Path.Combine(root, name);
            Directory.CreateDirectory(Path.GetDirectoryName(path)); File.WriteAllText(path, value);
        }
        static void Sfo(string folder, string id, string version)
        {
            Directory.CreateDirectory(Path.Combine(folder, "sce_sys"));
            byte[] keys = Encoding.UTF8.GetBytes("TITLE_ID\0APP_VER\0");
            byte[] a = Encoding.UTF8.GetBytes(id + "\0"), b = Encoding.UTF8.GetBytes(version + "\0");
            using (var stream = File.Create(Path.Combine(folder, "sce_sys", "param.sfo")))
            using (var writer = new BinaryWriter(stream))
            {
                writer.Write(0x46535000); writer.Write(0x101); writer.Write(52); writer.Write(52 + keys.Length); writer.Write(2);
                writer.Write((ushort)0); writer.Write((ushort)0x204); writer.Write(a.Length); writer.Write(a.Length); writer.Write(0);
                writer.Write((ushort)9); writer.Write((ushort)0x204); writer.Write(b.Length); writer.Write(b.Length); writer.Write(a.Length);
                writer.Write(keys); writer.Write(a); writer.Write(b);
            }
        }
        static void Dump(string folder)
        {
            Sfo(folder, GameLayout.TitleId, "01.00");
            foreach (string name in new[] { "eboot.bin", "contents\\gt.idx", "contents\\gt01.vol", "sce_module\\libc.prx", "sce_module\\libSceFios2.prx", "contents\\base-only.dat", "nested\\base.txt" })
                Put(folder, name, "base:" + name);
        }
        static string WithEboot(string folder, string id, string version)
        {
            Sfo(folder, id, version);
            Put(folder, "eboot.bin", "update");
            return folder;
        }
        static string PatchXml(string title, string group, string lines)
        {
            return "<?xml version=\"1.0\"?><Patch><TitleID><ID>" + title + "</ID></TitleID>" +
                "<Metadata Name=\"" + group + "\" PatchVer=\"1.0\" AppElf=\"eboot.bin\"><PatchList>" + lines + "</PatchList></Metadata>" +
                "<Metadata Name=\"Unlock Vehicle DLCs\" AppElf=\"eboot.bin\"><PatchList><Line Type=\"bytes\" Address=\"0x400010\" Value=\"ee\"/></PatchList></Metadata></Patch>";
        }
        static void Header(byte[] elf, int index, uint type, long offset, long address, long fileSize, long memorySize, long alignment)
        {
            int at = 64 + index * 56;
            BitConverter.GetBytes(type).CopyTo(elf, at);
            foreach (var field in new[] { new[] { 8, offset }, new[] { 16, address }, new[] { 32, fileSize }, new[] { 40, memorySize }, new[] { 48, alignment } })
                BitConverter.GetBytes(field[1]).CopyTo(elf, at + (int)field[0]);
        }
        static long Field(byte[] elf, int index, int field) { return BitConverter.ToInt64(elf, 64 + index * 56 + field); }
        // FEAT-GT7-275: use synthetic metadata and headers, never a player's files.
        // FEAT-GT7-312: run against the exact combined file used by ci/package.py.
        static void BundledProfiles(string folder)
        {
            string path = Path.Combine(folder, "CUSA24769.xml");
            var old = OfflinePatch.Load(path);
            Check(old.Writes.Count == 589 && old.Identity() == OfflinePatch.Stock171, "Bundled 1.71 profile changed");
            Check(OfflinePatch.Current171("35D20E521BC5447298ED12D073AA2BFD8E7E30F8DCBD9D838D2AF62BECFE0C92", path),
                  "The 5024430d 1.71 install would be rebuilt");
            var newer = OfflinePatch.Load173(folder);
            Gt7Update173.CheckProfile(newer);
            Check(newer.Writes.Count == 70, "Missing verified 1.73 writes");
            Check(!OfflinePatch.Current171(Gt7Update173.Stamp, path), "A 1.73 stamp matched 1.71");
        }

        static void Update173Checks(string root)
        {
            // FEAT-GT7-313: a modified input requires a validated local reference.
            string indexPath = Path.Combine(root, Gt7Update173.IndexName);
            Directory.CreateDirectory(root);
            Reject(() => Gt7Update173.ReadReference(indexPath), "Missing index accepted");
            Check(Gt7Update173.NeedsReference(indexPath, delegate {}), "Missing reference not rebuilt");
            File.WriteAllBytes(indexPath, new byte[12]);
            Reject(() => Gt7Update173.ReadReference(indexPath), "Truncated index accepted");
            Check(Gt7Update173.NeedsReference(indexPath, delegate {}), "Truncated reference not rebuilt");
            File.WriteAllBytes(indexPath, new byte[186784]);
            Reject(() => Gt7Update173.ReadReference(indexPath), "Damaged index accepted");
            Check(Gt7Update173.NeedsReference(indexPath, delegate {}), "Corrupt reference not rebuilt");
            Check(new FileInfo(indexPath).Length == 186784, "Checking the index wrote to it");
            var values = new System.Collections.Generic.Dictionary<string, string>();
            Check(GameLayout.UpdateLevel(values) == null, "Missing version");
            values["VERSION"] = "01.71";
            values["APP_VER"] = "01.00";
            Check(!Gt7Update173.Candidate(GameLayout.UpdateLevel(values)), "Standard 1.71 path");
            values["APP_VER"] = "invalid";
            Check(GameLayout.UpdateLevel(values) == "01.71", "Lost valid VERSION");
            values["VERSION"] = "invalid";
            values["APP_VER"] = "01.71";
            Check(GameLayout.UpdateLevel(values) == "01.71", "Lost valid APP_VER");
            values["VERSION"] = "01.71";
            values["APP_VER"] = "01.73";
            Check(Gt7Update173.Candidate(GameLayout.UpdateLevel(values)), "Separate 1.73 update");
            values["APP_VER"] = "01.00";
            values["VERSION"] = "01.73";
            Check(Gt7Update173.Candidate(GameLayout.UpdateLevel(values)), "Merged 1.73 update");
            values["VERSION"] = "13.37";
            Check(Gt7Update173.Candidate(GameLayout.UpdateLevel(values)), "Synthetic version still needs an ELF check");
            // FIX-RT-147: a malformed field is passed over when the other one parses.
            values["APP_VER"] = "malformed";
            Check(GameLayout.UpdateLevel(values) == "13.37", "Malformed APP_VER hides VERSION");
            Check(!Gt7Update173.Candidate("01.72") && !Gt7Update173.Candidate("01.74"), "Unknown version");
            string game = Path.Combine(root, "game173"), update = Path.Combine(root, "update173");
            Sfo(game, GameLayout.TitleId, "01.71");
            Sfo(update, GameLayout.TitleId, "01.73");
            Check(Gt7Update173.Selected(game, update) && !Gt7Update173.Selected(game, null), "Update precedence");
            Sfo(update, "CUSA03220", "01.73");
            Reject(() => Gt7Update173.Selected(game, update), "Unexpected title accepted");
            // FEAT-GT7-315: the European edition, never mixed with the American one.
            Sfo(update, GameLayout.EuropeanTitleId, "01.73");
            Check(Gt7Update173.Selected(game, update), "European 1.73 selected");
            string europe = Path.Combine(root, "europe173"), runtime = Path.Combine(root, "runtime173");
            Dump(europe);
            Sfo(europe, GameLayout.EuropeanTitleId, "01.73");
            Check(new GameLayout(europe, null, runtime).Edition == GameLayout.EuropeanTitleId, "European 1.73 dump accepted");
            bool usable;
            Check(GameLayout.Describe(europe, "", out usable) == "Found: Europe (CUSA24767), update 1.73." && usable, "European 1.73 described");
            Sfo(update, GameLayout.TitleId, "01.73");
            Check(GameLayout.Describe(europe, update, out usable).Contains("same edition") && !usable, "Mixed editions described");
            Check(GameLayout.Describe(update, "", out usable) == "Found: US (CUSA24769), update 1.73." && usable, "American 1.73 described");
            Sfo(update, GameLayout.TitleId, "01.71");
            Check(GameLayout.Describe(update, "", out usable) == "Found: US (CUSA24769), update 1.71." && usable, "American 1.71 described");
            Sfo(update, GameLayout.TitleId, "01.55");
            Check(GameLayout.Describe(update, "", out usable).EndsWith("not supported.") && !usable, "Another update described");
            Check(GameLayout.Describe("", update, out usable) == null && !usable, "No game selected");
            Reject(() => new GameLayout(europe, WithEboot(update, GameLayout.TitleId, "01.73"), runtime), "Mixed editions accepted");
            Sfo(europe, GameLayout.EuropeanTitleId, "01.71");
            // FEAT-GT7-319: with 1.71 too.
            Check(new GameLayout(europe, null, runtime).Update == "01.71", "European 1.71 dump accepted");
            Check(GameLayout.Describe(europe, "", out usable) == "Found: Europe (CUSA24767), update 1.71." && usable, "European 1.71 described");
            Sfo(europe, GameLayout.EuropeanTitleId, "01.55");
            Check(GameLayout.Describe(europe, "", out usable).EndsWith("not supported.") && !usable, "Another European update described");
            var elf = new byte[64];
            elf[0] = 0x7f; elf[1] = 69; elf[2] = 76; elf[3] = 70; elf[4] = 2; elf[5] = 1;
            elf[62] = 41;
            Reject(() => Gt7Update173.Prepare(elf, null), "Unknown ELF accepted");
            Check(elf[62] == 41, "Unverified input changed");
            elf[40] = 1;
            Gt7Update173.NormalizeModule(elf);
            Check(elf[62] == 41, "Module with a section table changed");
            elf[40] = 0;
            Gt7Update173.NormalizeModule(elf);
            Check(elf[62] == 0, "Stripped module kept an invalid string table");
            Check(MozaModule.Count(elf) == 0, "Console module accepted as a Windows library");
            Reject(() => MozaModule.Check(game), "Missing MOZA accepted");
            Check(!File.Exists(Path.Combine(game, MozaModule.Name)), "MOZA check wrote a game file");
        }

        // FEAT-GT7-312: synthetic profiles and independent RyGT installations.
        static void Nightly173Checks(string root)
        {
            string folder = Path.Combine(root, "profiles");
            string shared = GameLayout.TitleId + ".xml";
            string oldName = "CUSA24769-01.73.xml", local = Path.Combine(folder, oldName);
            string xml = PatchXml(GameLayout.TitleId, OfflinePatch.GroupName,
                "<Line Type=\"bytes\" Address=\"0x400100\" Value=\"01\"/>");
            string newer = "<Metadata Name=\"Offline mode (1.73)\" AppVer=\"01.73\" AppElf=\"eboot.bin\" PatchVer=\"1.73\">" +
                "<PatchList><Line Type=\"bytes\" Address=\"0x400100\" Value=\"02\"/></PatchList></Metadata>";
            string merged = xml.Replace("</Patch>", newer + "</Patch>");
            string legacy = "<Patch><TitleID><ID>" + GameLayout.TitleId + "</ID></TitleID>" +
                newer.Replace("Offline mode (1.73)", "Offline mode").Replace("Value=\"02\"", "Value=\"09\"") + "</Patch>";
            Put(folder, oldName, legacy);
            Reject(() => OfflinePatch.Load173(folder), "Used a legacy profile without the combined XML");
            Put(folder, shared, xml);
            try
            {
                OfflinePatch.Load173(folder);
                throw new Exception("1.73 fell back to another group or file");
            }
            catch (InvalidDataException e)
            {
                Check(e.Message.Contains(shared) && !e.Message.Contains(oldName), "Missing group must identify only the combined XML");
            }
            Put(folder, shared, merged);
            Check(OfflinePatch.Load173(folder).Writes.Single().Value[0] == 2, "Legacy profile overrode the combined XML");
            Put(folder, oldName, "invalid XML");
            Check(OfflinePatch.Load173(folder).Writes.Single().Value[0] == 2, "Invalid legacy XML blocked setup");
            Check(File.ReadAllText(local) == "invalid XML", "Loading changed a legacy file");
            Put(folder, shared, merged.Replace("eboot.bin", "other.bin"));
            Reject(() => OfflinePatch.Load173(folder), "Wrong executable accepted");
            Put(folder, shared, merged.Replace(GameLayout.TitleId, "CUSA03220"));
            Reject(() => OfflinePatch.Load173(folder), "Wrong title accepted");
            Put(folder, shared, new string(' ', 1024 * 1024 + 1));
            Reject(() => OfflinePatch.Load173(folder), "Oversized XML accepted");
            Put(folder, shared, merged.Replace("01.73", "01.71"));
            Reject(() => OfflinePatch.Load173(folder), "Group with wrong game version accepted");
            Put(folder, shared, merged.Replace("</Patch>", newer + "</Patch>"));
            Reject(() => OfflinePatch.Load173(folder), "Duplicate 1.73 profile accepted");
            Check(OfflinePatch.Load(Path.Combine(folder, shared)).Writes.Single().Value[0] == 1, "1.71 group isolated");
            Put(folder, shared, merged);
            string file171 = Path.Combine(folder, shared);
            string groupStamp = "GT7-01.71|" + OfflinePatch.Load(file171).Identity();
            Check(OfflinePatch.Current171(Gt7Update173.FileHash(file171), file171), "Legacy full XML stamp lost");
            Check(!OfflinePatch.Current171("35D20E521BC5447298ED12D073AA2BFD8E7E30F8DCBD9D838D2AF62BECFE0C92", file171),
                  "Stock setup accepted changed 1.71 writes");
            Check(!OfflinePatch.Current171("none", file171), "Added offline profile ignored");
            Put(folder, shared, "<Patch>");
            Reject(() => OfflinePatch.Load173(folder), "Broken XML accepted");
            Put(folder, shared, merged);
            var profile = OfflinePatch.Load173(folder);
            Check(profile.Writes.Single().Value[0] == 2, "Selected 1.73 group");
            string game = Path.Combine(root, "merged"), update = Path.Combine(root, "separate");
            string exe = Path.Combine(root, "converted.exe");
            Put(game, "eboot.bin", "game");
            Put(update, "eboot.bin", "newer");
            File.WriteAllText(exe, "output");
            string stamp = Gt7Update173.State(Gt7Update173.FileHash(Path.Combine(game, "eboot.bin")), profile, exe);
            Func<bool> current = () => Gt7Update173.Current(stamp, game, null, folder, exe);
            Check(current(), "Unchanged merged installation");
            Check(!Gt7Update173.Current(stamp, game, update, folder, exe), "Separate update takes precedence");
            Check(!Gt7Update173.Current(Gt7Update173.Stamp, game, null, folder, exe), "Legacy stamp needs a refresh");
            string input = Path.Combine(game, "eboot.bin");
            var time = File.GetLastWriteTimeUtc(input);
            Put(game, "eboot.bin", "edit");
            File.SetLastWriteTimeUtc(input, time);
            Check(!current(), "Same-size edit with restored timestamp");
            Put(game, "eboot.bin", "game");
            File.WriteAllText(exe, "edited");
            Check(current(), "A mod in the converted executable was replaced"); // FIX-GT7-330
            File.WriteAllText(exe, "output");
            Put(folder, shared, merged.Replace("Value=\"02\"", "Value=\"03\""));
            Check(!current(), "Changed 1.73 profile");
            Check(OfflinePatch.Current171(groupStamp, file171), "A 1.73-only change rebuilt 1.71");
            Put(folder, shared, merged.Replace("Value=\"01\"", "Value=\"04\""));
            Check(current(), "Unrelated 1.71 change ignored");
            Check(!OfflinePatch.Current171(groupStamp, file171), "Changed 1.71 profile ignored");
            Put(folder, oldName, legacy);
            Check(current(), "An obsolete file changed the Play check");
            Put(folder, shared, xml);
            Reject(() => current(), "Play used a legacy file when the combined group was missing");
            Put(folder, shared, merged.Replace("Value=\"02\"", "Value=\"05\""));
            Check(!current(), "An obsolete file masked a changed group");
            File.Delete(local);
            Put(folder, shared, merged);
            Check(current() && !File.Exists(local), "Play created a version-specific profile");
            var filter = typeof(Updater).GetMethod("IsProtected", BindingFlags.NonPublic | BindingFlags.Static);
            Func<string, bool> skip = path => (bool)filter.Invoke(null, new object[] { path });
            Check(skip("patches/" + oldName) && skip(@"PATCHES\CUSA24769-01.73.XML"), "Update installed obsolete XML");
            Check(!skip("patches/" + shared) && skip("patches/" + Gt7Update173.IndexName), "Update blocked combined XML or lost the reference index");
            File.Delete(exe);
            Check(!current(), "Missing output");
            Rollback173Checks(root, xml, merged);
        }

        static void Rollback173Checks(string root, string stock, string merged)
        {
            string relative = "patches/CUSA24769.xml";
            string obsolete = "patches/CUSA24769-01.73.xml";
            foreach (string scenario in new[] { "replaced", "added", "existing", "missing", "combined" })
            {
                string install = Path.Combine(root, "rollback-" + scenario);
                string backup = Path.Combine(Updater.UpdateFolder(install), "backup-previous");
                bool added = scenario == "added", exists = scenario == "existing", missing = scenario == "missing";
                string list = "[\"" + relative + "\"" + (missing ? ",\"" + obsolete + "\"" : "") + "]";
                string additions = exists ? "[\"" + obsolete + "\"]" : "[]";
                Put(backup, "rollback.json", "{\"from\":\"previous\",\"to\":\"next\",\"replaced\":" +
                    (added ? "[]" : list) + ",\"added\":" + (added ? list : additions) + "}");
                string restored = scenario == "combined" ? merged : stock;
                if (!added) Put(backup, relative, restored);
                if (exists) Put(install, obsolete, "untouched");
                if (missing) Put(backup, obsolete, "obsolete");
                Put(install, relative, merged.Replace("Value=\"02\"", "Value=\"03\""));
                Updater.RollBack(install);
                string patches = Path.Combine(install, "patches");
                Check(exists ? File.ReadAllText(Path.Combine(install, obsolete)) == "untouched" :
                    !File.Exists(Path.Combine(install, obsolete)), "Rollback touched obsolete XML: " + scenario);
                Check(added ? !File.Exists(Path.Combine(install, relative)) :
                    File.ReadAllText(Path.Combine(install, relative)) == restored, "Restored shared XML: " + scenario);
                if (scenario == "combined")
                    Check(OfflinePatch.Load173(patches).Writes.Single().Value[0] == 2, "Wrong group after rollback");
                else Reject(() => OfflinePatch.Load173(patches), "Unexpected 1.73 fallback after rollback");
            }
        }

        static byte[] SaveFixture(bool newer)
        {
            // Independent ID/name fixtures with synthetic one-byte payloads.
            string records = newer ?
                "0:BRCRPLY 1:CARCOLIV 3:CCNCIV 6:CARDICIV 7:CUSSTSIV 9:DATALOGGER 10:ETMTIV" +
                " 12:EVTRECIV 14:FMEVTREC 15:FVTDCAL 16:GAMECTX 17:GMSTATS 19:GARAGE 20:INVITEIV" +
                " 22:GIFTIV 24:LRDTINV 26:LRFMINV 28:LRFMEL 29:LCLRKG 30:LRTTINV 32:MLSTNACV" +
                " 33:MISC 34:OPTION 35:PAINTIV 37:PPRECIV 39:PROGRESS 40:QSTARCIV 43:QUEST" +
                " 44:RACEASST 45:RESID 46:SCAPES 47:STGDBK 50:STOCKPIV 51:DRIVERIV 52:DRFILEIV" +
                " 54:LIVERYIV 57:STYLEIV 59:VCIV 61:WHEELIV 63:BCWLIV 64:LCWLIV 65:UCWLIV" :
                "0:BRCRPLY 1:CARCOLIV 4:CARDICIV 5:CUSSTSIV 7:DATALOGGER 8:ETMTIV 10:EVTRECIV" +
                " 12:FVTDCAL 13:GAMECTX 14:GMSTATS 16:GARAGE 17:INVITEIV 19:GIFTIV 21:LRDTINV" +
                " 23:LCLRKG 24:LRTTINV 26:MLSTNACV 27:MISC 28:OPTION 29:PAINTIV 31:PPRECIV" +
                " 33:PROGRESS 34:QSTARCIV 37:QUEST 38:RACEASST 39:RESID 40:SCAPES 41:STGDBK" +
                " 44:STOCKPIV 45:DRIVERIV 46:DRFILEIV 48:LIVERYIV 51:STYLEIV 53:VCIV 55:WHEELIV" +
                " 57:BCWLIV 58:LCWLIV 59:UCWLIV";
            using (var data = new MemoryStream())
            using (var writer = new BinaryWriter(data))
            {
                foreach (var pair in records.Split(' '))
                {
                    string[] fields = pair.Split(':');
                    string name = fields[1];
                    int at = (int)data.Position;
                    writer.Write(int.Parse(fields[0]));
                    writer.Write(0);
                    writer.Write(1);
                    writer.Write(1);
                    writer.Write(0L);
                    writer.Write(Encoding.ASCII.GetBytes(name));
                    while (data.Position < at + 56) writer.Write((byte)0);
                    writer.Write((byte)(newer ? 73 : 71));
                }
                return data.ToArray();
            }
        }

        static void SaveGuard171Checks(string root)
        {
            string install = Path.Combine(root, "target171");
            string folder = Path.Combine(install, "user", "savedata", GameLayout.TitleId, "_sd", "gt7offline");
            Directory.CreateDirectory(folder);
            string file = Path.Combine(folder, "gt7save.bin");
            string stamp = Path.Combine("convert", GameLayout.TitleId, "offline-patch.txt");
            Put(install, stamp, Gt7Update173.Stamp + "-names171|stale");
            LoaderForm.SaveImport173.Guard(install, false);
            Check(!File.Exists(file), "A 1.73 stamp alone created a save");
            byte[] older = SaveFixture(false), newer = SaveFixture(true);
            var unknown = (byte[])older.Clone();
            unknown[24] = (byte)'X';
            foreach (var sample in new[] { unknown, new byte[5], newer.Take(newer.Length - 1).ToArray() })
            {
                File.WriteAllBytes(file, sample);
                LoaderForm.SaveImport173.Guard(install, false);
                Check(File.ReadAllBytes(file).SequenceEqual(sample), "1.71 changed an unknown save");
                string slot = Saves.Slot(install);
                Check(Saves.Inspect(slot, forPlay: true) == Kind.Unknown, "Unknown save offered for migration");
                int warnings = 0;
                Saves.Guard(install, true, message => { if (message.Contains("gt7save.bin")) warnings++; });
                Check(warnings == 1 && File.ReadAllBytes(file).SequenceEqual(sample), "Expected one read-only warning");
                Reject(() => Saves.Inspect(slot), "Manual conversion accepted an unknown layout");
                File.WriteAllBytes(Path.Combine(folder, "gt7s173.bin"), newer);
                Reject(() => Saves.Inspect(slot, forPlay: true), "Unknown progress allowed automatic migration");
                File.Delete(Path.Combine(folder, "gt7s173.bin"));
                File.WriteAllBytes(Path.Combine(folder, "gt7s173.tmp"), newer);
                Reject(() => Saves.Guard(install, true), "Warning hid an unfinished migration");
                File.Delete(Path.Combine(folder, "gt7s173.tmp"));
                Reject(() => LoaderForm.SaveImport173.NeedsTemplate(install), "Import allowed an unknown layout");
            }
            File.WriteAllBytes(file, older);
            LoaderForm.SaveImport173.Guard(install, false);
            using (File.Open(file, FileMode.Open, FileAccess.ReadWrite, FileShare.None))
                LoaderForm.SaveImport173.Guard(install, false);
            string legacy = Path.Combine(folder, "gt7s173.bin");
            File.WriteAllBytes(legacy, newer);
            LoaderForm.SaveImport173.Guard(install, false);
            Check(File.ReadAllBytes(legacy).SequenceEqual(newer), "1.71 modified an unrelated older 1.73 save");
            File.Delete(legacy);

            string link = LinkDirectory(root, "linked171", "target171");
            try
            {
                Check((File.GetAttributes(link) & FileAttributes.ReparsePoint) != 0, "Expected a linked parent");
                LoaderForm.SaveImport173.Guard(link, false);
                Check(File.ReadAllBytes(file).SequenceEqual(older), "1.71 changed a linked save");
                File.WriteAllBytes(file, newer);
                Reject(() => LoaderForm.SaveImport173.Guard(link, false), "Junction hid a confirmed 1.73 save");
                Check(Saves.Inspect(Saves.Slot(link), forPlay: true) == Kind.Current173, "Linked save not recognized");
                Saves.Guard(link, true, message => Check(false, message));
                Check(File.ReadAllBytes(file).SequenceEqual(newer), "1.73 changed a linked save");
                Reject(() => LoaderForm.SaveImport173.NeedsTemplate(link), "Import stopped checking junctions");
            }
            finally { Directory.Delete(link); }
        }

        // FEAT-GT7-312: fixed sibling names, using an NTFS junction on Windows and a symlink on Mono.
        static string LinkDirectory(string parent, string name, string target)
        {
            bool windows = Environment.OSVersion.Platform == PlatformID.Win32NT;
            var start = new System.Diagnostics.ProcessStartInfo {
                FileName = windows ? Path.Combine(Environment.SystemDirectory, "cmd.exe") : "/bin/ln",
                Arguments = windows ? "/d /c mklink /J " + name + " " + target : "-s " + target + " " + name,
                WorkingDirectory = parent, UseShellExecute = false, CreateNoWindow = true
            };
            using (var process = System.Diagnostics.Process.Start(start))
            {
                process.WaitForExit();
                Check(process.ExitCode == 0, "Could not create the test junction");
            }
            return Path.Combine(parent, name);
        }

        static void SaveLink173Checks(string root)
        {
            string parent = Path.Combine(root, "target173");
            string slot = Saves.Slot(parent), folder = Saves.Offline(slot);
            Directory.CreateDirectory(folder);
            string main = Path.Combine(folder, "gt7save.bin"), legacy = Path.Combine(folder, "gt7s173.bin");
            byte[] newer = SaveFixture(true);
            File.WriteAllBytes(legacy, newer);
            string link = LinkDirectory(root, "linked173", "target173");
            try
            {
                string active = Saves.Slot(link);
                Check(Saves.Inspect(active, forPlay: true) == Kind.Legacy173, "Linked migration not detected");
                Saves.Media(active, link);
                string backup = Saves.Change(link, Kind.Legacy173, null);
                Saves.Guard(link, true, message => Check(false, message));
                Check(!File.Exists(legacy) && File.ReadAllBytes(main).SequenceEqual(newer), "Linked migration failed");
                string original = Saves.Snapshot(backup, active);
                Check(File.ReadAllBytes(Path.Combine(Saves.Offline(original), "gt7s173.bin")).SequenceEqual(newer),
                    "Linked migration lost the original");
                Saves.Change(link, Kind.Current173, null, backup);
                Check(!File.Exists(main) && File.ReadAllBytes(legacy).SequenceEqual(newer), "Linked rollback failed");
                File.WriteAllBytes(main, SaveFixture(false));
                File.Delete(legacy);
                Reject(() => Saves.Guard(link, true), "Linked 1.71 save was accepted by 1.73");
            }
            finally { Directory.Delete(link); }

            string storage = Path.GetDirectoryName(slot);
            Directory.Move(slot, Path.Combine(storage, "other"));
            string alias = LinkDirectory(storage, GameLayout.TitleId, "other");
            try
            {
                Check(Saves.Inspect(slot, forPlay: true) == Kind.Old171, "Could not inspect linked slot");
                File.WriteAllBytes(main, newer);
                Saves.Guard(parent, true, message => Check(false, message));
                File.Move(main, legacy);
                Reject(() => Saves.Change(parent, Kind.Legacy173, null), "Replaced a linked title folder");
            }
            finally { Directory.Delete(alias); }
            Directory.Move(Path.Combine(storage, "other"), slot);
            Directory.Move(Path.Combine(slot, "_sd"), Path.Combine(slot, "data"));
            string linkedData = LinkDirectory(slot, "_sd", "data");
            try
            {
                Check(Saves.Inspect(slot, forPlay: true) == Kind.Legacy173, "Could not inspect linked save data");
                Reject(() => Saves.Change(parent, Kind.Legacy173, null), "Migrated linked save data");
            }
            finally { Directory.Delete(linkedData); }
            Directory.Move(Path.Combine(slot, "data"), Path.Combine(slot, "_sd"));
            string nested = LinkDirectory(slot, "alias", "_sd");
            try { Reject(() => Saves.Change(parent, Kind.Legacy173, null), "Migrated a nested link"); }
            finally { Directory.Delete(nested); }
            Directory.Move(Path.Combine(storage, "RyGT-Backups"), Path.Combine(storage, "kept"));
            string redirected = LinkDirectory(storage, "RyGT-Backups", "kept");
            try { Reject(() => Saves.Change(parent, Kind.Legacy173, null), "Wrote to a redirected backup"); }
            finally { Directory.Delete(redirected); }
            Check(!Directory.EnumerateDirectories(storage, GameLayout.TitleId + ".copy-*").Any(), "Rejected migration left a staged copy");
            Check(!File.Exists(main) && File.ReadAllBytes(legacy).SequenceEqual(newer), "Rejected migration changed progress");
        }

        static void SaveImportChecks(string root)
        {
            string from = Path.Combine(root, "save171"), to = Path.Combine(root, "save173");
            string slot = Path.Combine("user", "savedata", GameLayout.TitleId);
            string sub = Path.Combine(slot, "_sd", "gt7offline");
            string stamp = Path.Combine("convert", GameLayout.TitleId, "offline-patch.txt");
            string target = Path.Combine(to, sub);
            Directory.CreateDirectory(target);
            Directory.CreateDirectory(Path.Combine(from, sub));
            byte[] source = SaveFixture(false), reference = SaveFixture(true);
            string template = Path.Combine(root, "reference.bin");
            File.WriteAllBytes(template, reference);
            File.WriteAllBytes(Path.Combine(from, sub, "gt7save.bin"), source);
            Check(Gt7SaveLayout.NeedsTemplate(source) && !Gt7SaveLayout.NeedsTemplate(reference), "Source and target layouts");
            Reject(() => Gt7SaveLayout.Upgrade(source, source), "1.71 used as a 1.73 template");
            Reject(() => Gt7SaveLayout.NeedsTemplate(source.Take(source.Length - 1).ToArray()), "Truncated save");
            var invalid = (byte[])reference.Clone();
            invalid[57 + 24] = (byte)'X';
            Reject(() => Gt7SaveLayout.Upgrade(source, invalid), "Missing common record");
            foreach (var sample in new[] { source, reference })
            {
                for (int at = 0; at < sample.Length; at += 57)
                {
                    var changed = (byte[])sample.Clone();
                    changed[at + 24] = (byte)'X';
                    Reject(() => Gt7SaveLayout.NeedsTemplate(changed), "Changed record name accepted");
                    changed[at + 24] = sample[at + 24];
                    changed[at]++;
                    Reject(() => Gt7SaveLayout.NeedsTemplate(changed), "Changed record ID accepted");
                }
            }
            var upgraded = Gt7SaveLayout.Upgrade(source, reference);
            Check(!Gt7SaveLayout.NeedsTemplate(upgraded) && upgraded[12 * 57 + 56] == 71 &&
                upgraded[25 * 57 + 56] == 71 && upgraded[2 * 57 + 56] == 73, "Imported records and template additions");
            Put(from, Path.Combine(sub, "milestones.bin"), "milestones");
            Put(from, Path.Combine(slot, "download0", "photo.jpg"), "photo");
            Action import = () => LoaderForm.SaveImport173.Import(from, to, template);
            Reject(import, "Unprepared destination");
            Put(to, stamp, Gt7Update173.Stamp + "-names171|test");
            Reject(() => LoaderForm.SaveImport173.Import(to, to), "Shared source and destination");
            Put(from, Path.Combine(sub, "pending.tmp"), "busy");
            Reject(import, "Unfinished source save");
            File.Delete(Path.Combine(from, sub, "pending.tmp"));
            Put(from, Path.Combine(sub, "gt7s173.bin"), "mixed");
            Reject(import, "Mixed versions");
            File.Delete(Path.Combine(from, sub, "gt7s173.bin"));
            Reject(() => LoaderForm.SaveImport173.Import(from, to), "Missing template");
            string file = Path.Combine(from, sub, "gt7save.bin");
            File.WriteAllBytes(file, invalid);
            Reject(() => LoaderForm.SaveImport173.Import(from, to), "Direct 1.73 import accepted damaged names");
            Reject(() => LoaderForm.SaveImport173.NeedsTemplate(from), "Picker accepted damaged names");
            Check(!Directory.EnumerateFileSystemEntries(target).Any(), "Bad source wrote to destination");
            File.WriteAllBytes(file, source);
            LoaderForm.SaveImport173.Guard(from, false);
            Put(from, stamp, Gt7Update173.Stamp + "-names171|test");
            Reject(() => LoaderForm.SaveImport173.Guard(from, true), "Stale stamp accepted a restored 1.71 save");
            File.Delete(Path.Combine(from, stamp));
            Check(LoaderForm.SaveImport173.Import(from, to, template) == 3, "All save files copied");
            string importedBackup = Directory.GetDirectories(Saves.Archive(Saves.Slot(to))).Single();
            Check(Saves.Inspect(Saves.Snapshot(importedBackup)) == Kind.Old171, "Import did not keep a local 1.71 backup");
            Check(File.ReadAllBytes(Path.Combine(target, "gt7save.bin")).SequenceEqual(upgraded) &&
                File.ReadAllText(Path.Combine(target, "milestones.bin")) == "milestones", "Same save names as 1.71");
            Check(File.ReadAllText(Path.Combine(to, slot, "download0", "photo.jpg")) == "photo", "Nested save data");
            Check(File.ReadAllBytes(Path.Combine(from, sub, "gt7save.bin")).SequenceEqual(source) &&
                File.Exists(Path.Combine(from, sub, "milestones.bin")), "Source preserved");
            Reject(import, "Existing destination overwritten");
            Reject(() => LoaderForm.SaveImport173.Guard(from, true), "1.73 adopted an existing 1.71 save");
            Reject(() => LoaderForm.SaveImport173.Guard(to, false), "1.71 adopted the 1.73 save");
            LoaderForm.SaveImport173.Guard(to, true);
            File.Delete(Path.Combine(to, stamp));
            Reject(() => LoaderForm.SaveImport173.Guard(to, false), "Missing stamp exposed a 1.73 save to 1.71");
            Put(to, stamp, "damaged");
            Reject(() => LoaderForm.SaveImport173.Guard(to, false), "Broken stamp exposed a 1.73 save to 1.71");
            string legacyRoot = Path.Combine(root, "legacyRoot");
            string legacyPath = Path.Combine(legacyRoot, "_sd", "gt7offline", "gt7save.bin");
            Directory.CreateDirectory(Path.GetDirectoryName(legacyPath));
            File.WriteAllBytes(legacyPath, reference);
            Reject(() => LoaderForm.SaveImport173.Guard(legacyRoot, false), "Legacy root adopted 1.73");
            string old = Path.Combine(root, "legacy173"), fresh = Path.Combine(root, "new173");
            Directory.CreateDirectory(Path.Combine(fresh, sub));
            Put(fresh, stamp, Gt7Update173.Stamp + "-names171|test");
            Directory.CreateDirectory(Path.Combine(old, sub));
            File.WriteAllBytes(Path.Combine(old, sub, "gt7s173.bin"), reference);
            Put(old, Path.Combine(sub, "milest_173.bin"), "records");
            Put(old, Path.Combine(sub, "workout_history.bin"), "history");
            Check(LoaderForm.SaveImport173.Import(old, fresh) == 3, "Older 1.73 save imported");
            Check(File.ReadAllBytes(Path.Combine(fresh, sub, "gt7save.bin")).SequenceEqual(reference) &&
                File.ReadAllText(Path.Combine(fresh, sub, "milestones.bin")) == "records" &&
                File.ReadAllText(Path.Combine(fresh, sub, "workout_history.bin")) == "history" &&
                File.Exists(Path.Combine(old, sub, "gt7s173.bin")), "Only the legacy copy is renamed");
        }

        static void ManagedSaveChecks(string root)
        {
            string install = Path.Combine(root, "managed");
            string slot = Saves.Slot(install), offline = Saves.Offline(slot);
            string progress = Path.Combine(offline, "gt7save.bin"), old = Path.Combine(offline, "gt7s173.bin");
            string template = Path.Combine(root, "new-records.bin");
            var a = SaveFixture(false);
            var b = SaveFixture(true);
            File.WriteAllBytes(template, b);
            Check(Saves.Inspect(slot) == Kind.Empty, "Expected blank storage");
            Directory.CreateDirectory(offline);
            File.WriteAllBytes(progress, a);
            Put(offline, "milestones.bin", "old-miles");
            Put(offline, "workout_history.bin", "history");
            Put(slot, "download0/APP_DATA/my-photo.jpg", "image");
            Put(slot, "_sd/my-livery/car.dat", "car");
            Put(slot, "download0/APP_DATA/replay/a.rpy", "race");
            Put(install, "Photos/out.jpg", "export");
            string media = Saves.Media(slot, install);
            foreach (string term in new[] { "Liveries 1", "Photos 1", "Replays 1", "SCAPES", "LIVERYIV", "BRCRPLY", "Exported Photos 1" })
                Check(media.Contains(term), "Missing media indicator " + term);
            Check(Saves.Inspect(slot) == Kind.Old171, "Missing 1.71");
            Reject(() => Saves.Change(install, Kind.Old171, null), "Missing template");
            Reject(() => Saves.Change(install, Kind.Old171, progress), "1.71 template accepted");
            Reject(() => Saves.Change(install, Kind.Legacy173, null), "Accepted stale prompt");
            Put(offline, "busy.tmp", "unfinished");
            Reject(() => Saves.Change(install, Kind.Old171, template), "Incomplete save converted");
            File.Delete(Path.Combine(offline, "busy.tmp"));
            string other = Path.Combine(root, "other", GameLayout.TitleId);
            Reject(() => Saves.Change(install, Kind.Old171, template, expectedSlot: other), "Stale folder accepted for conversion");
            Check(!Directory.Exists(Saves.Archive(slot)), "Stale prompt changed storage");
            string manual = Saves.Backup(install);
            Reject(() => Saves.Change(install, Kind.Old171, null, manual, expectedSlot: other), "Stale folder accepted for restore");
            Check(File.ReadAllBytes(progress).SequenceEqual(a), "Stale restore changed progress");
            Check(Saves.Inspect(Saves.Snapshot(manual)) == Kind.Old171, "Invalid manual backup");
            string backup = Saves.Change(install, Kind.Old171, template);
            Check(File.ReadAllBytes(progress).SequenceEqual(Gt7SaveLayout.Upgrade(a, b)), "In-place 1.73 payload");
            Check(File.ReadAllBytes(Path.Combine(Saves.Offline(Saves.Snapshot(backup)), "gt7save.bin")).SequenceEqual(a), "Backup changed");
            Check(Saves.Media(slot, install) == media, "Media changed");
            Check(File.ReadAllText(Path.Combine(slot, "download0/APP_DATA/replay/a.rpy")) == "race", "Replay lost");
            Check(File.ReadAllText(Path.Combine(slot, "_sd/my-livery/car.dat")) == "car", "Livery lost");
            Check(File.ReadAllText(Path.Combine(slot, "download0/APP_DATA/my-photo.jpg")) == "image", "Photo lost");
            Saves.Guard(install, true);
            Reject(() => Saves.Guard(install, false), "1.71 used active 1.73 save");
            Reject(() => Saves.Change(install, Kind.Current173, null), "Repeated migration");
            Put(slot, "download0/after.bin", "new");
            string reverse = Saves.Change(install, Kind.Current173, null, backup);
            Check(File.ReadAllBytes(progress).SequenceEqual(a) && !File.Exists(Path.Combine(slot, "download0/after.bin")), "Rollback failed");
            Check(File.ReadAllText(Path.Combine(Saves.Snapshot(reverse), "download0/after.bin")) == "new", "Newer progress lost");
            Check(File.ReadAllText(Path.Combine(install, "Photos/out.jpg")) == "export", "Export changed");
            Put(Saves.Snapshot(reverse), "download0/after.bin", "bad");
            Reject(() => Saves.Change(install, Kind.Old171, null, reverse), "Damaged backup accepted");
            Check(File.ReadAllBytes(progress).SequenceEqual(a), "Tampering changed the live save");

            // Failure after the directory move must restore the original and release the marker.
            var incompatible = (byte[])b.Clone();
            incompatible[4] = 1;
            File.WriteAllBytes(template, incompatible);
            Reject(() => Saves.Change(install, Kind.Old171, template), "Incompatible metadata");
            Check(Saves.Slot(install) == slot && File.ReadAllBytes(progress).SequenceEqual(a), "Failed conversion lost source");
            File.WriteAllBytes(template, b);
            File.WriteAllBytes(old, b);
            Put(offline, "milest_173.bin", "new-miles");
            Saves.Guard(install, false);
            Check(Saves.Inspect(slot) == Kind.Mixed, "Two saves were not detected");
            string mixed = Saves.Change(install, Kind.Mixed, null);
            Check(File.ReadAllBytes(progress).SequenceEqual(b) && !File.Exists(old) &&
                File.ReadAllText(Path.Combine(offline, "milestones.bin")) == "new-miles", "Older 1.73 not selected");
            Saves.Change(install, Kind.Current173, null, mixed);
            Check(Saves.Inspect(slot) == Kind.Mixed, "Mixed rollback lost one save");
            Saves.Guard(install, false);
            Check(File.ReadAllBytes(progress).SequenceEqual(a) && File.ReadAllBytes(old).SequenceEqual(b) &&
                  File.ReadAllText(Path.Combine(offline, "milestones.bin")) == "old-miles" &&
                  File.ReadAllText(Path.Combine(offline, "milest_173.bin")) == "new-miles",
                  "Restoring a #380 folder must recover both progress and milestone pairs");
            Saves.Change(install, Kind.Mixed, template, null, true);
            Check(!File.Exists(old) && File.ReadAllText(Path.Combine(offline, "milestones.bin")) == "old-miles" &&
                File.ReadAllBytes(progress).SequenceEqual(Gt7SaveLayout.Upgrade(a, b)), "Wrong 1.71 garage chosen");
            File.Move(progress, old);
            File.Move(Path.Combine(offline, "milestones.bin"), Path.Combine(offline, "milest_173.bin"));
            Saves.Guard(install, false);
            Check(Saves.Inspect(slot) == Kind.Legacy173, "Legacy detection failed");
            string legacy = Saves.Change(install, Kind.Legacy173, null);
            Check(File.Exists(Path.Combine(Saves.Offline(Saves.Snapshot(legacy)), "gt7s173.bin")), "Legacy backup absent");
            Check(Saves.Inspect(slot) == Kind.Current173 && !File.Exists(old), "Legacy rename failed");
            Check(File.ReadAllText(Path.Combine(offline, "workout_history.bin")) == "history", "Ancillary file lost");
            File.WriteAllBytes(old, b);
            Check(Saves.Inspect(slot) == Kind.Both173, "Conflict with 1.73");
            Saves.Change(install, Kind.Both173, null, null, true);
            Check(!File.Exists(old) && File.ReadAllBytes(progress).SequenceEqual(Gt7SaveLayout.Upgrade(a, b)), "Wrong 1.73 selected");
            File.WriteAllBytes(old, a);
            Reject(() => Saves.Inspect(slot), "Misnamed 1.71 accepted");
            File.Delete(old);
            File.WriteAllText(slot + ".switching", "interrupted");
            Reject(() => Saves.Guard(install, true), "Started during incomplete swap");
            Reject(() => Saves.Guard(install, false), "1.71 started during incomplete swap");
            File.Delete(slot + ".switching");
            File.WriteAllText(progress, "unrecognized");
            Check(Saves.ArchiveKind(slot) == Kind.Unknown, "Unknown active data prevents rollback");
            Reject(() => Saves.Change(install, Kind.Unknown, template), "Converted an unknown save");
            string unknown = Saves.Change(install, Kind.Unknown, null, backup);
            Check(File.ReadAllBytes(progress).SequenceEqual(a), "Failed to recover from an unknown active save");
            Check(File.ReadAllText(Path.Combine(Saves.Offline(Path.Combine(unknown, GameLayout.TitleId)), "gt7save.bin")) == "unrecognized",
                "Unknown active data was lost");
            Reject(() => Saves.Snapshot(unknown), "Unrecognized data offered for automatic restore");
            Saves.Change(install, Kind.Old171, template);
            if (Environment.OSVersion.Platform == PlatformID.Win32NT &&
                new DriveInfo(Path.GetPathRoot(slot)).DriveFormat == "NTFS")
            {
                string custom = Path.Combine(root, "custom saves");
                Directory.CreateDirectory(custom);
                Reject(() => Saves.Relocate(install, Path.Combine(install, "temp")), "Custom save under the runtime");
                Reject(() => Saves.Relocate(install, custom, other), "Stale source accepted for relocation");
                Saves.Relocate(install, custom, slot);
                Check(Saves.Slot(install) == Path.Combine(custom, GameLayout.TitleId) && File.Exists(progress), "Custom save directory");
                Saves.Guard(install, true);
                Saves.Change(install, Kind.Current173, null, backup);
                Saves.Guard(install, false);
                Check(File.ReadAllBytes(progress).SequenceEqual(a), "Rollback on custom storage");
                Saves.Relocate(install, null);
                Check(Saves.Slot(install) == slot && File.ReadAllBytes(progress).SequenceEqual(a), "Default storage not restored");
            }
        }

        static void OfflineChecks(string root)
        {
            string xml = Path.Combine(root, "offline.xml");
            Put(root, "offline.xml", PatchXml(GameLayout.TitleId, OfflinePatch.GroupName,
                "<Line Type=\"bytes\" Address=\"0x400180\" Value=\"c3c3c3c3\"/><Line Type=\"bytes\" Address=\"0x00410300\" Value=\"0102\"/>"));
            var patch = OfflinePatch.Load(xml);
            Check(patch.Writes.Count == 2 && patch.Writes[0].Key == 0x180 && patch.Writes[1].Key == 0x10300, "Offline mode lines (and only them) read");
            Put(root, "offline.xml", PatchXml("CUSA03220", OfflinePatch.GroupName, "<Line Type=\"bytes\" Address=\"0x400180\" Value=\"c3\"/>"));
            Reject(() => OfflinePatch.Load(xml), "Patch for another game accepted");
            Put(root, "offline.xml", PatchXml(GameLayout.TitleId, "Debug Settings", "<Line Type=\"bytes\" Address=\"0x400180\" Value=\"c3\"/>"));
            Reject(() => OfflinePatch.Load(xml), "File without an Offline mode group accepted");
            Put(root, "offline.xml", PatchXml(GameLayout.TitleId, OfflinePatch.GroupName, "<Line Type=\"utf8\" Address=\"0x400180\" Value=\"c3\"/>"));
            Reject(() => OfflinePatch.Load(xml), "Unsupported line type accepted");
            Put(root, "offline.xml", PatchXml(GameLayout.TitleId, OfflinePatch.GroupName,
                "<Line Type=\"bytes\" Address=\"0x400180\" Value=\"c3c3\"/><Line Type=\"bytes\" Address=\"0x400181\" Value=\"90\"/>"));
            Reject(() => OfflinePatch.Load(xml), "Conflicting lines accepted");
            Reject(() => patch.ExtendLayout(new byte[64]), "Unverified executable extended");

            // Code with padding up to the next segment grows in place; data with uninitialized memory
            // moves to the end of the file with its TLS header.
            var elf = new byte[0x2080];
            new byte[] { 0x7f, (byte)'E', (byte)'L', (byte)'F', 2, 1 }.CopyTo(elf, 0);
            BitConverter.GetBytes(64L).CopyTo(elf, 0x20);
            BitConverter.GetBytes((ushort)56).CopyTo(elf, 0x36);
            BitConverter.GetBytes((ushort)3).CopyTo(elf, 0x38);
            Header(elf, 0, 1, 0x1000, 0, 0x100, 0x100, 0x1000);
            Header(elf, 1, 1, 0x2000, 0x10000, 0x80, 0x200, 0x1000);
            Header(elf, 2, 7, 0x2040, 0x10040, 0x10, 0x20, 0x10);
            for (int i = 0; i < 0x80; i++) elf[0x2000 + i] = (byte)(i + 1);
            var layout = OfflinePatch.Extend(elf, patch.Writes);
            Check(Field(layout, 0, 8) == 0x1000 && Field(layout, 0, 32) == 0x184 && Field(layout, 0, 40) == 0x184, "Code segment extended in place");
            Check(Field(layout, 1, 8) == 0x3000 && Field(layout, 1, 32) == 0x302 && Field(layout, 1, 40) == 0x302 && layout.Length == 0x3302, "Data segment moved and extended");
            Check(Field(layout, 2, 8) == 0x3040 && layout[0x3000] == 1 && layout[0x307f] == 0x80 && layout[0x3080] == 0, "Data and TLS header moved");
            Check(elf.SequenceEqual(OfflinePatch.Extend(elf, new System.Collections.Generic.List<System.Collections.Generic.KeyValuePair<long, byte[]>>())), "Layout changed without patch lines");

            // A converted program: .elf0 holds guest address 0 at RVA 0x10000, .reloc a 64-bit
            // relocation overlapping the patch line and one that does not.
            var image = new byte[0x800];
            BitConverter.GetBytes(0x80).CopyTo(image, 0x3c);
            BitConverter.GetBytes(0x4550).CopyTo(image, 0x80);
            BitConverter.GetBytes((ushort)2).CopyTo(image, 0x86);
            BitConverter.GetBytes((ushort)240).CopyTo(image, 0x94);
            BitConverter.GetBytes((ushort)0x20b).CopyTo(image, 0x98);
            BitConverter.GetBytes(16).CopyTo(image, 0x98 + 108);
            BitConverter.GetBytes(0x20000).CopyTo(image, 0x98 + 112 + 40);
            BitConverter.GetBytes(12).CopyTo(image, 0x98 + 112 + 44);
            int table = 0x98 + 240;
            foreach (var section in new[] { new object[] { ".elf0", 0x10000, 0x200, 0x400 }, new object[] { ".reloc", 0x20000, 0x200, 0x600 } })
            {
                Encoding.ASCII.GetBytes((string)section[0]).CopyTo(image, table);
                BitConverter.GetBytes((int)section[1]).CopyTo(image, table + 12);
                BitConverter.GetBytes((int)section[2]).CopyTo(image, table + 16);
                BitConverter.GetBytes((int)section[3]).CopyTo(image, table + 20);
                table += 40;
            }
            Buffer.BlockCopy(layout, 0x1000, image, 0x400, 0x184);
            BitConverter.GetBytes(0x10000).CopyTo(image, 0x600);
            BitConverter.GetBytes(12).CopyTo(image, 0x604);
            BitConverter.GetBytes((ushort)(0xa000 | 0x17c)).CopyTo(image, 0x608);
            BitConverter.GetBytes((ushort)(0xa000 | 0x170)).CopyTo(image, 0x60a);
            var write = new[] { patch.Writes[0] }.ToList();
            Reject(() => OfflinePatch.Overlay((byte[])image.Clone(), layout, write, true), "Non-executable guest code accepted");
            var mismatch = (byte[])image.Clone();
            mismatch[0x400 + 0x181] ^= 0xff;
            Reject(() => OfflinePatch.Overlay(mismatch, layout, write), "Patch applied over unexpected code");
            Check(OfflinePatch.Overlay(image, layout, write) == 1, "Overlapping relocation disabled");
            Check(BitConverter.ToUInt16(image, 0x608) == 0x17c && BitConverter.ToUInt16(image, 0x60a) == (0xa000 | 0x170), "Only the overlapping relocation disabled");
            Check(image.Skip(0x400 + 0x180).Take(4).All(b => b == 0xc3), "Patch bytes written");
        }
        internal static void TrophyFileChecks(string root)
        {
            Directory.CreateDirectory(root);
            Check(TrophyStore.WriteBuiltinAssets(root) == TrophyStore.BuiltinFiles.Length, "Every built-in trophy file is embedded in the launcher");
            Check(TrophyStore.CupFile(root, 'G') == Path.Combine(TrophyStore.BuiltinDir(root), "gold.png"), "The built-in gold cup is used without a custom one");
            Check(TrophyStore.FontFile(root) == Path.Combine(TrophyStore.BuiltinDir(root), "font.ttf"), "The built-in font is used without a custom one");
            string custom = TrophyStore.EnsureCustomFolder(root);
            Check(File.Exists(Path.Combine(custom, TrophyStore.ReadmeName)), "The custom folder gets its README.txt");
            File.WriteAllText(Path.Combine(custom, "platinum.wav"), "x");
            Check(TrophyStore.SoundFile(root, true) == Path.Combine(custom, "platinum.wav"), "A custom sound replaces the built-in one");
            Check(TrophyStore.SoundFile(root, false) == Path.Combine(TrophyStore.BuiltinDir(root), "trophy.wav"), "A sound the custom folder lacks stays built in");
            Check(TrophyStore.TestToastPending(root) == '\0', "No test pop-up by default");
            TrophyStore.SetTestToast(root, 'P');
            Check(TrophyStore.TakeTestToast(root) == 'P' && TrophyStore.TestToastPending(root) == '\0', "The next-play test pop-up shows once");
            string id = "NPWR12345_00";
            Put(Path.Combine(root, "user", "home", "1000", "trophy"), id + ".xml", "<trophyconf/>");
            Check(TrophyStore.UnlockFiles(root, id).Count == 1, "Progress not moved yet is read from user\\home");
            Put(TrophyStore.OldProgressDir(root), id + ".xml", "<trophyconf/>");
            var files = TrophyStore.UnlockFiles(root, id);
            Check(files.Count == 2 && files[0] == Path.Combine(TrophyStore.OldProgressDir(root), id + ".xml"), "Progress in the old _sd\\trophies_progress beats user\\home");
            Put(TrophyStore.ProgressDir(root), id + ".xml", "<trophyconf/>");
            files = TrophyStore.UnlockFiles(root, id);
            Check(files.Count == 3 && files[0] == Path.Combine(TrophyStore.ProgressDir(root), id + ".xml"), "Progress next to the saves in user\\savedata\\<serial>\\_sd comes first");
        }

        internal static void TrophyChecks(string root)
        {
            string id = "NPWR12345_00";
            string conf = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!--Sce-Np-Trophy-Signature: " + new string('A', 300) + "-->\n" +
                          "<trophyconf version=\"1.1\" platform=\"ps4\"><npcommid>" + id + "</npcommid></trophyconf>";
            string trop = "<trophyconf version=\"1.1\"><title-name>Gran Turismo&#174; 7</title-name>" +
                          "<trophy id=\"000\" hidden=\"no\" ttype=\"P\" pid=\"-1\"><name>All of them</name><detail>Every trophy</detail></trophy>" +
                          "<trophy id=\"001\" hidden=\"yes\" ttype=\"G\" pid=\"000\"><name>Secret</name><detail>Hidden one</detail></trophy>" +
                          "<trophy id=\"002\" hidden=\"no\" ttype=\"B\" pid=\"000\"><name>First</name><detail>Bronze one</detail></trophy></trophyconf>";
            Check(TrophyXml.LooksLikeTrophyConf(conf), "TROPCONF with Sony's signature comment accepted (real GT7 layout)");
            Check(!TrophyXml.LooksLikeTrophyConf("\u0012\u00ff\u0034 not xml"), "An encrypted TROPCONF is not taken as extracted");
            var list = TrophyXml.ParseTrophies(trop);
            Check(list.Count == 3 && list[0].Grade == 'P' && list[1].Hidden && list[1].Grade == 'G' && list[2].Name == "First" && list[2].Detail == "Bronze one",
                  "TROP.XML trophies parsed");
            var unlocks = TrophyXml.ParseUnlocks("<trophyconf><trophy id=\"000\" hidden=\"no\" ttype=\"P\" pid=\"-1\" unlockstate=\"false\" timestamp=\"0\">" +
                                                 "<name>x</name></trophy><trophy id=\"002\" ttype=\"B\" unlockstate=\"true\" timestamp=\"1763150400\"></trophy></trophyconf>");
            Check(unlocks.Count == 1 && unlocks.ContainsKey(2) && unlocks[2].HasValue &&
                  unlocks[2].Value.ToUniversalTime() == new DateTime(2025, 11, 14, 20, 0, 0, DateTimeKind.Utc), "Unlock file read (Unix seconds)");
            Check(TrophyXml.Timestamp("1763150400000").Value.ToUniversalTime() == new DateTime(2025, 11, 14, 20, 0, 0, DateTimeKind.Utc), "Unix milliseconds");
            Directory.CreateDirectory(root);
            var layers = new System.Collections.Generic.List<string>();
            Directory.CreateDirectory(Path.Combine(TrophyStore.TrophyDir(root), id));
            bool missing = false;
            try { TrophySet.Load(root, layers); } catch (FileNotFoundException) { missing = true; }
            Check(missing, "A trophy folder without TROPCONF.XML is reported as missing trophy files");
            Put(Path.Combine(TrophyStore.TrophyDir(root), id, "Xml"), "TROPCONF.XML", conf);
            Put(Path.Combine(TrophyStore.TrophyDir(root), id, "Xml"), "TROP.XML", trop);
            var set = TrophySet.Load(root, layers);
            Check(set.NpCommId == id && set.Trophies.Count == 3 && set.TitleName == "Gran Turismo\u00ae 7", "Extracted trophy files read from user\\trophy\\<npCommId>");
        }
        [STAThread]
        static int Main(string[] args)
        {
            // The synthetic dumps go beside the test's launcher folder, never inside it: setup
            // rejects a game or update folder nested in the launcher folder (or the reverse).
            string runtime = AppDomain.CurrentDomain.BaseDirectory;
            string root = Path.Combine(Path.GetFullPath(Path.Combine(runtime, "..")), "rygt7-tests-" + Guid.NewGuid().ToString("N"));
            string baseDir = Path.Combine(root, "base"), update = Path.Combine(root, "update");
            try
            {
                if (args.Length == 2 && args[0] == "--check-profiles")
                {
                    BundledProfiles(args[1]);
                    Console.WriteLine("PASS: " + checks + " bundled GT7 profile checks");
                    return 0;
                }
                Update173Checks(root);
                Nightly173Checks(root);
                SaveGuard171Checks(root);
                SaveLink173Checks(root);
                Console.WriteLine("PASS: GT7 linked saves, migration, rollback and unknown layout warnings");
                SaveImportChecks(root);
                ManagedSaveChecks(root);
                Dump(baseDir);
                var merged = new GameLayout(baseDir, null, runtime);
                Check(merged.Version == "01.00", "Merged version");
                Sfo(update, GameLayout.TitleId, "01.01");
                Put(update, "eboot.bin", "updated executable");
                Put(update, "contents\\gt.idx", "updated index");
                Put(update, "nested\\update.txt", "update-only");
                var separate = new GameLayout(baseDir, update, runtime);
                Check(separate.Version == "01.01", "Update version");
                Check(separate.Get("eboot.bin") == Path.Combine(update, "eboot.bin"), "Updated executable selected");
                Check(separate.Get("contents/gt.idx") == Path.Combine(update, "contents", "gt.idx"), "Updated index selected");
                Check(separate.Get("contents/base-only.dat") != null, "Base contents preserved");
                Check(separate.Get("nested/base.txt") != null && separate.Get("nested/update.txt") != null, "Nested overlay union");
                Check(separate.Get("sce_module/libc.prx") == Path.Combine(baseDir, "sce_module", "libc.prx"), "Module fallback");
                Reject(() => new GameLayout(baseDir, update, baseDir), "Runtime/source overlap allowed");
                Sfo(update, "CUSA03220", "01.69");
                Reject(() => new GameLayout(baseDir, update, runtime), "Wrong game update accepted");
                Sfo(update, GameLayout.TitleId, "00.99");
                Reject(() => new GameLayout(baseDir, update, runtime), "Older update accepted");
                Sfo(update, GameLayout.TitleId, "01.01");
                File.Delete(Path.Combine(update, "eboot.bin"));
                Reject(() => new GameLayout(baseDir, update, runtime), "Incomplete update accepted");
                Put(update, "eboot.bin", "updated executable");
                Put(update, "sce_sys\\param.sfo", "bad metadata");
                Reject(() => new GameLayout(baseDir, update, runtime), "Bad SFO accepted");
                Sfo(update, GameLayout.TitleId, "01.01");
                string converted = Path.Combine(root, "converted");
                Put(converted, "libc.prx", "converted-library");
                // FEAT-GTS-251: what earlier Set ups left: app0 and an app0.previous-* folder full of hard
                // links to the game's files, plus that Set up's converted modules; one real copy.
                string app0 = Path.Combine(runtime, "app0"), older = Path.Combine(runtime, "app0.previous-test-older");
                string withCopy = Path.Combine(runtime, "app0.previous-test-copy");
                foreach (string old in new[] { app0, older, withCopy })
                {
                    if (Directory.Exists(old)) Directory.Delete(old, true);
                    foreach (var pair in separate.Files)
                    {
                        if (pair.Key.Equals("eboot.bin", StringComparison.OrdinalIgnoreCase) ||
                            pair.Key.StartsWith("sce_module\\", StringComparison.OrdinalIgnoreCase)) continue;
                        string link = Path.Combine(old, pair.Key);
                        Directory.CreateDirectory(Path.GetDirectoryName(link));
                        Check(CreateHardLink(link, pair.Value, IntPtr.Zero), "Hard link for the test");
                    }
                    Put(old, "sce_module\\libc.prx", "old-converted-library");
                }
                File.Delete(Path.Combine(withCopy, "contents", "gt.idx"));
                File.Copy(Path.Combine(update, "contents", "gt.idx"), Path.Combine(withCopy, "contents", "gt.idx"));
                using (var form = new LoaderForm(GameKind.GT7, runtime))
                {
                    typeof(LoaderForm).GetMethod("UseGt7GameFolders", BindingFlags.NonPublic | BindingFlags.Instance)
                        .Invoke(form, new object[] { separate, converted, app0 });
                }
                Check(File.ReadAllText(Path.Combine(app0, "sce_module", "libc.prx")) == "converted-library", "Converted module retained");
                Check(Directory.EnumerateFileSystemEntries(app0).Select(Path.GetFileName).SequenceEqual(new[] { "sce_module" }),
                      "app0 holds only the converted modules");
                Check(!Directory.Exists(older), "A previous app0 of links and modules removed");
                Check(Directory.GetDirectories(runtime, "app0.previous-*").Length == 1 && Directory.Exists(withCopy),
                      "Only the previous app0 holding a real copy kept");
                Check(File.ReadAllText(Path.Combine(withCopy, "contents", "gt.idx")) == "updated index", "Real copy kept");
                Check(!File.Exists(Path.Combine(withCopy, "contents", "base-only.dat")) && !Directory.Exists(Path.Combine(withCopy, "nested")),
                      "Links removed beside the copy");
                foreach (var pair in separate.Files)
                    Check(File.Exists(pair.Value), "Game file " + pair.Key + " survives");
                Check(File.ReadAllText(Path.Combine(update, "contents", "gt.idx")) == "updated index", "Update modified");
                Check(File.ReadAllText(Path.Combine(baseDir, "contents", "gt.idx")) == "base:contents\\gt.idx", "Source modified");
                Directory.Delete(withCopy, true);
                // A runtime that can't read the game folders still gets them linked into app0.
                using (var form = new LoaderForm(GameKind.GT7, runtime))
                {
                    typeof(LoaderForm).GetMethod("LinkGameFiles", BindingFlags.NonPublic | BindingFlags.Instance)
                        .Invoke(form, new object[] { separate, converted, app0 });
                }
                Check(File.ReadAllText(Path.Combine(app0, "contents", "gt.idx")) == "updated index", "Linked update");
                Check(File.ReadAllText(Path.Combine(app0, "nested", "base.txt")) == "base:nested\\base.txt", "Linked base fallback");
                Check(File.ReadAllText(Path.Combine(app0, "sce_module", "libc.prx")) == "converted-library", "Converted module retained after linking");
                foreach (string old in Directory.GetDirectories(runtime, "app0.previous-*")) Directory.Delete(old, true);
                // FEAT-GTS-291: with the per-game layout Set up swaps app0\CUSA24769 and keeps the folder it
                // replaced beside app0, never in it.
                string own = App0Layout.Folder(runtime, GameLayout.TitleId);
                Put(own, "sce_module\\libc.prx", "older-converted-library");
                Put(own, "kept.txt", "a real file");
                using (var form = new LoaderForm(GameKind.GT7, runtime))
                {
                    typeof(LoaderForm).GetMethod("UseGt7GameFolders", BindingFlags.NonPublic | BindingFlags.Instance)
                        .Invoke(form, new object[] { separate, converted, own });
                }
                Check(File.ReadAllText(Path.Combine(own, "sce_module", "libc.prx")) == "converted-library", "app0\\CUSA24769 holds the new modules");
                Check(Directory.GetDirectories(app0, "*.previous-*").Length == 0, "Nothing kept inside app0");
                string[] keptOwn = Directory.GetDirectories(runtime, "app0." + GameLayout.TitleId + ".previous-*");
                Check(keptOwn.Length == 1 && File.Exists(Path.Combine(keptOwn[0], "kept.txt")), "The replaced app0\\CUSA24769 kept beside app0");
                Directory.Delete(keptOwn[0], true);
                Directory.Delete(own, true);
                File.Delete(Path.Combine(baseDir, "contents", "gt01.vol"));
                Reject(() => new GameLayout(baseDir, null, runtime), "Missing base volumes accepted");
                Check(!GameLayout.PatchKnownExecutable(new byte[64]), "Unknown executable patched");
                // FIX-RT-147: the update level is the higher of VERSION and APP_VER (RyGT #259).
                Func<string, string, System.Collections.Generic.Dictionary<string, string>> sfoValues = (version, appVer) =>
                {
                    var values = new System.Collections.Generic.Dictionary<string, string>();
                    if (version != null) values["VERSION"] = version;
                    if (appVer != null) values["APP_VER"] = appVer;
                    return values;
                };
                Check(GameLayout.UpdateLevel(sfoValues("01.71", "01.00")) == "01.71", "Merged dump: update in VERSION");
                Check(GameLayout.UpdateLevel(sfoValues("01.00", "01.71")) == "01.71", "Update in APP_VER (RyGT #259)");
                Check(GameLayout.UpdateLevel(sfoValues(null, "01.71")) == "01.71", "Only APP_VER");
                Check(GameLayout.UpdateLevel(sfoValues("01.00", "01.00")) == "01.00", "Unpatched game");
                Check(GameLayout.UpdateLevel(sfoValues(null, null)) == null, "No update level");
                OfflineChecks(root);
                if (args.Length == 2)
                {
                    byte[] elf = File.ReadAllBytes(args[0]);
                    Check(GameLayout.PatchKnownExecutable(elf), "Known GT7 ELF not recognized");
                    Check(elf.SequenceEqual(File.ReadAllBytes(args[1])), "Conversion fix differs from verified ELF");
                }
                // --offline <patch XML> <ELF after the conversion fix> <expected extended ELF>
                //           <GT7.exe converted from it> <expected patched GT7.exe>
                if (args.Length == 6 && args[0] == "--offline")
                {
                    var patch = OfflinePatch.Load(args[1]);
                    byte[] layout = patch.ExtendLayout(File.ReadAllBytes(args[2]));
                    Check(layout.SequenceEqual(File.ReadAllBytes(args[3])), "Extended layout differs from the verified ELF");
                    byte[] image = File.ReadAllBytes(args[4]);
                    OfflinePatch.Overlay(image, layout, patch.Writes);
                    Check(image.SequenceEqual(File.ReadAllBytes(args[5])), "Offline mode patch differs from the verified GT7.exe");
                }
                // FEAT-GT7-181: the renderer's switch names, and the DLSS texture detail's variables.
                Func<string, byte[]> bytes = text => System.Text.Encoding.ASCII.GetBytes(text);
                Check(LoaderForm.NamesSwitch(bytes("xx\0RYGT_A\0yy"), "RYGT_A"), "A switch name inside the file is found");
                Check(LoaderForm.NamesSwitch(bytes("RYGT_A\0"), "RYGT_A"), "A switch name at the start of the file is found");
                Check(!LoaderForm.NamesSwitch(bytes("xx\0RYGT_A"), "RYGT_A"), "A name cut at the end of the file is not a switch");
                Check(!LoaderForm.NamesSwitch(bytes("\0RYGT_AB\0"), "RYGT_A"), "The start of a longer name is not that switch");
                Check(!LoaderForm.NamesSwitch(bytes("\0XRYGT_A\0"), "RYGT_A"), "The end of a longer name is not that switch");
                Check(!LoaderForm.NamesSwitch(new byte[0], "RYGT_A"), "An empty file names no switch");
                string detailBias, detailExtra;
                LoaderForm.DlssDetailVariables("full", out detailBias, out detailExtra);
                Check(detailBias == null && detailExtra == null, "DLSS texture detail Full sets no variable");
                LoaderForm.DlssDetailVariables(null, out detailBias, out detailExtra);
                Check(detailBias == null && detailExtra == null, "A missing DLSS texture detail sets no variable");
                LoaderForm.DlssDetailVariables("Reduced", out detailBias, out detailExtra);
                Check(detailBias == null && detailExtra == null, "An unknown DLSS texture detail is Full, as the page shows it");
                LoaderForm.DlssDetailVariables("reduced", out detailBias, out detailExtra);
                Check(detailBias == "1" && detailExtra == "0", "DLSS texture detail Reduced: the bias without its extra level");
                LoaderForm.DlssDetailVariables("off", out detailBias, out detailExtra);
                Check(detailBias == "0" && detailExtra == null, "DLSS texture detail Off: no bias");
                TrophyChecks(Path.Combine(root, "trophy-extracted"));
                TrophyFileChecks(Path.Combine(root, "trophy-files"));
                Console.WriteLine("PASS: " + checks + " GT7 setup checks");
                return 0;
            }
            catch (Exception e) { Console.Error.WriteLine(e); return 1; }
            // Test files remain under the temporary folder for inspection; never remove game dumps.
        }
    }
}
