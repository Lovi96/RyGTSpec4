// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace RyGT
{
    partial class LoaderForm
    {
        internal static partial class SaveImport173
        {
            // The runtime always opens user/savedata/CUSA24769. Resolve only a link
            // made by this UI, checking the physical destination on every use.
            static string DefaultSlot(string root)
            {
                return Path.GetFullPath(Path.Combine(root, "user", "savedata", GameLayout.TitleId));
            }
            static bool Inside(string child, string parent)
            {
                return (Path.GetFullPath(child).TrimEnd(Path.DirectorySeparatorChar) + Path.DirectorySeparatorChar)
                    .StartsWith(Path.GetFullPath(parent).TrimEnd(Path.DirectorySeparatorChar) + Path.DirectorySeparatorChar,
                                StringComparison.OrdinalIgnoreCase);
            }
            internal static string Slot(string root)
            {
                string path = DefaultSlot(root), record = path + ".location";
                if (File.Exists(Marker(root)))
                    throw new InvalidDataException("Interrupted save change. Check the paths in " + Marker(root) +
                        " before using the save. Keep all copies.");
                if (!File.Exists(record)) return path;
                // FEAT-GT7-312: validate the managed link itself even under a linked installation.
                if ((File.GetAttributes(record) & FileAttributes.ReparsePoint) != 0 || new FileInfo(record).Length > 2048)
                    throw new InvalidDataException("Invalid save location record.");
                string target = File.ReadAllText(record).Trim();
                VerifyLink(path, target);
                return target;
            }

            [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
            static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security,
                                                     uint creation, uint flags, IntPtr template);
            [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
            static extern uint GetFinalPathNameByHandle(SafeFileHandle file, StringBuilder path, uint size, uint flags);
            static void VerifyLink(string link, string target)
            {
                if (Environment.OSVersion.Platform != PlatformID.Win32NT ||
                    !Path.IsPathRooted(target) || target.StartsWith(@"\\") ||
                    Path.GetFullPath(target) != target || Path.GetFileName(target) != GameLayout.TitleId ||
                    !Directory.Exists(target) || !Directory.Exists(link) ||
                    (File.GetAttributes(link) & FileAttributes.ReparsePoint) == 0)
                    throw new InvalidDataException("Reconnect the selected GT7 save drive and check its junction.");
                CheckPath(target);
                using (var handle = CreateFile(link, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero))
                {
                    var buf = new StringBuilder(1024);
                    if (handle.IsInvalid || GetFinalPathNameByHandle(handle, buf, 1024, 0) == 0 ||
                        !String.Equals(buf.ToString(), @"\\?\" + target, StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException("The GT7 save junction no longer points to the selected folder.");
                }
            }

            static void Junction(string link, string target)
            {
                // Only fixed command text. Pass the validated local directory names in
                // environment variables. A single expansion with delayed expansion disabled.
                if ((link + target).IndexOfAny(new[] { '"', '\r', '\n', '%', '!', '&', '|', '^', '<', '>' }) >= 0)
                    throw new InvalidDataException("Select a folder without shell special characters.");
                var psi = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, "cmd.exe"),
                    "/d /v:off /c mklink /J \"%RYGT_NEW_LINK%\" \"%RYGT_NEW_SLOT%\"") {
                    UseShellExecute = false, CreateNoWindow = true
                };
                psi.EnvironmentVariables["RYGT_NEW_LINK"] = link;
                psi.EnvironmentVariables["RYGT_NEW_SLOT"] = target;
                using (var proc = Process.Start(psi))
                {
                    proc.WaitForExit();
                    if (proc.ExitCode != 0) throw new IOException("Cannot create the local NTFS save junction.");
                }
                VerifyLink(link, target);
            }

            // FEAT-GT7-312: a prompt applies only to the folder the player saw.
            static string CheckedSlot(string root, string expectedSlot)
            {
                string active = Slot(root);
                if (expectedSlot != null && !String.Equals(active, expectedSlot, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidDataException("The active GT7 save folder changed. Check the folder and try again.");
                return active;
            }

            internal static string Relocate(string root, string parent, string expectedSlot = null)
            {
                Stopped();
                string path = DefaultSlot(root), current = CheckedSlot(root, expectedSlot), record = path + ".location";
                bool reset = parent == null;
                if (reset == (current == path))
                    throw new InvalidDataException("Return to default storage before choosing another drive.");
                if (Environment.OSVersion.Platform != PlatformID.Win32NT)
                    throw new InvalidDataException("Custom live storage requires Windows and local NTFS volumes.");
                if (Directory.Exists(Path.Combine(root, "_sd")) || Directory.Exists(Path.Combine(root, "download0")))
                    throw new InvalidDataException("Resolve the root-level saves before moving storage.");
                SafeCreate(current);
                string id = Guid.NewGuid().ToString("N"), stage = path + ".new-" + id, previous = path + ".kept-" + id;
                string destination = reset ? stage : Path.GetFullPath(Path.Combine(parent, GameLayout.TitleId));
                if (!reset)
                {
                    if (destination.StartsWith(@"\\") || Inside(destination, root) || Inside(root, destination) ||
                        Inside(destination, Archive(current)) || Directory.Exists(destination) || File.Exists(destination))
                        throw new InvalidDataException("Select a separate folder outside RyGT without an existing CUSA24769 directory.");
                    foreach (string dir in new[] { destination, path })
                    {
                        var drive = new DriveInfo(Path.GetPathRoot(dir));
                        if (drive.DriveType != DriveType.Fixed || drive.DriveFormat != "NTFS")
                            throw new InvalidDataException("Choose a fixed local NTFS drive.");
                    }
                }
                string digest = Seal(current);
                SafeCreate(destination);
                CheckEmpty(destination);
                CopyVerified(current, destination, Inventory(current));
                Verify(destination, digest);
                if (!reset) Junction(stage, destination);
                Stopped();
                Verify(current, digest);
                if (Slot(root) != current) throw new InvalidDataException("The active save location changed.");
                Mark(root, "Original: " + current + "\nPrevious: " + previous + "\nNew: " + destination);
                bool moved = false, installed = false, recorded = false;
                try
                {
                    Directory.Move(path, previous);
                    moved = true;
                    Directory.Move(stage, path);
                    installed = true;
                    if (reset) File.Move(record, previous + ".location");
                    else
                    {
                        VerifyLink(path, destination);
                        using (var stream = new FileStream(record, FileMode.CreateNew, FileAccess.Write))
                        using (var writer = new StreamWriter(stream)) { writer.Write(destination); writer.Flush(); stream.Flush(true); }
                    }
                    recorded = true;
                    File.Delete(Marker(root));
                }
                catch
                {
                    if (!recorded)
                    {
                        if (installed) Directory.Move(path, stage);
                        if (moved) Directory.Move(previous, path);
                        if (reset || !File.Exists(record)) File.Delete(Marker(root));
                    }
                    throw;
                }
                if (reset) Directory.Delete(previous, false); // verified launcher junction only
                return reset ? current : previous;
            }
        }
    }
}
