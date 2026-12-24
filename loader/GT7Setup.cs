// GT7 setup: validates the player's dump and overlays separate updates file by file.
// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Xml;

namespace RyGT
{
    // FEAT-GT7-275: check the Windows module without loading it. The guest also opens it via /app0.
    internal static class MozaModule
    {
        internal const string Name = "libMozaSDK-PS4.prx";
        static readonly string[] Required = {
            "+XRGP7Uu5Vk", "+bin7nCzMNU", "0lGk4IlCuqY", "1OQQb0igwTQ", "1m48DDt5fHo",
            "6eHA0kZqHbg", "7AtU0RIyC4M", "AId08nFoC8U", "CrRzNITH7lE", "D11ccm5hcng",
            "D1MXMJw+QbA", "GYC2vqyLwvw", "LV3fdYIqRw4", "MGE6xdAIBkU", "NX0040hWU1o",
            "OsQ-8K8PcV4", "QXd5QsGfhbM", "RFE8w0JXToI", "RSnsd3mKffE", "S-UzQwKrHI8",
            "SANTFgJzOaU", "WS1yxSOr3Qc", "XVSHybf8TFQ", "XaXh6xNWCmc", "bTe2P0yZi6g",
            "d1U8ykcY3tg", "f0mPPtDYvrg", "itxqBoPGcS8", "jV2YGoK80tQ", "kCisyrvhCEw",
            "kEkXWTBOzbI", "kNaHX8ZApOc", "kRwlBuMfAXg", "kyKOqzPkQDA", "mXNthcfsxQo",
            "mvMzjgp1bto", "orJl-aX4XkU", "pckXyjlibxY", "r07kleKF+mg", "r1DWWRb2V4U",
            "rFhYtMY5g4E", "t+PsixMYrJ8", "u8jgSER6nFE", "yOrZ44R2fOA",
        };

        // Resolve only file-backed portions of a PE32+ export directory, not its import strings.
        internal static int Count(byte[] image)
        {
            if (image == null || image.Length < 256 || image[0] != 'M' || image[1] != 'Z') return 0;
            int nt = BitConverter.ToInt32(image,60);
            if (nt < 64 || nt > image.Length - 144 || BitConverter.ToUInt32(image,nt) != 0x4550 ||
                BitConverter.ToUInt16(image,nt+4) != 0x8664 || BitConverter.ToUInt16(image,nt+24) != 0x20b ||
                (BitConverter.ToUInt16(image,nt+22) & 0x2000) == 0) return 0;
            int n = BitConverter.ToUInt16(image,nt+6), opt = BitConverter.ToUInt16(image,nt+20);
            if (opt < 120 || opt > image.Length - nt - 24 || BitConverter.ToUInt32(image,nt+132) < 1) return 0;
            int tab = nt + 24 + opt;
            if (n < 1 || n > 96 || n > (image.Length - tab)/40) return 0;
            Func<uint,int,int> off = (rva, length) =>
            {
                for (int i = 0; i < n; ++i)
                {
                    int h = tab + 40*i;
                    long delta = (long)rva - BitConverter.ToUInt32(image,h+12);
                    if (delta < 0 || delta + length > BitConverter.ToUInt32(image,h+16)) continue;
                    long at = BitConverter.ToUInt32(image,h+20) + delta;
                    if (at > 0 && at + length <= image.Length) return (int)at;
                }
                return -1;
            };
            int dir = off(BitConverter.ToUInt32(image,nt+136),40);
            if (dir < 0 || BitConverter.ToUInt32(image,nt+140) < 40) return 0;
            int count = BitConverter.ToInt32(image,dir+24), funcs = BitConverter.ToInt32(image,dir+20);
            if (count < 1 || count > 65536 || funcs < 1 || funcs > 65536) return 0;
            int strings = off(BitConverter.ToUInt32(image,dir+32),count*4);
            int indexes = off(BitConverter.ToUInt32(image,dir+36),count*2);
            int ptrs = off(BitConverter.ToUInt32(image,dir+28),funcs*4);
            if (strings < 0 || indexes < 0 || ptrs < 0) return 0;
            var names = new HashSet<string>(StringComparer.Ordinal);
            for (int i = 0; i < count; ++i)
            {
                int at = off(BitConverter.ToUInt32(image,strings+4*i),12);
                if (at < 0 || image[at+11] != 0) continue;
                int ordinal = BitConverter.ToUInt16(image,indexes+2*i);
                if (ordinal >= funcs || off(BitConverter.ToUInt32(image,ptrs+4*ordinal),1)<0) continue;
                names.Add(Encoding.ASCII.GetString(image,at,11));
            }
            return Required.Count(names.Contains);
        }

        internal static bool Complete(string path)
        {
            return File.Exists(path) && new FileInfo(path).Length <= 64L*1024*1024 &&
                   Count(File.ReadAllBytes(path)) == Required.Length;
        }

        internal static void Check(string root)
        {
            string path = Path.Combine(root,"libs",Name);
            if (!Complete(path))
                throw new InvalidDataException("GT7 1.73 cannot load all 44 MOZA functions. Install the matching RyGT runtime with the Windows MOZA placeholder.");
        }

        // Startup imports resolve against libs. The later /app0 request goes through
        // AppOverlay instead, so supply the same host library in the top layer.
        // Do not write through an old hardlink, junction or symlink to a PS4 file.
        internal static void Stage(string root, string top)
        {
            Check(root);
            var source = Path.Combine(root,"libs",Name);
            var dest = Path.Combine(top,Name);
            if (!Directory.Exists(Path.Combine(top,"sce_module")) ||
                (File.GetAttributes(top) & FileAttributes.ReparsePoint) != 0 ||
                (File.GetAttributes(Directory.GetParent(Path.GetFullPath(top)).FullName) & FileAttributes.ReparsePoint) != 0)
                throw new InvalidDataException("Check the local RyGT app0 folder and run Set up GT7.");
            var bytes = File.ReadAllBytes(source);
            if (Count(bytes)!=Required.Length) throw new InvalidDataException("The Windows MOZA library changed during setup.");
            string hash = GameLayout.Sha256(bytes);
            // FEAT-GT7-312: replace only a previously staged Windows placeholder.
            bool refresh = File.Exists(dest);
            if (refresh)
            {
                if ((File.GetAttributes(dest) & FileAttributes.ReparsePoint) != 0 || !Complete(dest))
                    throw new InvalidDataException("Unexpected MOZA file in app0. Run Set up GT7 again.");
                if (GameLayout.Sha256(File.ReadAllBytes(dest)) == hash) return;
            }
            string temp = dest + ".new-" + Guid.NewGuid().ToString("N");
            try
            {
                using (var s = new FileStream(temp,FileMode.CreateNew,FileAccess.Write,FileShare.None)) s.Write(bytes,0,bytes.Length);
                if (GameLayout.Sha256(File.ReadAllBytes(temp))!=hash) throw new IOException("MOZA layer copy failed.");
                if (refresh) File.Replace(temp, dest, null);
                else File.Move(temp, dest);
            }
            finally { if (File.Exists(temp)) File.Delete(temp); }
        }
    }

