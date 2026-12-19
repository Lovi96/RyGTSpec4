using System;
using System.IO;
using System.Text;

namespace RyGT
{
    static class LoggingTests
    {
        [System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true, CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
        static extern bool CreateHardLink(string fileName, string existingFileName, IntPtr securityAttributes);

        static void Check(bool value, string message)
        {
            if (!value) throw new Exception(message);
        }

        static int Main()
        {
            Check(LogFiles.Levels.Length == 5 && LogFiles.LevelIndex("Critical") == 4, "Critical merged into Error");
            Check(LogFiles.LevelIndex(null) == 3 && LogFiles.LevelIndex("bad") == 3, "Warning default");
            string root = Path.Combine(Path.GetTempPath(), "RyGT-logging-test-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(root);
            try
            {
                string launchRoot = Path.Combine(root, "launch");
                LogFiles.PrepareRuntimeLogs(launchRoot, "CUSA03220");
                Check(Directory.GetFiles(Path.Combine(launchRoot, "logs", "CUSA03220")).Length == 2, "first launch creates exactly two files");
                File.WriteAllText(Path.Combine(launchRoot, "logs", "CUSA03220", "stdout.log"), "keep");
                LogFiles.PrepareRuntimeLogs(launchRoot, "CUSA03220");
                // FIX-RT-152: stderr.log stayed empty, so it is not archived.
                Check(Directory.GetFiles(Path.Combine(launchRoot, "logs", "CUSA03220")).Length == 3, "second launch archives the log with output only");
                Check(Array.Exists(Directory.GetFiles(Path.Combine(launchRoot, "logs", "CUSA03220")), path => File.ReadAllText(path) == "keep"), "previous output retained");
                for (int repeat = 0; repeat < 3; ++repeat) LogFiles.PrepareRuntimeLogs(launchRoot, "CUSA03220");
                Check(Directory.GetFiles(Path.Combine(launchRoot, "logs", "CUSA03220")).Length == 3, "empty logs never pile up");
                File.WriteAllText(Path.Combine(launchRoot, "stderr.log"), "");
                LogFiles.Prepare(launchRoot, "stderr.log", "CUSA03220");
                Check(!File.Exists(Path.Combine(launchRoot, "stderr.log")) &&
                      Directory.GetFiles(Path.Combine(launchRoot, "logs", "CUSA03220"), "stderr-*").Length == 0, "an empty legacy log is removed, not archived");
                foreach (string name in new[] { "stdout.log", "stderr.log", "setup.log" })
                {
                    File.WriteAllText(Path.Combine(root, name), "legacy");
                    Directory.CreateDirectory(Path.Combine(root, "logs", "CUSA03220"));
                    File.WriteAllText(Path.Combine(root, "logs", "CUSA03220", name), "old");
                    string active = LogFiles.Prepare(root, name, "CUSA03220");
                    Check(!File.Exists(active) && !File.Exists(Path.Combine(root, name)), "rotate and migrate before writing");
                    File.WriteAllText(active, "new");
                    for (int repeat = 0; repeat < 10; ++repeat)
                    {
                        active = LogFiles.Prepare(root, name, "CUSA03220");
                        File.WriteAllText(active, "new-" + repeat);
                    }
                    var archives = Array.FindAll(Directory.GetFiles(Path.Combine(root, "logs", "CUSA03220")),
                        path => Path.GetFileName(path).StartsWith(Path.GetFileNameWithoutExtension(name) + "-", StringComparison.Ordinal) &&
                                Path.GetExtension(path) == Path.GetExtension(name)); // FIX-RT-026
                    Check(archives.Length == 12, "every prior log retained");
                    Check(Array.Exists(archives, path => File.ReadAllText(path) == "legacy"), "legacy contents retained");
                    Check(Array.Exists(archives, path => File.ReadAllText(path) == "old"), "prior contents retained");
                }
                var assembly = System.Reflection.Assembly.LoadFrom(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "RyGTLauncher.exe"));
                var settingsType = assembly.GetType("RyGT.Settings", true);
                string ini = Path.Combine(root, "CUSA03220.RyGT.ini"); // FEAT-GTS-291: GT Sport's settings file
                var settings = Activator.CreateInstance(settingsType, new object[] { ini });
                var levelField = settingsType.GetField("StdoutLevel");
                Check((string)levelField.GetValue(settings) == "Warning", "launcher default is Warning");
                levelField.SetValue(settings, "Debug");
                settingsType.GetMethod("Save").Invoke(settings, null);
                var restored = Activator.CreateInstance(settingsType, new object[] { ini });
                Check((string)levelField.GetValue(restored) == "Debug", "launcher level persists");
                File.WriteAllText(ini, "stdout_level=invalid");
                restored = Activator.CreateInstance(settingsType, new object[] { ini });
                Check((string)levelField.GetValue(restored) == "Warning", "invalid launcher level falls back to Warning");
                string directory = Path.Combine(root, "logs", "CUSA03220");
                File.WriteAllText(Path.Combine(directory, "stdout-same.log"), "keep");
                Check(Path.GetFileName(LogFiles.ArchiveName(directory, "stdout.log", "same")) == "stdout-same-1.log", "timestamp collision suffix");
                Check(Path.GetFileName(LogFiles.ArchiveName(directory, "stdout.log", "other")) == "stdout-other.log", "archive keeps the .log extension");
                Check(File.ReadAllText(Path.Combine(directory, "stdout-same.log")) == "keep", "archive never overwritten");
                // FIX-RT-152: only the ArchivesKept newest archives of a log stay; other files are not touched.
                string pruned = Path.Combine(root, "pruned");
                Directory.CreateDirectory(pruned);
                int made = LogFiles.ArchivesKept + 5;
                for (int minute = 0; minute < made; ++minute) // one session a minute from 12:00
                    File.WriteAllText(Path.Combine(pruned, "stdout-20261120T12" + minute.ToString("00") + "00000Z.log"), "session " + minute);
                File.WriteAllText(Path.Combine(pruned, "stdout-20261101T120000000Z-legacy.log"), "legacy");
                File.WriteAllText(Path.Combine(pruned, "stdout-20261120T130000000Z.log"), ""); // an older launcher's empty archive
                string[] others = { "stdout.log.20261001T120000000Z", "stdout-notes.log", "stderr-20261001T120000000Z.log", "camera-validation.log" };
                foreach (string other in others) File.WriteAllText(Path.Combine(pruned, other), "other");
                LogFiles.PruneArchives(pruned, "stdout.log", LogFiles.ArchivesKept);
                var kept = Directory.GetFiles(pruned, "stdout-2026*");
                Check(kept.Length == LogFiles.ArchivesKept && !File.Exists(Path.Combine(pruned, "stdout-20261120T130000000Z.log")),
                      "archives beyond ArchivesKept, and empty ones, are deleted");
                string oldestKept = "stdout-20261120T12" + (made - LogFiles.ArchivesKept).ToString("00");
                Check(Array.TrueForAll(kept, path => string.CompareOrdinal(Path.GetFileName(path), oldestKept) > 0), "the oldest go first");
                Check(Array.TrueForAll(others, other => File.Exists(Path.Combine(pruned, other))), "other files are kept");
                // Made in this order within one millisecond: by name, "-1" would sort before the first one and "-10" before "-2".
                string sameMillisecond = Path.Combine(root, "same-millisecond");
                Directory.CreateDirectory(sameMillisecond);
                string[] inOrder = { "stdout-20261001T120000000Z-legacy.log", "stdout-20261001T120000000Z.log", "stdout-20261001T120000000Z-1.log",
                                   "stdout-20261001T120000000Z-2.log", "stdout-20261001T120000000Z-10.log", "stdout-20261001T120000001Z.log" };
                foreach (string file in inOrder) File.WriteAllText(Path.Combine(sameMillisecond, file), file);
                for (int left = inOrder.Length - 1; left > 0; --left)
                {
                    LogFiles.PruneArchives(sameMillisecond, "stdout.log", left);
                    Check(!File.Exists(Path.Combine(sameMillisecond, inOrder[inOrder.Length - 1 - left])) &&
                          File.Exists(Path.Combine(sameMillisecond, inOrder[inOrder.Length - left])), "archives go in the order they were made");
                }
                // FIX-RT-073, FIX-RT-166: under RecompLauncher the last session's logs are logs\last-session.log, one
                // newer file with setup.log, stdout.log and stderr.log, the crash report and exit line last; never otherwise.
                string session = Path.Combine(root, "session"), lastSession = Path.Combine(session, "logs", LogFiles.LastSessionName);
                string sessionLogs = Path.Combine(session, "logs", "CUSA24769");
                string before = Environment.GetEnvironmentVariable("RECOMPLAUNCHER");
                try
                {
                    LogFiles.PrepareRuntimeLogs(session, "CUSA24769");
                    File.WriteAllText(Path.Combine(sessionLogs, "stdout.log"), "first session\n");
                    File.WriteAllText(Path.Combine(sessionLogs, "setup.log"), "launcher lines\n");
                    File.WriteAllText(Path.Combine(sessionLogs, "stderr.log"), "FATAL (no handler took it): exception 0xc0000005");
                    Environment.SetEnvironmentVariable("RECOMPLAUNCHER", null);
                    Check(LogFiles.WriteLastSession(session, "CUSA24769", "title", "exit line") == null && !File.Exists(lastSession), "no last-session.log without RecompLauncher");
                    Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                    Check(LogFiles.WriteLastSession(session, "CUSA24769", "title", "exit line") == lastSession, "last-session.log is written");
                    string text = File.ReadAllText(lastSession);
                    int setup = text.IndexOf("launcher lines"), stdout = text.IndexOf("first session"), stderr = text.IndexOf("FATAL"), exit = text.IndexOf("exit line");
                    Check(text.StartsWith("title") && setup > 0 && stdout > setup && stderr > stdout && exit > stderr &&
                          text.TrimEnd().EndsWith("exit line"), "last-session.log holds setup.log, stdout.log, stderr.log, then the exit line");
                    Check(File.GetLastWriteTimeUtc(lastSession) >= File.GetLastWriteTimeUtc(Path.Combine(sessionLogs, "setup.log")),
                          "last-session.log is newer than setup.log");
                    LogFiles.PrepareRuntimeLogs(session, "CUSA24769"); // the next start archives stdout.log
                    Check(File.ReadAllText(lastSession).Contains("first session"), "last-session.log keeps its session when the next one starts");
                    File.WriteAllText(Path.Combine(sessionLogs, "stdout.log"), "second session");
                    LogFiles.WriteLastSession(session, "CUSA24769", "title", "exit line");
                    text = File.ReadAllText(lastSession);
                    Check(text.Contains("second session") && !text.Contains("first session") && text.Contains("(empty)"),
                          "last-session.log follows the newest session; an empty stderr.log says so");
                    Check(Array.Exists(Directory.GetFiles(sessionLogs), path => File.ReadAllText(path) == "first session\n"),
                          "the archived log is untouched");
                    // An older launcher's last-session.log, a hard link to a session's stdout.log since archived, is
                    // replaced; the archive keeps its text.
                    string linked = Path.Combine(sessionLogs, "stdout-20261201T000000000Z.log");
                    File.WriteAllText(linked, "linked session\n");
                    File.Delete(lastSession);
                    Check(CreateHardLink(lastSession, linked, IntPtr.Zero), "test setup: hard link");
                    LogFiles.WriteLastSession(session, "CUSA24769", "title", "exit line");
                    Check(File.ReadAllText(linked) == "linked session\n" && File.ReadAllText(lastSession).Contains("second session"),
                          "an old hard-linked last-session.log is replaced, its archive untouched");
                    // A log over the limit goes in from its end, from a whole line.
                    var big = new System.Text.StringBuilder();
                    big.Append("old line\n");
                    while (big.Length <= LogFiles.LastSessionPartLimit) big.Append(new string('x', 1023)).Append('\n');
                    big.Append("last line\n");
                    File.WriteAllText(Path.Combine(sessionLogs, "stdout.log"), big.ToString());
                    LogFiles.WriteLastSession(session, "CUSA24769", "title", "exit line");
                    text = File.ReadAllText(lastSession);
                    Check(!text.Contains("old line") && text.Contains("last line") && text.Contains("(its last 4 MiB of 4 MiB)") &&
                          new FileInfo(lastSession).Length < LogFiles.LastSessionPartLimit + 4096, "a long log goes in from its end");
                }
                finally { Environment.SetEnvironmentVariable("RECOMPLAUNCHER", before); }
            }
            finally { Directory.Delete(root, true); }
            Console.WriteLine("PASS: Warning default, settings persistence, migration, rotation without empty logs, and pruning");
            return 0;
        }
    }
}
