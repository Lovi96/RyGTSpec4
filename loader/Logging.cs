using System;
using System.Collections.Generic;
using System.IO;
using System.Text.RegularExpressions;

namespace RyGT
{
    static class LogFiles
    {
        internal static readonly string[] Levels = { "Trace", "Debug", "Info", "Warning", "Error" };
        internal static int LevelIndex(string value)
        {
            for (int i = 0; i < Levels.Length; ++i)
                if (String.Equals(value, Levels[i], StringComparison.OrdinalIgnoreCase)) return i;
            if (String.Equals(value, "Critical", StringComparison.OrdinalIgnoreCase)) return 4;
            return 3; // Warning is the default, including invalid settings.
        }

        /// FIX-RT-026: an archived log keeps its extension: stdout-20261122T172045123Z.log, not
        /// stdout.log.20261122T172045123Z. GitHub refused to attach a file whose extension is a
        /// timestamp, so players could not upload the log of the session that failed. "-1", "-2", ...
        /// resolve a same-millisecond collision (as the runtime's LogFiles.hpp names them).
        internal static string ArchiveName(string directory, string name, string stamp)
        {
            string stem = Path.GetFileNameWithoutExtension(name), extension = Path.GetExtension(name);
            string path = Path.Combine(directory, stem + "-" + stamp + extension);
            for (int i = 1; File.Exists(path); ++i)
                path = Path.Combine(directory, stem + "-" + stamp + "-" + i + extension);
            return path;
        }

        /// A game's log folder: logs\<serial> (CUSA03220 GT Sport, CUSA24769 GT7), so two games' logs
        /// never mix in one folder.
        internal static string Folder(string root, string serial)
        {
            return Path.Combine(root, "logs", serial);
        }

        internal static string PrepareRuntimeLogs(string root, string serial)
        {
            foreach (string name in new[] { "stdout.log", "stderr.log" })
                using (var file = new FileStream(Prepare(root, name, serial), FileMode.Create,
                                                FileAccess.Write, FileShare.ReadWrite)) { }
            return Folder(root, serial);
        }

        /// FIX-RT-073, FIX-RT-166: RecompLauncher (RECOMPLAUNCHER=1, RyGT #181) quotes the newest .log under logs\,
        /// subfolders included, in its crash report. Under it, the session that just ended is logs\last-session.log:
        /// one file with the session's setup.log, stdout.log and stderr.log, then the exit code, written after the
        /// launcher's last setup.log line so it is the newest .log. FIX-RT-073 made it a hard link to stdout.log,
        /// which kept stdout.log's write time: setup.log, written later, was the newest, and RyGT #321's report
        /// quoted its three lines only. Nothing otherwise.
        internal const string LastSessionName = "last-session.log";

        /// FIX-RT-166: the most of one log that goes into last-session.log, from its end (a Trace stdout.log
        /// runs to gigabytes; the end is where a session failed). The whole log stays in logs\<serial>.
        internal const long LastSessionPartLimit = 4L << 20;