    internal sealed class GameLayout
    {
        public const string TitleId = "CUSA24769";
        // FEAT-GT7-315, FEAT-GT7-319: the European edition, set up with the same updates and patches as the US one.
        // GT7's folders, saves, settings and patch files keep the name TitleId whichever edition is set up.
        public const string EuropeanTitleId = "CUSA24767";
        internal static bool IsTitle(string id) { return id == TitleId || id == EuropeanTitleId; }
        /// The dump's own title ID, TitleId or EuropeanTitleId.
        public readonly string Edition;
        public readonly Dictionary<string, string> Files = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        public readonly string Version;
        public string Get(string relative)
        {
            string path;
            return Files.TryGetValue(relative.Replace('/', '\\'), out path) ? path : null;
        }

        public GameLayout(string baseFolder, string updateFolder, string runtime)
        {
            ValidateSource(baseFolder, runtime);
            var baseSfo = ReadSfo(Path.Combine(baseFolder, "sce_sys", "param.sfo"));
            ValidateTitle(baseSfo, "Base game");
            Edition = Value(baseSfo, "TITLE_ID");
            if (!File.Exists(Path.Combine(baseFolder, "eboot.bin")) ||
                !Directory.Exists(Path.Combine(baseFolder, "contents")) ||
                !Directory.EnumerateFiles(Path.Combine(baseFolder, "contents"), "*.vol").Any())
                throw new InvalidDataException("Select the complete base game: eboot.bin, sce_sys, and contents with the gt*.vol archives.");
            AddFiles(baseFolder, "");
            if (!string.IsNullOrWhiteSpace(updateFolder))
            {
                ValidateSource(updateFolder, runtime);
                var updateSfo = ReadSfo(Path.Combine(updateFolder, "sce_sys", "param.sfo"));
                ValidateTitle(updateSfo, "Update");
                if (Value(updateSfo, "TITLE_ID") != Edition)
                    throw new InvalidDataException("The base game is " + Edition + " and the update " + Value(updateSfo, "TITLE_ID") + ". Select both from the same edition.");
                if (!File.Exists(Path.Combine(updateFolder, "eboot.bin")))
                    throw new InvalidDataException("The update folder needs its decrypted eboot.bin.");
                Version baseVersion, updateVersion;
                if (System.Version.TryParse(Value(baseSfo, "APP_VER"), out baseVersion) &&
                    System.Version.TryParse(Value(updateSfo, "APP_VER"), out updateVersion) && updateVersion < baseVersion)
                    throw new InvalidDataException("The selected update is older than the base/merged game.");
                AddFiles(updateFolder, "");
            }
            foreach (string required in new[] { "eboot.bin", "contents\\gt.idx", "sce_module\\libc.prx", "sce_module\\libSceFios2.prx" })
                if (Get(required) == null) throw new InvalidDataException("The selected game and update are missing " + required + ".");
            if (!Files.Keys.Any(p => p.StartsWith("contents\\", StringComparison.OrdinalIgnoreCase) && p.EndsWith(".vol", StringComparison.OrdinalIgnoreCase)))
                throw new InvalidDataException("The base game needs its contents folder with the gt*.vol archives.");
            var sfo = ReadSfo(Get("sce_sys\\param.sfo"));
            Version = Value(sfo, "APP_VER");
            Update = UpdateLevel(sfo);
        }

        /// FIX-RT-147: the update level is the higher of the sfo's VERSION and APP_VER. A merged dump keeps
        /// APP_VER 01.00 and has the update in VERSION (FIX-RT-034); other dumps have it the other way
        /// round (RyGT #259). Null when neither says.
        public static string UpdateLevel(Dictionary<string, string> sfo)
        {
            string best = null;
            Version bestVersion = null;
            foreach (string key in new[] { "VERSION", "APP_VER" })
            {
                string value = Value(sfo, key).Trim();
                if (value == "unknown" || value.Length == 0) continue;
                Version parsed;
                if (!System.Version.TryParse(value, out parsed)) { if (best == null) best = value; continue; }
                if (bestVersion == null || parsed > bestVersion) { best = value; bestVersion = parsed; }
            }
            return best;
        }

        public const string RequiredUpdate = "01.71";

        public readonly string Update;

        static string Value(Dictionary<string, string> values, string key)
        { string value; return values.TryGetValue(key, out value) ? value : "unknown"; }

        /// What the Game page says under GT7's folders: the edition and update found in them, or what is
        /// wrong. Null while no game is selected. Set up makes the full checks.
        internal static string Describe(string baseFolder, string updateFolder, out bool usable)
        {
            usable = false;
            if (String.IsNullOrWhiteSpace(baseFolder)) return null;
            try
            {
                Dictionary<string, string> sfo = null;
                string title = null;
                foreach (string folder in new[] { baseFolder, updateFolder })
                {
                    if (String.IsNullOrWhiteSpace(folder)) continue;
                    string file = Path.Combine(folder, "sce_sys", "param.sfo");
                    if (!File.Exists(file)) return "Not a game dump: sce_sys\\param.sfo is missing in " + folder + ".";
                    sfo = ReadSfo(file);
                    string id = Value(sfo, "TITLE_ID");
                    if (!IsTitle(id)) return "Not a supported Gran Turismo 7: " + folder + " has title ID " + id + ".";
                    if (title != null && id != title)
                        return "The base game is " + title + " and the update " + id + ". Select both from the same edition.";
                    title = id;
                }
                string level = UpdateLevel(sfo);
                bool newer = Gt7Update173.Candidate(level);
                string update = newer ? "1.73" : level == null ? null : level.TrimStart('0');
                usable = newer || update == "1.71";
                return "Found: " + (title == TitleId ? "US" : "Europe") + " (" + title + "), " +
                       (update == null ? "unknown update" : "update " + update) + (usable ? "." : ". This version is not supported.");
            }
            catch (Exception e)
            {
                if (!(e is IOException || e is InvalidDataException || e is UnauthorizedAccessException ||
                      e is ArgumentException || e is NotSupportedException)) throw;
                return "The selected folder can't be read: " + e.Message;
            }
        }

