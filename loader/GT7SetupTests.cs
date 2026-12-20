// GT7 setup regression checks (from ryGT7, FEAT-GTS-290). Built with test-launcher.cmd; uses synthetic dumps beside its folder.
// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Text;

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
        static void Update173Checks(string root)
        {
            var values = new System.Collections.Generic.Dictionary<string, string>();
            Check(GameLayout.UpdateLevel(values) == null, "Missing version");
            values["VERSION"] = "01.71";
            values["APP_VER"] = "01.00";
            Check(!Gt7Update173.Candidate(GameLayout.UpdateLevel(values)), "Standard 1.71 path");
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
                Update173Checks(root);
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