        /// FIX-RT-166: the runtime's crash report (CrashReport.cpp's "FATAL ...") goes to stderr.log, so that
        /// comes last, before the exit line: a report that quotes only the end of the file still has it.
        internal static string WriteLastSession(string root, string serial, string title, string exitLine)
        {
            if (Environment.GetEnvironmentVariable("RECOMPLAUNCHER") != "1") return null;
            string folder = Folder(root, serial);
            string target = Path.Combine(root, "logs", LastSessionName);
            Directory.CreateDirectory(Path.GetDirectoryName(target));
            // Deleted, not truncated: FIX-RT-073's last-session.log is a hard link to a session's (since archived)
            // stdout.log, which writing through the link would overwrite.
            if (File.Exists(target)) File.Delete(target);
            using (var writer = new StreamWriter(new FileStream(target, FileMode.Create, FileAccess.Write, FileShare.Read),
                                                 new System.Text.UTF8Encoding(false)))
            {
                writer.WriteLine(title + ", ended " + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss", System.Globalization.CultureInfo.InvariantCulture) + ".");
                writer.WriteLine("This session's logs in one file; each one whole is in logs\\" + serial + " (renamed <name>-<UTC time>.log at the next start).");
                foreach (string name in new[] { "setup.log", "stdout.log", "stderr.log" })
                {
                    writer.WriteLine();
                    writer.WriteLine("==== " + name + " ====");
                    AppendPart(writer, Path.Combine(folder, name));
                }
                writer.WriteLine();
                writer.WriteLine("==== end ====");
                writer.WriteLine(exitLine);
            }
            return target;
        }

        static void AppendPart(StreamWriter writer, string path)
        {
            if (!File.Exists(path)) { writer.WriteLine("(none)"); return; }
            // The game may still hold it (a child process): read what is there.
            using (var log = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            {
                if (log.Length == 0) { writer.WriteLine("(empty)"); return; }
                if (log.Length > LastSessionPartLimit)
                {
                    writer.WriteLine("(its last " + (LastSessionPartLimit >> 20) + " MiB of " + (log.Length >> 20) + " MiB)");
                    log.Seek(-LastSessionPartLimit, SeekOrigin.End);
                    for (int b = log.ReadByte(); b >= 0 && b != '\n'; b = log.ReadByte()) { } // from a whole line
                }
                writer.Flush();
                log.CopyTo(writer.BaseStream);
                if (log.Length > 0)
                {
                    log.Seek(-1, SeekOrigin.End);
                    if (log.ReadByte() != '\n') writer.WriteLine();
                }
            }
        }

        internal static string Prepare(string root, string name, string serial)
        {
            string directory = Folder(root, serial);
            Directory.CreateDirectory(directory);
            string stamp = DateTime.UtcNow.ToString("yyyyMMdd'T'HHmmssfff'Z'", System.Globalization.CultureInfo.InvariantCulture);
            Archive(Path.Combine(root, name), directory, name, stamp + "-legacy");
            string current = Path.Combine(directory, name);
            Archive(current, directory, name, stamp);
            PruneArchives(directory, name, ArchivesKept);
            return current;
        }

        /// FIX-RT-152: each log keeps its newest archives only. Under Wine the game writes to the
        /// launcher's console instead of stdout.log and stderr.log, and every start used to archive
        /// both empty files: 90 of the 95 files in a GT7 player's logs\CUSA24769 were empty.
        internal const int ArchivesKept = 20;

        /// Moves a previous session's log aside, or deletes it when the session wrote nothing in it.
        static void Archive(string path, string directory, string name, string stamp)
        {
            if (!File.Exists(path)) return;
            if (new FileInfo(path).Length == 0) File.Delete(path);
            else File.Move(path, ArchiveName(directory, name, stamp));
        }

        /// Deletes all but the newest `kept` archives of one log (ArchiveName's names). They go in the
        /// order they were made: by UTC time, then a log moved from the package root before the
        /// session's own (one Prepare gives both its time), then by same-millisecond number; by name
        /// alone "-1" would sort before the first archive of its millisecond and "-10" before "-2".
        /// Empty archives, which older launchers made at every start, go whatever their age. A file
        /// another program holds open stays for the next start.
        internal static void PruneArchives(string directory, string name, int kept)
        {
            string stem = Path.GetFileNameWithoutExtension(name), extension = Path.GetExtension(name);
            var archive = new Regex("^" + Regex.Escape(stem) + @"-(?<stamp>\d{8}T\d{9}Z)(?<legacy>-legacy)?(-(?<number>\d{1,9}))?" +
                                    Regex.Escape(extension) + "$", RegexOptions.IgnoreCase);
            var archives = new List<KeyValuePair<string, Match>>();
            foreach (string path in Directory.GetFiles(directory, stem + "-*" + extension))
            {
                Match match = archive.Match(Path.GetFileName(path));
                if (!match.Success) continue;
                if (new FileInfo(path).Length == 0) TryDelete(path);
                else archives.Add(new KeyValuePair<string, Match>(path, match));
            }
            archives.Sort(delegate(KeyValuePair<string, Match> a, KeyValuePair<string, Match> b)
            {
                int order = String.CompareOrdinal(a.Value.Groups["stamp"].Value, b.Value.Groups["stamp"].Value);
                if (order == 0) order = b.Value.Groups["legacy"].Success.CompareTo(a.Value.Groups["legacy"].Success);
                if (order == 0) order = ArchiveNumber(a.Value).CompareTo(ArchiveNumber(b.Value));
                return order;
            });
            for (int i = 0; i < archives.Count - kept; ++i) TryDelete(archives[i].Key);
        }

        static void TryDelete(string path)
        {
            try { File.Delete(path); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }

        static int ArchiveNumber(Match match)
        {
            return match.Groups["number"].Success ? Int32.Parse(match.Groups["number"].Value) : 0;
        }

    }
}