        static void ValidateTitle(Dictionary<string, string> sfo, string label)
        {
            if (!IsTitle(Value(sfo, "TITLE_ID")))
                throw new InvalidDataException(label + " must be Gran Turismo 7 (" + TitleId + " or " + EuropeanTitleId + "), but its title ID is " + Value(sfo, "TITLE_ID") + ".");
        }

        static void ValidateSource(string source, string runtime)
        {
            if (string.IsNullOrWhiteSpace(source) || !Directory.Exists(source))
                throw new DirectoryNotFoundException("Pick the extracted game/update folder containing eboot.bin and sce_sys.");
            string a = Path.GetFullPath(source).TrimEnd('\\', '/') + Path.DirectorySeparatorChar;
            string b = Path.GetFullPath(runtime).TrimEnd('\\', '/') + Path.DirectorySeparatorChar;
            if (a.StartsWith(b, StringComparison.OrdinalIgnoreCase) || b.StartsWith(a, StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("Keep the launcher folder separate from the source game and update folders.");
        }

        void AddFiles(string root, string relative)
        {
            string folder = Path.Combine(root, relative);
            foreach (string file in Directory.GetFiles(folder))
                Files[Path.Combine(relative, Path.GetFileName(file))] = file;
            foreach (string child in Directory.GetDirectories(folder))
            {
                // Dumps should be ordinary folders; do not follow cycles or external junctions.
                if ((File.GetAttributes(child) & FileAttributes.ReparsePoint) != 0)
                    throw new InvalidDataException("Game dump folders must not contain junctions or symbolic links: " + child);
                AddFiles(root, Path.Combine(relative, Path.GetFileName(child)));
            }
        }

        internal static Dictionary<string, string> ReadSfo(string path)
        {
            byte[] data = File.ReadAllBytes(path);
            var result = new Dictionary<string, string>();
            if (data.Length < 20 || BitConverter.ToUInt32(data, 0) != 0x46535000)
                throw new InvalidDataException("Invalid sce_sys\\param.sfo: " + path);
            uint keys = BitConverter.ToUInt32(data, 8), values = BitConverter.ToUInt32(data, 12), count = BitConverter.ToUInt32(data, 16);
            if (count > (data.Length - 20) / 16 || keys > data.Length || values > data.Length)
                throw new InvalidDataException("Truncated param.sfo: " + path);
            for (int i = 0; i < count; i++)
            {
                int entry = 20 + i * 16;
                long keyAt = (long)keys + BitConverter.ToUInt16(data, entry);
                long valueAt = (long)values + BitConverter.ToUInt32(data, entry + 12);
                uint length = BitConverter.ToUInt32(data, entry + 4);
                if (keyAt >= data.Length || valueAt + length > data.Length)
                    throw new InvalidDataException("Invalid param.sfo entry: " + path);
                int end = Array.IndexOf(data, (byte)0, (int)keyAt);
                if (end < 0) throw new InvalidDataException("Unterminated param.sfo key.");
                string key = Encoding.UTF8.GetString(data, (int)keyAt, end - (int)keyAt);
                if (BitConverter.ToUInt16(data, entry + 2) == 0x204)
                    result[key] = Encoding.UTF8.GetString(data, (int)valueAt, (int)length).TrimEnd('\0');
            }
            return result;
        }

        internal static bool PatchKnownExecutable(byte[] elf)
        {
            // Only the tested CUSA24769 1.00 ELF. Other updates must never receive these offsets.
            if (Sha256(elf) != "938D2C720D2036E451D66AC474ECF21386D4E5AE5A50E60FF4F3647BC326BDFA") return false;
            // Two FDEs include four bytes of the following instruction; the converter needs the
            // actual instruction boundary. These are file offsets in this exact ELF fingerprint.
            int ph = checked((int)BitConverter.ToUInt64(elf, 0x20));
            int count = BitConverter.ToUInt16(elf, 0x38);
            foreach (long[] fix in new[] { new long[] { 0x4d4575c, 0x1fe }, new long[] { 0x4d4578c, 0x200 } })
            {
                bool done = false;
                for (int i = 0; i < count; i++)
                {
                    int at = ph + i * 56;
                    long va = (long)BitConverter.ToUInt64(elf, at + 16), size = (long)BitConverter.ToUInt64(elf, at + 32);
                    if (fix[0] < va || fix[0] + 16 > va + size) continue;
                    int offset = checked((int)((long)BitConverter.ToUInt64(elf, at + 8) + fix[0] - va + 12));
                    BitConverter.GetBytes((int)fix[1]).CopyTo(elf, offset);
                    done = true;
                    break;
                }
                if (!done) throw new InvalidDataException("Could not locate the known GT7 conversion fix.");
            }
            return true;
        }

        internal static string Sha256(byte[] data)
        {
            using (var sha = SHA256.Create()) return BitConverter.ToString(sha.ComputeHash(data)).Replace("-", "");
        }
    }

    // FEAT-GT7-275: 1.73 has a different segment layout and different guest addresses.
    internal static partial class Gt7Update173
    {
        const string Original = "C9A594AEA8799E6925100B2C60DC6B33886A8C622F2FF594E73B1426E973AA20";
        const string Extended = "F72A350FBF5BEB1E4682440271AA13A9ABC541C23312021B2F6FE9C95B833AD0";
        const string Prepared = "50D1F9446FF9CC68E68B87073E835424F1049370B88DEEDC94349DB59AAF6883";
        // FEAT-GT7-312: verify the local image before choosing the standard save names.
        const string Prepatched = "AF63AE3BD85ED204EA7BDBBFF541551883EB85C0720719C830648B6E13F47973";
        const string Profile = "81BBC63E0BB4C30759127D7017C5FD6EFF8FEB52B18414938E5867B8E49D3B25";
        // FEAT-GT7-315: the European eboot (CUSA24767), with its relro segment made loadable, and prepared. Its
        // segments and the original bytes under the offline profile are the same as CUSA24769's.
        const string EuropeanOriginal = "AC6DBB1222B937D90D76A73614148E37F899FE5B586ED84C4F8F897693C23B26";
        const string EuropeanPrepared = "7912497A72D4E91648178F689B0F37FBB1657F5AE74C29E3BAB8619F861038F8";
        internal const string Stamp = "GT7-01.73-" + Prepared;
        const int Code = 0x4000, Split = 0x5238000, Page = 0x4000, CodeSize = 0x5237540;

        internal static bool Candidate(string update)
        {
            return update == "01.73" || update == "1.73" || update == "13.37";
        }

        internal static bool Selected(string game, string update)
        {
            foreach (string dir in new[] { update, game })
            {
                if (String.IsNullOrWhiteSpace(dir)) continue;
                string path = Path.Combine(dir, "sce_sys", "param.sfo");
                if (!File.Exists(path)) continue;
                var sfo = GameLayout.ReadSfo(path);
                string title;
                if (!sfo.TryGetValue("TITLE_ID", out title) || !GameLayout.IsTitle(title))
                    throw new InvalidDataException("The selected folder is not GT7 (CUSA24769 or CUSA24767).");
                return Candidate(GameLayout.UpdateLevel(sfo));
            }
            return false;
        }

        internal static void NormalizeModule(byte[] elf)
        {
            if (elf.Length >= 64 && Self.IsElf(elf) && elf[4] == 2 && elf[5] == 1 &&
                BitConverter.ToUInt64(elf, 40) == 0 && BitConverter.ToUInt16(elf, 60) == 0)
                elf[62] = elf[63] = 0;
        }

        internal static string FileHash(string path)
        {
            using (var stream = File.OpenRead(path))
            using (var sha = SHA256.Create())
                return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "");
        }

        internal static bool UsesStandardNames(string path)
        {
            return File.Exists(path) && File.ReadAllText(path).StartsWith(Stamp + "-names171|", StringComparison.Ordinal);
        }

        internal static string State(string sourceHash, OfflinePatch profile, string exe)
        {
            return Inputs(sourceHash, profile) + FileHash(exe);
        }

        static string Inputs(string sourceHash, OfflinePatch profile)
        {
            return Stamp + "-names171|" + sourceHash + "|" + profile.Identity() + "|";
        }

        internal static bool Current(string stamp, string game, string update, string folder, string exe)
        {
            if (!stamp.StartsWith(Stamp + "-names171|", StringComparison.Ordinal) || !File.Exists(exe)) return false;
            string source = Path.Combine(String.IsNullOrWhiteSpace(update) ? game : update, "eboot.bin");
            // FIX-GT7-330: only the inputs of the conversion count. The converted executable's own hash stays in the
            // record but is not compared: mods edit that file, and Play replaced them with a new conversion.
            return File.Exists(source) &&
                stamp.StartsWith(Inputs(FileHash(source), OfflinePatch.Load173(folder)), StringComparison.Ordinal);
        }

        internal static byte[] Load(string source, OfflinePatch patch, out string hash, Action<string> log, string folder)
        {
            var bytes = Read173(source);
            hash = GameLayout.Sha256(bytes);
            CheckProfile(patch);
            string indexPath = Path.Combine(folder, IndexName);
            var image = Compatible173(bytes, patch, log, indexPath);
            if (Self.HeaderProblem(image) != null || !Embedded(image, patch))
                throw new InvalidDataException("The prepared GT7 1.73 image does not match the selected profile.");
            if (GameLayout.Sha256(image) == Prepared && NeedsReference(indexPath, log))
                SaveReference(image, indexPath, log);
            return WithStandardNames(image);
        }

        internal static byte[] Prepare(byte[] elf, OfflinePatch patch)
        {
            string hash = GameLayout.Sha256(elf);
            if (hash != Original && hash != Extended && hash != EuropeanOriginal)
                throw new InvalidDataException("The executable is not a verified GT7 1.73 image.");
            if (patch == null || patch.Version != "1.73")
                throw new InvalidDataException("GT7 1.73 needs its matching group in CUSA24769.xml.");
            if (hash != Extended) elf = Grow173(elf);
            else elf = (byte[])elf.Clone();
            NormalizeModule(elf);
            BitConverter.GetBytes((long)CodeSize).CopyTo(elf, 96);
            BitConverter.GetBytes((long)CodeSize).CopyTo(elf, 104);
            foreach (var write in patch.Writes)
            {
                if (write.Key < 0 || write.Key > CodeSize - write.Value.Length)
                    throw new InvalidDataException("A GT7 1.73 patch line is outside the code segment.");
                write.Value.CopyTo(elf, Code + (int)write.Key);
            }
            Verify(elf, patch);
            return elf;
        }

        static void Verify(byte[] elf, OfflinePatch patch)
        {
            string hash = GameLayout.Sha256(elf);
            if ((!ReadyImage(hash) && hash != EuropeanPrepared) || Self.HeaderProblem(elf) != null)
                throw new InvalidDataException("Mismatched GT7 1.73 executable or offline profile.");
            CheckProfile(patch);
            if (!Embedded(elf, patch))
                throw new InvalidDataException("The embedded GT7 1.73 profile differs from the selected one.");
        }

        static byte[] WithStandardNames(byte[] elf)
        {
            Action<int, string, string> rename = (address, before, after) =>
            {
                int offset = Code + address - 0x400000;
                if (before.Length != after.Length || Encoding.ASCII.GetString(elf, offset, before.Length) != before)
                    throw new InvalidDataException("Unexpected GT7 1.73 save layout.");
                Encoding.ASCII.GetBytes(after).CopyTo(elf, offset);
            };
            rename(0x56312c0, "/gt7s173", "/gt7save");
            rename(0x56310d0, "ilest_17", "ilestone");
            rename(0x56310de, "3.bin", "s.bin");
            rename(0x56310fa, "3.tmp", "s.tmp");
            return elf;
        }

        internal static void VerifyOutput(byte[] image, byte[] elf, OfflinePatch patch, string expected)
        {
            if (GameLayout.Sha256(elf) != expected)
                throw new InvalidDataException("GT7 1.73 conversion input changed during Set up.");
            // Verify in memory. A converter relocation must never change these bytes at load time.
            var ranges = new List<KeyValuePair<long, byte[]>>();
            foreach (var edit in patch.Writes)
            {
                for (int offset = 0; offset < edit.Value.Length; )
                {
                    long address = edit.Key + offset;
                    int count = Math.Min(edit.Value.Length - offset, 4096 - (int)(address & 4095));
                    var bytes = new byte[count];
                    Buffer.BlockCopy(elf, Code + (int)address, bytes, 0, count);
                    ranges.Add(new KeyValuePair<long, byte[]>(address, bytes));
                    offset += count;
                }
            }
            if (OfflinePatch.Overlay(image, elf, ranges, true) != 0)
                throw new InvalidDataException("The converter relocated a GT7 1.73 offline routine.");
        }
    }

