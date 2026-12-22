// SPDX-License-Identifier: GPL-2.0-only
// FEAT-GT7-313: CUSA24769 1.73 compatibility for small edits in the player's own build.
// A compatibility test is NOT authentication of the source. Use only trusted local inputs.
using System;
using System.IO;
using System.Linq;
using System.Security.Cryptography;

namespace RyGT
{
    internal static partial class Gt7Update173
    {
        const int Metadata = 0x5b37120;
        const int MaxChangedPages = 64;
        const string OldHeader = "44BA3A7B34AD17DFBC1CC8D86D94E148B83F8883CA427F9480004EF5843FBCAC";
        const string NewHeader = "B61DC8D8550A992087532A2E890FAE69D24F3A9F73B83BCFBFD9556F4543B9EB";
        const string ImportLayout = "90AA1AAC3E5110FEC6607B93DEBD84C21D2ADCA7DD022B85D004C0AE8117DF53";
        const string BeforeOffline = "8056D20A5ECC4A4938253499E764E3FC1D9AA71751736DFE336F4D2315A4A552";
        const string IndexHash = "D159A2338312DE3EAC4D4E6B280054E47FC7E011A03B1139209522800D38F087";

        const string LocalExtended173 = "5ED0053F17B355A712C2F2AB8C40FBDA641E81BB9A04AF1CDFAAF3A36BD9B30C";
        const string EarlierBuild = "AC7A3C7EA0E8F33F556E06B233A73AB67ED3C4D4B8C5CF16B110924CCE2F153B";
        const string UpgradedBuild = "45D606F72BC41CFD442A65009DE189379D61E7A0A511943A1A724278D0CA5D3A";

        static bool ReadyImage(string hash)
        {
            return hash == Prepared || hash == Prepatched || hash == LocalExtended173 || hash == UpgradedBuild;
        }

        static byte[] Read173(string source)
        {
            using (var f = new FileStream(source, FileMode.Open, FileAccess.Read, FileShare.Read))
            {
                if (f.Length < 64 || f.Length > 192L * 1024 * 1024)
                    throw new InvalidDataException("GT7 1.73 input is outside the supported container range: " + f.Length + " bytes.");
                var data = new byte[(int)f.Length];
                int count = 0;
                while (count < data.Length)
                {
                    int n = f.Read(data, count, data.Length - count);
                    if (n == 0) throw new EndOfStreamException("Incomplete GT7 1.73 input.");
                    count += n;
                }
                return data;
            }
        }

        static void Range173(ulong offset, ulong size, ulong limit)
        {
            if (offset > limit || size > limit - offset)
                throw new InvalidDataException("GT7 1.73 has a truncated or unsupported segment.");
        }

        // Bound offsets before handing a new container to the existing SELF reader.
        static void CheckContainer(byte[] input)
        {
            int start = 0;
            if (!Self.IsElf(input))
            {
                if (BitConverter.ToUInt32(input, 0) != 0x1d3d154f)
                    throw new InvalidDataException("Select a decrypted CUSA24769 1.73 SELF or ELF.");
                int count = BitConverter.ToUInt16(input,24);
                if (count == 0 || count > 128) throw new InvalidDataException("Unsupported GT7 SELF table.");
                start = 32 + 32 * count;
                Range173((ulong)start, 64, (ulong)input.Length);
                Range173(0, BitConverter.ToUInt64(input,16), (ulong)input.Length);
                for (int i = 0; i < count; i++)
                {
                    int at = 32 + 32*i;
                    Range173(BitConverter.ToUInt64(input,at+8), BitConverter.ToUInt64(input,at+16), (ulong)input.Length);
                }
            }
            if (BitConverter.ToUInt32(input,start) != 0x464c457f || input[start+4]!=2 || input[start+5]!=1 ||
                BitConverter.ToUInt16(input,start+18)!=62 || BitConverter.ToUInt64(input,start+32)!=64 ||
                BitConverter.ToUInt16(input,start+54)!=56 || BitConverter.ToUInt16(input,start+56)!=12)
                throw new InvalidDataException("Unexpected CUSA24769 1.73 program headers.");
            Range173((ulong)start,64+12*56,(ulong)input.Length);
            for (int i=0; i<12; ++i)
            {
                int at = start + 64 + 56*i;
                ulong size = BitConverter.ToUInt64(input,at+32);
                Range173(BitConverter.ToUInt64(input,at+8),size,start==0 ? (ulong)input.Length : 108966277UL);
                if (start!=0 && BitConverter.ToUInt32(input,at)==0x6fffff01)
                    Range173(BitConverter.ToUInt64(input,16),size,(ulong)input.Length);
            }
        }

