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
            if (File.Exists(dest))
            {
                if ((File.GetAttributes(dest) & FileAttributes.ReparsePoint) == 0 &&
                    new FileInfo(dest).Length == bytes.Length && GameLayout.Sha256(File.ReadAllBytes(dest)) == hash) return;
                throw new InvalidDataException("The MOZA library in RyGT app0 differs. Run Set up GT7 to rebuild the game layer. Keep the PS4 folder unchanged.");
            }
            string temp = dest + ".new-" + Guid.NewGuid().ToString("N");
            try
            {
                using (var s = new FileStream(temp,FileMode.CreateNew,FileAccess.Write,FileShare.None)) s.Write(bytes,0,bytes.Length);
                if (GameLayout.Sha256(File.ReadAllBytes(temp))!=hash) throw new IOException("MOZA layer copy failed.");
                File.Move(temp,dest);
            }
            finally { if (File.Exists(temp)) File.Delete(temp); }
        }
    }

    internal sealed class GameLayout
    {
        public const string TitleId = "CUSA24769";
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

        static void ValidateTitle(Dictionary<string, string> sfo, string label)
        {
            if (Value(sfo, "TITLE_ID") != TitleId)
                throw new InvalidDataException(label + " must be Gran Turismo 7 (" + TitleId + "), but its title ID is " + Value(sfo, "TITLE_ID") + ".");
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
    internal static class Gt7Update173
    {
        internal const string PatchName = "CUSA24769-01.73.xml";
        const string Original = "C9A594AEA8799E6925100B2C60DC6B33886A8C622F2FF594E73B1426E973AA20";
        const string Extended = "F72A350FBF5BEB1E4682440271AA13A9ABC541C23312021B2F6FE9C95B833AD0";
        const string Prepared = "50D1F9446FF9CC68E68B87073E835424F1049370B88DEEDC94349DB59AAF6883";
        // The 1.71 Offline mode patch ported to 1.73 (patches\CUSA24769-01.73.xml in this fork).
        const string PreparedPort = "F8C5DB1DCC9D0EDF2169098DA8D37B5EDDCA541290318CB485A92CF7E26E1FF8";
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
                if (!sfo.TryGetValue("TITLE_ID", out title) || title != GameLayout.TitleId)
                    throw new InvalidDataException("The selected folder is not GT7 CUSA24769.");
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

        internal static byte[] Load(string source, OfflinePatch patch)
        {
            long size = new FileInfo(source).Length;
            if (size != 109123973 && size != 109146949 && size != 108949893 && size != 108966277)
                throw new InvalidDataException("Unrecognized GT7 1.73 executable size.");
            byte[] bytes = File.ReadAllBytes(source);
            string hash = GameLayout.Sha256(bytes);
            if (hash != Original && hash != Extended &&
                hash != "6AB7F168969C8696B70F6CCE34D467E94F3930F40B0754B84705FF6C51E9149E" &&
                hash != "CB8CEDA6BF6D1C061EC374B37B73778AE7E57EAE8BF73170B7627BB23B077157")
                throw new InvalidDataException("Unknown GT7 1.73 input. Check the CUSA24769 dump.");
            return Prepare(Self.RelroToLoad(Self.ToElf(bytes, "eboot.bin")), patch);
        }

        internal static byte[] Prepare(byte[] elf, OfflinePatch patch)
        {
            string hash = GameLayout.Sha256(elf);
            if (hash != Original && hash != Extended)
                throw new InvalidDataException("The executable is not a verified GT7 1.73 image.");
            if (patch == null || patch.Version != "1.73")
                throw new InvalidDataException("GT7 1.73 needs a separate " + PatchName + " offline profile.");
            if (hash == Original)
            {
                // Grow the first PT_LOAD by one aligned page. Move all later file offsets,
                // including those for non-loadable headers. Guest addresses stay put.
                var grown = new byte[elf.Length + Page];
                Buffer.BlockCopy(elf, 0, grown, 0, Split);
                Buffer.BlockCopy(elf, Split, grown, Split + Page, elf.Length - Split);
                elf = grown;
                int ph = (int)BitConverter.ToUInt64(elf, 32);
                for (int i = 0; i < BitConverter.ToUInt16(elf, 56); i++)
                {
                    int at = ph + 56 * i + 8;
                    long offset = BitConverter.ToInt64(elf, at);
                    if (offset >= Split) BitConverter.GetBytes(offset + Page).CopyTo(elf, at);
                }
                int bss = ph + 2 * 56 + 40;
                BitConverter.GetBytes(BitConverter.ToInt64(elf, bss) + 16).CopyTo(elf, bss);
            }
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
            Verify(elf);
            return elf;
        }

        static void Verify(byte[] elf)
        {
            string hash = GameLayout.Sha256(elf);
            if ((hash != Prepared && hash != PreparedPort) || Self.HeaderProblem(elf) != null)
                throw new InvalidDataException("Mismatched GT7 1.73 offline profile. Check " + PatchName + ".");
        }

        internal static void VerifyOutput(byte[] image, byte[] elf, OfflinePatch patch)
        {
            Verify(elf);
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

    // The community "Offline mode" patch (ps-patch-system XML, Proper Offline Patch v1.0), which gives
    // the dealerships a local catalog. Releases bundle patches\CUSA24769.xml; only its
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
        const long ConsoleBase = 0x400000;
        // The converter keeps every loadable segment in a .elfN section at its guest address + 0x10000.
        const long GuestRva = 0x10000;

        public readonly List<KeyValuePair<long, byte[]>> Writes = new List<KeyValuePair<long, byte[]>>();
        public readonly string Version;

        OfflinePatch(string version) { Version = version; }

        public static OfflinePatch Load(string path)
        {
            var document = new XmlDocument { XmlResolver = null };
            using (var reader = XmlReader.Create(path, new XmlReaderSettings { DtdProcessing = DtdProcessing.Prohibit }))
                document.Load(reader);
            var id = document.SelectSingleNode("/Patch/TitleID/ID");
            if (id == null || id.InnerText.Trim() != GameLayout.TitleId)
                throw new InvalidDataException(path + " is not a patch for " + GameLayout.TitleId + ".");
            var groups = document.SelectNodes("/Patch/Metadata[@Name='" + GroupName + "']");
            if (groups.Count != 1) throw new InvalidDataException(path + " needs exactly one \"" + GroupName + "\" patch group.");
            var group = (XmlElement)groups[0];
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
            if (GameLayout.Sha256(elf) != VerifiedElf)
                throw new InvalidDataException("The " + GroupName + " patch is only applied to the verified CUSA24769 executable. Remove patches\\" + GameLayout.TitleId + ".xml to set up this one.");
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