    // FEAT-GT7-312: match offline records by their names, never by their position.
    internal static class Gt7SaveLayout
    {
        const int Header = 56;
        const int MaxBytes = 128 * 1024 * 1024;
        // The IDs are sparse. A negative ID denotes a record absent from 1.71.
        sealed class Slot
        {
            internal readonly string Name;
            internal readonly int Id171, Id173;

            internal Slot(string name, int id171, int id173)
            {
                Name = name;
                Id171 = id171;
                Id173 = id173;
            }
        }

        static readonly Slot[] Layout = {
            new Slot("BRCRPLY", 0, 0), new Slot("CARCOLIV", 1, 1),
            new Slot("CCNCIV", -1, 3), new Slot("CARDICIV", 4, 6),
            new Slot("CUSSTSIV", 5, 7), new Slot("DATALOGGER", 7, 9),
            new Slot("ETMTIV", 8, 10), new Slot("EVTRECIV", 10, 12),
            new Slot("FMEVTREC", -1, 14), new Slot("FVTDCAL", 12, 15),
            new Slot("GAMECTX", 13, 16), new Slot("GMSTATS", 14, 17),
            new Slot("GARAGE", 16, 19), new Slot("INVITEIV", 17, 20),
            new Slot("GIFTIV", 19, 22), new Slot("LRDTINV", 21, 24),
            new Slot("LRFMINV", -1, 26), new Slot("LRFMEL", -1, 28),
            new Slot("LCLRKG", 23, 29), new Slot("LRTTINV", 24, 30),
            new Slot("MLSTNACV", 26, 32), new Slot("MISC", 27, 33),
            new Slot("OPTION", 28, 34), new Slot("PAINTIV", 29, 35),
            new Slot("PPRECIV", 31, 37), new Slot("PROGRESS", 33, 39),
            new Slot("QSTARCIV", 34, 40), new Slot("QUEST", 37, 43),
            new Slot("RACEASST", 38, 44), new Slot("RESID", 39, 45),
            new Slot("SCAPES", 40, 46), new Slot("STGDBK", 41, 47),
            new Slot("STOCKPIV", 44, 50), new Slot("DRIVERIV", 45, 51),
            new Slot("DRFILEIV", 46, 52), new Slot("LIVERYIV", 48, 54),
            new Slot("STYLEIV", 51, 57), new Slot("VCIV", 53, 59),
            new Slot("WHEELIV", 55, 61), new Slot("BCWLIV", 57, 63),
            new Slot("LCWLIV", 58, 64), new Slot("UCWLIV", 59, 65)
        };