        internal static void CheckProfile(OfflinePatch patch)
        {
            if (patch == null || patch.Version != "1.73" || patch.Writes.Count != 70 || patch.Identity() != Profile)
                throw new InvalidDataException("The 1.73 group in CUSA24769.xml does not match the verified build.");
        }

        static byte[] Compatible173(byte[] bytes, OfflinePatch patch, Action<string> log, string indexPath)
        {
            CheckContainer(bytes);
            byte[] elf = Self.RelroToLoad(Self.ToElf(bytes,"eboot.bin"));
            string identity = GameLayout.Sha256(elf);
            if (identity == Original || identity == Extended || identity == EuropeanOriginal)
            {
                log("Verified original " + (identity == EuropeanOriginal ? "European " : "") + "GT7 1.73 payload. Preparing conversion copy.");
                return Prepare(elf,patch);
            }
            NormalizeModule(elf);
            identity = GameLayout.Sha256(elf);
            if (!ReadyImage(identity) && identity != EarlierBuild)
                return PrepareLocal(elf,patch,log,indexPath);
            CheckProfile(patch);
            if (identity == EarlierBuild)
            {
                // Only the known earlier profile needs updating, in the conversion buffer.
                BitConverter.GetBytes((long)CodeSize).CopyTo(elf,96);
                BitConverter.GetBytes((long)CodeSize).CopyTo(elf,104);
                foreach (var edit in patch.Writes) edit.Value.CopyTo(elf,Code+(int)edit.Key);
                if (GameLayout.Sha256(elf) != UpgradedBuild)
                    throw new InvalidDataException("Could not prepare the earlier build.");
                log("GT7: verified earlier 1.73. Updated the conversion copy only.");
            }
            else
            {
                foreach (var edit in patch.Writes)
                    for (int j=0; j<edit.Value.Length; ++j)
                        if (elf[Code+(int)edit.Key+j] != edit.Value[j])
                            throw new InvalidDataException("GT7 1.73 embedded profile mismatch.");
                log("GT7: verified pre-patched GT7 1.73 (" + bytes.Length + " bytes). All 70 edits match. No second patch.");
            }
            Verify(elf, patch);
            return elf;
        }

        static byte[] Grow173(byte[] elf)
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
            return elf;
        }

        static string Hex173(byte[] data) { return BitConverter.ToString(data).Replace("-", ""); }

        static InvalidDataException Conflict(string reason)
        {
            return new InvalidDataException("GT7: incompatible GT7 1.73 edit (" + reason +
                "). No game installation was replaced. Use a matching 1.73 eboot and profile.");
        }

        static string Header173(byte[] elf)
        {
            // Only the code span may grow within the reserved pages. Validate its bounds separately.
            var h = new byte[Code - 16];
            Buffer.BlockCopy(elf,0,h,0,96);
            Buffer.BlockCopy(elf,112,h,96,Code-112);
            return GameLayout.Sha256(h);
        }

        internal const string IndexName = "CUSA24769-01.73.index";
        const int IndexSize = 32 * ((Metadata - Code + Page - 1) / Page);

        // FEAT-GT7-313: a truncated local index must be recoverable by running
        // Set up with the original again. Never replace a link or trust a partial file.
        internal static bool NeedsReference(string path, Action<string> log)
        {
            if (!File.Exists(path)) return true;
            try
            {
                if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                {
                    log("Skipping linked GT7 reference index.");
                    return false;
                }
                ReadReference(path);
                return false;
            }
            catch (InvalidDataException) { return true; }
            catch (IOException e) { log("Cannot read GT7 reference index: " + e.Message); }
            catch (UnauthorizedAccessException e) { log("Cannot read GT7 reference index: " + e.Message); }
            return false;
        }

        static void SaveReference(byte[] image, string path, Action<string> log)
        {
            // Cache only page digests from the exact prepared reference, before save name edits.
            var index = new byte[IndexSize];
            using (var sha = SHA256.Create())
                for (int i = Code, pos = 0; i < Metadata; i += Page, pos += 32)
                    sha.ComputeHash(image, i, Math.Min(Page, Metadata - i)).CopyTo(index, pos);
            if (GameLayout.Sha256(index) != IndexHash) throw Conflict("reference mismatch");
            string temp = path + "." + Guid.NewGuid().ToString("N");
            try
            {
                using (var stream = new FileStream(temp, FileMode.CreateNew, FileAccess.Write))
                    stream.Write(index, 0, index.Length);
                ReadReference(temp);
                if (File.Exists(path))
                {
                    if (!NeedsReference(path, log)) return;
                    File.Replace(temp, path, null);
                }
                else File.Move(temp, path);
                log("Saved GT7 1.73 reference checksums.");
            }
            catch (IOException e) { log("Could not cache GT7 reference checksums: " + e.Message); }
            catch (UnauthorizedAccessException e) { log("Could not cache GT7 reference checksums: " + e.Message); }
            finally
            {
                try { if (File.Exists(temp)) File.Delete(temp); }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
            }
        }