        sealed class Record
        {
            public string Name;
            public int Id, Offset, Size;
        }

        internal static byte[] Read(string path)
        {
            using (var stream = File.OpenRead(path))
            using (var reader = new BinaryReader(stream))
            {
                if (stream.Length < Header || stream.Length > MaxBytes)
                    throw new InvalidDataException("Unexpected GT7 save size.");
                var data = reader.ReadBytes((int)stream.Length);
                if (data.Length != stream.Length) throw new EndOfStreamException();
                return data;
            }
        }

        static List<Record> Records(byte[] data)
        {
            using (var stream = new MemoryStream(data, false)) return Records(stream);
        }

        // On Play, read only the headers. Setup, import and conversion use the same parser.
        static List<Record> Records(Stream stream)
        {
            if (stream.Length < Header || stream.Length > MaxBytes)
                throw new InvalidDataException("Unexpected GT7 save size.");
            var entries = new List<Record>();
            using (var reader = new BinaryReader(stream, Encoding.ASCII, true))
            {
                while (stream.Position < stream.Length)
                {
                    int at = (int)stream.Position;
                    if (stream.Length - at < Header || entries.Count >= Layout.Length)
                        throw new InvalidDataException("Truncated or unknown GT7 save layout.");
                    var header = reader.ReadBytes(Header);
                    if (header.Length != Header) throw new EndOfStreamException();
                    int id = BitConverter.ToInt32(header, 0), length = BitConverter.ToInt32(header, 12);
                    int end = Array.IndexOf(header, (byte)0, 24, 32);
                    if (end <= 24 || length < 0 || length > stream.Length - at - Header)
                        throw new InvalidDataException("Invalid GT7 save record.");
                    string name = Encoding.ASCII.GetString(header, 24, end - 24);
                    entries.Add(new Record { Name = name, Id = id, Offset = at, Size = length + Header });
                    stream.Position += length;
                }
            }
            return entries;
        }

        internal static string[] MediaHeaders(string path)
        {
            using (var stream = File.OpenRead(path))
            {
                var records = Records(stream);
                Is173(records);
                return records.Where(r => r.Size > Header && (r.Name == "LIVERYIV" || r.Name == "STYLEIV" ||
                    r.Name == "SCAPES" || r.Name == "BRCRPLY")).Select(r => r.Name).ToArray();
            }
        }

        static bool Matches(List<Record> rows, bool newer)
        {
            int index = 0;
            foreach (var slot in Layout)
            {
                int id = newer ? slot.Id173 : slot.Id171;
                if (id < 0) continue;
                if (index == rows.Count || rows[index].Id != id || rows[index].Name != slot.Name)
                    return false;
                index++;
            }
            return index == rows.Count;
        }

        static bool Is173(List<Record> rows)
        {
            if (Matches(rows, true)) return true;
            if (Matches(rows, false)) return false;
            throw new InvalidDataException("Unknown GT7 record names or IDs. Keep a backup and check the save version.");
        }

        // A 1.71 launch only needs positive evidence of a 1.73 save. The strict
        // reader below remains mandatory for conversion and import.
        internal static bool Confirmed173(string path)
        {
            if (!File.Exists(path)) return false;
            try
            {
                using (var stream = File.OpenRead(path)) return Matches(Records(stream), true);
            }
            catch (InvalidDataException) { return false; }
            catch (IOException) { return false; }
            catch (UnauthorizedAccessException) { return false; }
            catch (System.Security.SecurityException) { return false; }
        }

        // FEAT-GT7-312: Set up and Play follow links without modifying progress. An unfamiliar
        // layout is inconclusive. Actual I/O and access errors still propagate.
        internal static bool? ProbeForPlay(string path)
        {
            try
            {
                using (var stream = File.OpenRead(path)) return Is173(Records(stream));
            }
            catch (InvalidDataException) { return null; }
        }

        internal static bool Is173(string path)
        {
            if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                throw new InvalidDataException("Select a local save without links.");
            using (var stream = File.OpenRead(path)) return Is173(Records(stream));
        }

        internal static bool NeedsTemplate(byte[] data)
        {
            return !Is173(Records(data));
        }

        internal static byte[] Upgrade(byte[] original, byte[] template)
        {
            var source = Records(original);
            var target = Records(template);
            if (!Matches(source, false) || !Matches(target, true))
                throw new InvalidDataException("Select a 1.71 save and a separate fresh 1.73 gt7save.bin.");
            var byName = source.ToDictionary(x => x.Name);
            using (var output = new MemoryStream())
            {
                foreach (var row in target)
                {
                    Record old;
                    if (byName.TryGetValue(row.Name, out old))
                    {
                        for (int i = 4; i < Header; ++i)
                            if ((i < 12 || i >= 16) && original[old.Offset + i] != template[row.Offset + i])
                                throw new InvalidDataException("Incompatible save metadata for " + row.Name + ".");
                        output.Write(template, row.Offset, 4);
                        output.Write(original, old.Offset + 4, old.Size - 4);
                    }
                    else // Validated layouts guarantee this is a 1.73-only record.
                        output.Write(template, row.Offset, row.Size);
                    if (output.Length > MaxBytes) throw new InvalidDataException("Converted GT7 save is too large.");
                }
                var result = output.ToArray();
                if (!Matches(Records(result), true)) throw new InvalidDataException("Invalid converted GT7 save.");
                return result;
            }
        }
    }

    // The community "Offline mode" patch (ps-patch-system XML, Proper Offline Patch v1.0), which gives
    // the dealerships a local catalog. Releases bundle patches\CUSA24769.xml; only the matching
    // Offline mode group is read, never the file's other groups (DLC unlocks, debug settings). Its
    // addresses are the console's, with the executable at 0x400000, and it is only applied to the
    // verified executable. Its injected code lies past the end of the first and last loadable segments,
    // so those mappings are extended before conversion and the bytes written into the converted program
    // afterwards: the converter never decodes the new code with the game's original function metadata.
    internal sealed class OfflinePatch
    {
        public const string GroupName = "Offline mode";
        // The ELF after unwrapping and the 1.00 conversion fix, the one tested with this patch.
        const string VerifiedElf = "E84B7AB142D2CB71ED11F5FD1F6D2CB8625F5AF7D0B1120C5E897837E429CE09";
        // FEAT-GT7-319: the original executable of 1.71 after unwrapping, from the European edition. The patch is
        // made for the original file. It needs no conversion fix: its unwind data ends at the instructions.
        const string Original171 = "D47222B44A26357C3BEB7841A5C0557D987815F672A5325B7F2D90CA52656415";
        const long ConsoleBase = 0x400000;
        // The converter keeps every loadable segment in a .elfN section at its guest address + 0x10000.
        const long GuestRva = 0x10000;

        public readonly List<KeyValuePair<long, byte[]>> Writes = new List<KeyValuePair<long, byte[]>>();
        public readonly string Version;

        OfflinePatch(string version) { Version = version; }

        const string Group173 = "Offline mode (1.73)";

        static XmlDocument ReadXml(string path)
        {
            var doc = new XmlDocument { XmlResolver = null };
            var settings = new XmlReaderSettings { DtdProcessing = DtdProcessing.Prohibit,
                XmlResolver = null, MaxCharactersInDocument = 1024 * 1024 };
            try { using (var reader = XmlReader.Create(path, settings)) doc.Load(reader); }
            catch (XmlException e)
            {
                throw new InvalidDataException("Invalid GT7 XML in " + path + " at line " + e.LineNumber +
                    ". Restore the combined CUSA24769.xml from this launcher package.", e);
            }
            var ids = doc.SelectNodes("/Patch/TitleID/ID");
            if (ids.Count != 1 || ids[0].InnerText.Trim() != GameLayout.TitleId)
                throw new InvalidDataException(path + " must target " + GameLayout.TitleId + " only.");
            return doc;
        }

        internal static OfflinePatch Load173(string folder)
        {
            string path = Path.Combine(folder, GameLayout.TitleId + ".xml");
            if (!File.Exists(path) || new FileInfo(path).Length > 1024 * 1024)
                throw new InvalidDataException("Restore the bundled GT7 patch file " + path + ".");
            var document = ReadXml(path);
            if (document.SelectSingleNode("/Patch/Metadata[@Name='" + Group173 + "']") == null)
                throw new InvalidDataException("This CUSA24769.xml lacks the 1.73 group. Restore the combined " +
                    "patches/CUSA24769.xml from the same package as this launcher and run Set up again.");
            return Parse(document, Group173, true);
        }

        // FEAT-GT7-312: #380 recorded the hash of its entire 1.71-only file.
        // A new group for another version must not invalidate a working 1.71 setup.
        internal const string Stock171 = "56DCC53005DB8B9ED7C389251FAB95E13E1C771E3E9A0573E7A5218A85BDD836";
        internal static bool Current171(string stamp, string path)
        {
            if (!File.Exists(path)) return stamp == "none";
            if (stamp == Gt7Update173.FileHash(path)) return true;
            bool stock = stamp == "35D20E521BC5447298ED12D073AA2BFD8E7E30F8DCBD9D838D2AF62BECFE0C92";
            if (!stock && !stamp.StartsWith("GT7-01.71|", StringComparison.Ordinal)) return false;
            string identity = Load(path).Identity();
            return stock ? identity == Stock171 : stamp == "GT7-01.71|" + identity;
        }