        internal static byte[] ReadReference(string path)
        {
            if (!File.Exists(path))
                throw new InvalidDataException("Run Set up with your original GT7 1.73 executable first to generate " + IndexName + ".");
            if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                throw new InvalidDataException("Use a local GT7 reference index without links.");
            using (var reader = new BinaryReader(File.OpenRead(path)))
            {
                if (reader.BaseStream.Length == IndexSize)
                {
                    var index = reader.ReadBytes(IndexSize);
                    if (GameLayout.Sha256(index) == IndexHash) return index;
                }
                throw new InvalidDataException("Damaged " + IndexName +
                    ". Run Set up with the original GT7 1.73 executable to rebuild it.");
            }
        }

        static int CompareBuild(byte[] elf, string indexPath)
        {
            byte[] index = ReadReference(indexPath);
            int changed = 0;
            using (var sha = SHA256.Create())
            {
                if (Hex173(sha.ComputeHash(elf,Metadata,elf.Length-Metadata)) != ImportLayout)
                    throw Conflict("import, relocation or version metadata changed");
                for (int i=Code, pos=0; i<Metadata; i+=Page, pos+=32)
                {
                    byte[] actual = sha.ComputeHash(elf,i,Math.Min(Page,Metadata-i));
                    for (int j=0; j<32; ++j)
                        if (actual[j]!=index[pos+j]) { changed++; break; }
                    if (changed>MaxChangedPages) throw Conflict("more than 64 different 16 KiB pages");
                }
            }
            return changed;
        }

        static bool Embedded(byte[] elf,OfflinePatch patch)
        {
            foreach (var edit in patch.Writes)
                for (int i=0; i<edit.Value.Length; ++i)
                    if (elf[Code+(int)edit.Key+i]!=edit.Value[i]) return false;
            return true;
        }

        static byte[] PrepareLocal(byte[] elf, OfflinePatch patch, Action<string> log, string indexPath)
        {
            CheckProfile(patch);
            if (Self.HeaderProblem(elf)!=null) throw Conflict("invalid ELF headers");
            bool original = elf.Length==108949893;
            if ((!original && elf.Length!=108966277) || Header173(elf)!=(original?OldHeader:NewHeader))
                throw Conflict("different program layout");
            long span = BitConverter.ToInt64(elf,96);
            if (span < 0x5230af8 || span > (original ? Split-Code : Split) || BitConverter.ToInt64(elf,104)!=span)
                throw Conflict("invalid code size");
            if (original) elf=Grow173(elf);
            if (Header173(elf)!=NewHeader) throw Conflict("extended layout differs");
            if (Embedded(elf,patch))
            {
                if (span<CodeSize) throw Conflict("offline code outside executable segment");
                log("GT7: already patched. All 70 offline ranges match; keeping local edits.");
            }
            else
            {
                // Never overwrite mixed or modified offline ranges. Only the exact stock
                // target bytes can be upgraded. Edits elsewhere are preserved.
                using (var target = new MemoryStream())
                {
                    foreach (var edit in patch.Writes.OrderBy(w=>w.Key))
                        target.Write(elf,Code+(int)edit.Key,edit.Value.Length);
                    if (GameLayout.Sha256(target.ToArray())!=BeforeOffline)
                        throw Conflict("offline ranges partially patched or changed");
                }
                if (span<CodeSize)
                {
                    BitConverter.GetBytes((long)CodeSize).CopyTo(elf,96);
                    BitConverter.GetBytes((long)CodeSize).CopyTo(elf,104);
                }
                foreach (var edit in patch.Writes) edit.Value.CopyTo(elf,Code+(int)edit.Key);
                log("GT7: all original offline targets matched. Applied profile to conversion copy only.");
            }
            int changed = CompareBuild(elf, indexPath);
            log("GT7: compatible local GT7 1.73 layout. Modified 16 KiB pages: "+changed+".");
            return elf;
        }
    }
}