        internal string Identity()
        {
            using (var bytes = new MemoryStream())
            using (var writer = new BinaryWriter(bytes))
            {
                foreach (var edit in Writes.OrderBy(pair => pair.Key))
                {
                    writer.Write(edit.Key);
                    writer.Write(edit.Value.Length);
                    writer.Write(edit.Value);
                }
                writer.Flush();
                return GameLayout.Sha256(bytes.ToArray());
            }
        }

        public static OfflinePatch Load(string path)
        {
            return Parse(ReadXml(path), GroupName, false);
        }

        static OfflinePatch Parse(XmlDocument document, string name, bool newer)
        {
            var groups = document.SelectNodes("/Patch/Metadata[@Name='" + name + "']");
            if (groups.Count != 1)
                throw new InvalidDataException("Expected one " + name + " group in " + GameLayout.TitleId + ".xml.");
            var group = (XmlElement)groups[0];
            string app = group.GetAttribute("AppVer");
            string expected = newer ? "1.73" : "1.71";
            if ((app != "" && app != expected && app != "0" + expected) ||
                (newer != (group.GetAttribute("PatchVer") == "1.73")))
                throw new InvalidDataException("Wrong profile version for GT7 " + expected + ".");
            if (!group.GetAttribute("AppElf").Equals("eboot.bin", StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("The " + GroupName + " patch does not target eboot.bin.");
            var patch = new OfflinePatch(group.GetAttribute("PatchVer"));
            var written = new Dictionary<long, byte>();
            foreach (XmlElement line in group.SelectNodes("PatchList/Line"))
            {
                if (line.GetAttribute("Type") != "bytes")
                    throw new InvalidDataException("Unsupported " + GroupName + " patch line type \"" + line.GetAttribute("Type") + "\".");
                string text = line.GetAttribute("Address"), hex = line.GetAttribute("Value");
                if (text.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) text = text.Substring(2);
                long address = text.Length > 0 && text.Length <= 15 && text.All(c => Uri.IsHexDigit(c)) ? Convert.ToInt64(text, 16) - ConsoleBase : -1;
                if (address < 0 || hex.Length == 0 || hex.Length % 2 != 0 || !hex.All(c => Uri.IsHexDigit(c)))
                    throw new InvalidDataException("Invalid patch line at \"" + line.GetAttribute("Address") + "\".");
                var value = new byte[hex.Length / 2];
                for (int i = 0; i < value.Length; i++) value[i] = Convert.ToByte(hex.Substring(i * 2, 2), 16);
                for (int i = 0; i < value.Length; i++)
                {
                    byte previous;
                    if (written.TryGetValue(address + i, out previous) && previous != value[i])
                        throw new InvalidDataException("Conflicting patch lines at " + line.GetAttribute("Address") + ".");
                    written[address + i] = value[i];
                }
                patch.Writes.Add(new KeyValuePair<long, byte[]>(address, value));
            }
            if (patch.Writes.Count == 0) throw new InvalidDataException("The " + GroupName + " patch group is empty.");
            return patch;
        }

        public byte[] ExtendLayout(byte[] elf)
        {
            string hash = GameLayout.Sha256(elf);
            if (hash != VerifiedElf && hash != Original171)
                throw new InvalidDataException("The " + GroupName + " patch is only applied to a verified GT7 1.71 executable. Remove patches\\" + GameLayout.TitleId + ".xml to set up this one.");
            return Extend(elf, Writes);
        }

        public int Apply(string exe, byte[] layout)
        {
            byte[] image = File.ReadAllBytes(exe);
            int removed = Overlay(image, layout, Writes);
            File.WriteAllBytes(exe, image);
            return removed;
        }

        // Every loadable segment grows to hold the writes between its address and the next segment's.
        // A segment without uninitialized data grows in place over the file's padding when that reaches
        // the next segment's data; otherwise it moves to the end of the file, its uninitialized part
        // written as zeros, along with the headers inside it (TLS, process parameters).
        internal static byte[] Extend(byte[] elf, List<KeyValuePair<long, byte[]>> writes)
        {
            if (elf.Length < 64 || BitConverter.ToUInt32(elf, 0) != 0x464c457f || elf[4] != 2 || elf[5] != 1 || BitConverter.ToUInt16(elf, 0x36) != 56)
                throw new InvalidDataException("Unsupported executable for the " + GroupName + " patch.");
            int ph = checked((int)BitConverter.ToUInt64(elf, 0x20));
            int count = BitConverter.ToUInt16(elf, 0x38);
            // Program header fields: type at 0, offset 8, address 16, file size 32, memory size 40, alignment 48.
            Func<byte[], int, long> field = (data, at) => checked((long)BitConverter.ToUInt64(data, at));
            var headers = Enumerable.Range(0, count).Select(i => ph + i * 56).ToList();
            var loads = headers.Where(at => BitConverter.ToUInt32(elf, at) == 1).OrderBy(at => field(elf, at + 16)).ToList();
            if (loads.Count == 0 || writes.Any(w => w.Key < field(elf, loads[0] + 16)))
                throw new InvalidDataException("A " + GroupName + " patch line lies outside the executable.");
            byte[] result = (byte[])elf.Clone();
            for (int index = 0; index < loads.Count; index++)
            {
                int at = loads[index];
                long address = field(result, at + 16), offset = field(result, at + 8), fileSize = field(result, at + 32), memorySize = field(result, at + 40);
                long limit = index + 1 < loads.Count ? field(result, loads[index + 1] + 16) : long.MaxValue;
                long end = address + fileSize;
                foreach (var write in writes.Where(w => w.Key >= address && w.Key < limit))
                {
                    if (write.Key + write.Value.Length > limit) throw new InvalidDataException("A " + GroupName + " patch line crosses into the next segment.");
                    end = Math.Max(end, write.Key + write.Value.Length);
                }
                if (end <= address + fileSize) continue;
                long size = Math.Max(end, address + memorySize) - address;
                long nextData = headers.Where(other => field(result, other + 32) > 0).Select(other => field(result, other + 8))
                    .Where(o => o >= offset + fileSize).DefaultIfEmpty((long)result.Length).Min();
                if (memorySize == fileSize && offset + size <= nextData)
                {
                    BitConverter.GetBytes(size).CopyTo(result, at + 32);
                    BitConverter.GetBytes(size).CopyTo(result, at + 40);
                    continue;
                }
                long alignment = Math.Max(1, field(result, at + 48));
                if ((alignment & (alignment - 1)) != 0) throw new InvalidDataException("Unsupported segment alignment.");
                long moved = ((result.Length + alignment - 1) & ~(alignment - 1)) + (address & (alignment - 1));
                if (moved < result.Length) moved += alignment;
                var grown = new byte[checked(moved + size)];
                Buffer.BlockCopy(result, 0, grown, 0, result.Length);
                Buffer.BlockCopy(result, checked((int)offset), grown, checked((int)moved), checked((int)fileSize));
                foreach (int other in headers)
                {
                    long otherOffset = field(grown, other + 8);
                    if (other != at && otherOffset >= offset && otherOffset < offset + fileSize)
                        BitConverter.GetBytes(otherOffset + moved - offset).CopyTo(grown, other + 8);
                }
                BitConverter.GetBytes(moved).CopyTo(grown, at + 8);
                BitConverter.GetBytes(size).CopyTo(grown, at + 32);
                BitConverter.GetBytes(size).CopyTo(grown, at + 40);
                result = grown;
            }
            return result;
        }

        // Writes the patch into the converted program after checking that each target still holds the
        // layout ELF's bytes there. Base relocations inside the new bytes would rebase the injected code
        // when Windows loads the program elsewhere, so they are turned into padding entries.
        internal static int Overlay(byte[] image, byte[] layout, List<KeyValuePair<long, byte[]>> writes, bool checkExecution = false)
        {
            int pe = image.Length >= 0x40 ? BitConverter.ToInt32(image, 0x3c) : -1;
            if (pe < 0 || pe > image.Length - 24 || BitConverter.ToUInt32(image, pe) != 0x4550 || BitConverter.ToUInt16(image, pe + 24) != 0x20b)
                throw new InvalidDataException("The converted GT7.exe is not a 64-bit Windows program.");
            int sectionCount = BitConverter.ToUInt16(image, pe + 6), optional = pe + 24;
            int table = optional + BitConverter.ToUInt16(image, pe + 20);
            // Section header fields: name at 0, virtual address 12, raw size 16, raw offset 20.
            Func<long, int, bool, int> fileOffset = (rva, length, guest) =>
            {
                for (int i = 0; i < sectionCount; i++)
                {
                    int at = table + i * 40;
                    long start = BitConverter.ToUInt32(image, at + 12), raw = BitConverter.ToUInt32(image, at + 16);
                    if (guest && Encoding.ASCII.GetString(image, at, 4) != ".elf") continue;
                    if (guest && checkExecution && rva >= start && rva + length <= start + raw &&
                        (BitConverter.ToUInt32(image, at + 36) & 0x20000000u) == 0)
                        throw new InvalidDataException("GT7 1.73 offline code is outside the executable pages.");
                    if (rva >= start && rva + length <= start + raw) return checked((int)(BitConverter.ToUInt32(image, at + 20) + rva - start));
                }
                throw new InvalidDataException("The converted GT7.exe has no section at 0x" + rva.ToString("x") + " for the " + GroupName + " patch.");
            };
            var targets = writes.Select(w => fileOffset(w.Key + GuestRva, w.Value.Length, true)).ToList();
            int ph = checked((int)BitConverter.ToUInt64(layout, 0x20));
            var loads = Enumerable.Range(0, BitConverter.ToUInt16(layout, 0x38)).Select(i => ph + i * 56).Where(at => BitConverter.ToUInt32(layout, at) == 1).ToList();
            for (int i = 0; i < writes.Count; i++)
            {
                long address = writes[i].Key;
                int length = writes[i].Value.Length;
                int segment = loads.FirstOrDefault(at => address >= (long)BitConverter.ToUInt64(layout, at + 16) &&
                    address + length <= (long)BitConverter.ToUInt64(layout, at + 16) + (long)BitConverter.ToUInt64(layout, at + 32));
                if (segment == 0) throw new InvalidDataException("The executable's layout was not extended for the " + GroupName + " patch.");
                long source = (long)BitConverter.ToUInt64(layout, segment + 8) + address - (long)BitConverter.ToUInt64(layout, segment + 16);
                for (int b = 0; b < length; b++)
                    if (image[targets[i] + b] != layout[source + b])
                        throw new InvalidDataException("The converted GT7.exe does not hold the game code where the " + GroupName + " patch expects it.");
            }

            // The patched guest ranges, merged, for the relocation check.
            var ranges = new List<long[]>();
            foreach (var range in writes.Select(w => new[] { w.Key + GuestRva, w.Key + GuestRva + w.Value.Length }).OrderBy(r => r[0]))
            {
                if (ranges.Count > 0 && range[0] <= ranges[ranges.Count - 1][1]) ranges[ranges.Count - 1][1] = Math.Max(ranges[ranges.Count - 1][1], range[1]);
                else ranges.Add(range);
            }
            var starts = ranges.Select(r => r[0]).ToArray();
            int removed = 0;
            if (BitConverter.ToUInt32(image, optional + 108) > 5)
            {
                long relocations = BitConverter.ToUInt32(image, optional + 112 + 5 * 8);
                int remaining = checked((int)BitConverter.ToUInt32(image, optional + 112 + 5 * 8 + 4));
                int block = remaining > 0 ? fileOffset(relocations, remaining, false) : 0;
                while (remaining >= 8)
                {
                    long page = BitConverter.ToUInt32(image, block);
                    int blockSize = checked((int)BitConverter.ToUInt32(image, block + 4));
                    if (blockSize < 8 || blockSize > remaining) throw new InvalidDataException("Invalid base relocations in the converted GT7.exe.");
                    for (int entry = block + 8; entry + 2 <= block + blockSize; entry += 2)
                    {
                        int value = BitConverter.ToUInt16(image, entry);
                        if (value >> 12 == 0) continue;
                        // A relocated field is at most 8 bytes: any overlap with the patched bytes counts.
                        long rva = page + (value & 0xfff);
                        int found = Array.BinarySearch(starts, rva + 8);
                        int before = (found >= 0 ? found : ~found) - 1;
                        if (before < 0 || ranges[before][1] <= rva) continue;
                        BitConverter.GetBytes((ushort)(value & 0xfff)).CopyTo(image, entry);
                        removed++;
                    }
                    block += blockSize;
                    remaining -= blockSize;
                }
            }
            for (int i = 0; i < writes.Count; i++) Buffer.BlockCopy(writes[i].Value, 0, image, targets[i], writes[i].Value.Length);
            return removed;
        }
    }
}
