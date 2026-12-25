// FEAT-GT7-793: the Rig page: GT7's data for the programs of a sim rig. GT7 has its own data output, the one the
// console has; Qubic Manager (belt tensioners, motion) and Sensit Cockpit (haptic seats) know it and only have to be
// switched to the game. SimHub and Simucube Tuner get the car's data from the renderer in their own forms
// (renderer/ryty_gpu/ryty_rig.h). Every switch is off at first: these programs move things.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

namespace RyGT
{
    static class RigPrograms
    {
        /// The switches, kept with GT7's other variables (the Advanced page shows them too). The first two are the
        /// renderer's; the launcher itself reads the others.
        public const string SimHub = "RYGT_RIG_SIMHUB", Pedal = "RYGT_RIG_PEDAL", PedalNoRevs = "RYGT_RIG_PEDAL_NO_REVS",
                            Qubic = "RYGT_RIG_QUBIC", Sensit = "RYGT_RIG_SENSIT";

        // ---- SimHub ----

        /// GT7's name in SimHub, for good: the same as in the definition and in the renderer (ryty_rig_core.h).
        public const string SimHubId = "b6d0a3b4-5a0e-4c0c-9d5b-7a1f5e7c1071";
        const string DefinitionName = "rygt-gt7.simdef";

        public static string SimHubLink(string localAppData)
        {
            return Path.Combine(localAppData, @"SimHub\ExternalSims\Registrations\" + SimHubId + ".simlink");
        }

        public static string LocalAppData()
        {
            return Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        }

        public static byte[] Definition()
        {
            using (var source = typeof(RigPrograms).Assembly.GetManifestResourceStream(DefinitionName))
            using (var copy = new MemoryStream()) { source.CopyTo(copy); return copy.ToArray(); }
        }

        /// Makes GT7 known to SimHub, or takes it out again: SimHub's manual asks a game to write a file with the
        /// path of its definition at each start. Returns the line for the log, or null.
        public static string RegisterSimHub(string root, string localAppData, bool on)
        {
            string link = SimHubLink(localAppData);
            if (!on)
            {
                if (!File.Exists(link)) return null;
                File.Delete(link);
                return "SimHub: GT7 is no longer registered.";
            }
            string definition = Path.Combine(root, @"user\simhub\" + DefinitionName);
            // Written only when they change: SimHub reads them while it runs.
            bool changed = WriteChanged(definition, Definition());
            changed |= WriteChanged(link, new UTF8Encoding(false).GetBytes(definition));
            return "SimHub: GT7 is " + (changed ? "" : "already ") + "registered (" + definition + ").";
        }

        // ---- Qubic Manager ----

        public static string QubicManager()
        {
            foreach (var view in new[] { RegistryView.Registry64, RegistryView.Registry32 })
                try
                {
                    using (var machine = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, view))
                    using (var key = machine.OpenSubKey(@"Software\MotionSystems\ForceSeatPM"))
                    {
                        string folder = key == null ? null : key.GetValue("InstallationPath") as string;
                        if (folder == null) continue;
                        string exe = Path.Combine(folder, "QubicManager.exe");
                        if (File.Exists(exe)) return exe;
                    }
                }
                catch (Exception) { }
            return null;
        }

        /// Qubic Manager can't see that GT7 runs (its GT7 is a console's): its manual's command picks the profile.
        public const string QubicArguments = "-- \"mosy://activate/Gran Turismo 7\"";

        static string ActivateQubic()
        {
            string exe = QubicManager();
            if (exe == null) return "Qubic Manager was not found: its Gran Turismo 7 profile was not switched on.";
            using (Process.Start(new ProcessStartInfo(exe, QubicArguments) { UseShellExecute = false, WorkingDirectory = Path.GetDirectoryName(exe) })) { }
            return "Qubic Manager was asked for its Gran Turismo 7 profile.";
        }

        static bool WriteChanged(string path, byte[] data)
        {
            if (File.Exists(path) && File.ReadAllBytes(path).SequenceEqual(data)) return false;
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            File.WriteAllBytes(path, data);
            return true;
        }

        /// When the launcher opens and when a switch is set. FIX-GT7-851: SimHub looks which game runs only in the
        /// moment a program starts, and reads a new registration seconds after it was written: made at the first
        /// start of the game it came too late, and that whole drive had no wind.
        public static void Announce(string root, List<EnvVar> env, Action<string> log)
        {
            if (On(env, SimHub)) Try(log, delegate { return RegisterSimHub(root, LocalAppData(), true); });
        }

        // ---- Sensit Cockpit ----

        const string CockpitAddress = "http://127.0.0.1:4884/settings/games/gt7";

        /// The device IP Cockpit has for GT7, from its settings page: "" none, null: not found on the page.
        public static string CockpitIp(string page)
        {
            var field = Regex.Match(page, "<input[^>]*\\bname=\"ip\"[^>]*>");
            if (!field.Success) return null;
            var value = Regex.Match(field.Value, "\\bvalue=\"([^\"]*)\"");
            return value.Success ? value.Groups[1].Value.Trim() : "";
        }

        /// FIX-GT7-851: without an address Cockpit asks at a placeholder (192.0.2.1), and the seat stays still although GT7
        /// is forced on. An empty one becomes this PC; one the player entered (a console) stays. ask: answers a page, given
        /// the form to send or null.
        public static string PointCockpitHere(Func<string, string> ask)
        {
            string ip = CockpitIp(ask(null));
            if (ip == null) return "Sensit Cockpit: its GT7 settings were not understood. Set the device IP to 127.0.0.1 there (Settings > Games > Gran Turismo 7).";
            if (ip == "127.0.0.1") return null;
            if (ip.Length > 0) return "Sensit Cockpit listens to GT7 at " + ip + ", not on this PC. For RyGT set the device IP to 127.0.0.1 there (Settings > Games > Gran Turismo 7).";
            ask("ip=127.0.0.1");
            return CockpitIp(ask(null)) == "127.0.0.1" ? "Sensit Cockpit: GT7's device IP was empty and is now 127.0.0.1 (this PC)."
                : "Sensit Cockpit did not take GT7's device IP. Set it to 127.0.0.1 there (Settings > Games > Gran Turismo 7).";
        }

        const string CockpitSwitch = "http://127.0.0.1:4884/games/gt7/force-active";

        /// What the button that comes back says: true: GT7 is on now, false: off now, null: something else.
        public static bool? CockpitState(string answer)
        {
            if (answer.IndexOf("Stop Forcing Active", StringComparison.OrdinalIgnoreCase) >= 0) return true;
            if (answer.IndexOf("Force Active", StringComparison.OrdinalIgnoreCase) >= 0) return false;
            return null;
        }

        /// Cockpit's own "Force Active" button for GT7. It is one button for both ways, and answers with what it
        /// became: pressed once more when that is the wrong way. press: answers one press.
        public static string SwitchCockpit(bool on, Func<string> press, out bool done)
        {
            done = false;
            for (int i = 0; i < 2; ++i)
            {
                bool? now = CockpitState(press());
                if (now == null) return "Sensit Cockpit answered in a way this launcher does not know; GT7 has to be switched on there by hand (Force Active).";
                if (now == on) { done = true; return "Sensit Cockpit: Gran Turismo 7 is " + (on ? "on." : "off again."); }
            }
            return "Sensit Cockpit did not switch Gran Turismo 7 " + (on ? "on." : "off.");
        }

        static string PressCockpit() { return AskCockpit(CockpitSwitch, ""); }

        /// form: what to send, or null to read the page.
        public static string AskCockpit(string address, string form)
        {
            var request = (HttpWebRequest)WebRequest.Create(address);
            request.Timeout = request.ReadWriteTimeout = 3000;
            request.Proxy = null;
            if (form != null)
            {
                byte[] data = Encoding.ASCII.GetBytes(form);
                request.Method = "POST";
                request.ContentType = "application/x-www-form-urlencoded";
                request.ContentLength = data.Length;
                request.Headers["HX-Request"] = "true";
                if (data.Length > 0) using (var body = request.GetRequestStream()) body.Write(data, 0, data.Length);
            }
            using (var response = request.GetResponse())
            using (var reader = new StreamReader(response.GetResponseStream(), Encoding.UTF8)) return reader.ReadToEnd();
        }

        // ---- A game's start and end ----

        /// This launcher forced GT7 on in Cockpit and has to let go. Also kept while the work of a start still runs.
        static volatile bool cockpitOn;
        static readonly ManualResetEvent idle = new ManualResetEvent(true);

        public static bool On(IEnumerable<EnvVar> env, string name)
        {
            foreach (var e in env)
                if (e.Name == name) return e.Enabled && e.Value.Length > 0 && e.Value != "0";
            return false;
        }

        /// Before GT7 starts. Nothing here may keep the game from starting.
        public static void Starting(string root, List<EnvVar> env, Action<string> log)
        {
            cockpitOn = false;
            Try(log, delegate { return RegisterSimHub(root, LocalAppData(), On(env, SimHub)); });
            bool qubic = On(env, Qubic), sensit = On(env, Sensit);
            if (!qubic && !sensit) return;
            idle.Reset();
            cockpitOn = sensit;
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    if (qubic) Try(log, ActivateQubic);
                    if (sensit) Try(log, delegate { return PointCockpitHere(form => AskCockpit(form == null ? CockpitAddress : CockpitAddress + "/device-ip", form)); });
                    if (sensit) Try(log, delegate
                    {
                        bool done = false;
                        try { return SwitchCockpit(true, PressCockpit, out done); }
                        // No answer in time: the press may have worked, so it is let go at the end all the same.
                        catch (WebException e) { done = e.Status == WebExceptionStatus.Timeout; throw; }
                        finally { cockpitOn = done; }
                    });
                }
                finally { idle.Set(); }
            });
        }

        /// After GT7 ended, or did not start: Cockpit finds other games by itself again.
        public static void Ended(Action<string> log)
        {
            idle.WaitOne(15000);
            if (!cockpitOn) return;
            bool done;
            Try(log, delegate { return SwitchCockpit(false, PressCockpit, out done); });
            cockpitOn = false;
        }

        public static string CockpitFault(WebException e)
        {
            var answer = e.Response as HttpWebResponse;
            if (answer != null) return "Sensit Cockpit refused (" + (int)answer.StatusCode + "): switch Gran Turismo 7 on and off there by hand (Force Active).";
            return e.Status == WebExceptionStatus.Timeout ? "Sensit Cockpit did not answer in time." : "Sensit Cockpit is not running: Gran Turismo 7 was not switched there.";
        }

        static void Try(Action<string> log, Func<string> action)
        {
            string line;
            try { line = action(); }
            catch (WebException e) { line = CockpitFault(e); }
            catch (Exception e) { line = "Rig: " + e.Message; }
            if (line != null) log(line);
        }
    }

    partial class LoaderForm
    {
        /// The window is open (not for snapshots and tests, which only draw it).
        internal void AnnounceRig()
        {
            if (state.Ready(GameKind.GT7))
                RigPrograms.Announce(state.RootOf(GameKind.GT7), SettingsOf(GameKind.GT7).Env, delegate { });
        }

        void BuildRigPage()
        {
            var page = NewPage("Rig", "Rig", "Belt tensioners, motion, haptic seats, wind, shakers and pedals: GT7's data for the programs that run them. " +
                "The first time, start with the effects low and a hand near the emergency stop. Changes apply at the next game start.");

            var belts = Section(page, "Belt tensioner and motion: Qubic Manager");
            belts.Controls.Add(RigSwitch(RigPrograms.Qubic, "Switch Qubic Manager to Gran Turismo 7 when the game starts"));
            belts.Controls.Add(Hint("GT7 sends Qubic Manager what the console sends; its Gran Turismo 7 profile finds the game on this PC by itself. " +
                "Qubic Manager can't see GT7 start, so its profile has to be switched on: with this, or by hand." +
                (RigPrograms.QubicManager() == null ? " Qubic Manager was not found on this PC." : "") +
                " While that profile is on, the belts work in every race, with this switch on or off."));

            var seat = Section(page, "Haptic seat: Sensit Cockpit");
            seat.Controls.Add(RigSwitch(RigPrograms.Sensit, "Switch Sensit Cockpit to Gran Turismo 7 when the game starts (experimental)"));
            seat.Controls.Add(Hint("Once, in Cockpit, on its Gran Turismo 7 page: turn on the effects you want; at first only wheel slip is on. " +
                "With this switch the launcher sets GT7's device IP in Cockpit to this PC if it is empty, presses Cockpit's Force Active button for GT7, and lets go when the game ends, if the launcher is still open then. " +
                "If a new Cockpit version no longer takes it, press Force Active there yourself."));

            var simhub = Section(page, "Wind, shakers and dashboards: SimHub");
            simhub.Controls.Add(RigSwitch(RigPrograms.SimHub, "Send the car's data to SimHub"));
            simhub.Controls.Add(Hint("SimHub 9.11.5 or later. The launcher registers the game there as \"Gran Turismo 7 (RyGT)\" and SimHub picks it when GT7 runs. " +
                "SimHub then drives everything you have set up in it: fans, bass shakers, dashboards. Its own \"Gran Turismo 7\" is for a console and is not needed. " +
                "Game updates 1.71 and 1.73."));

            var pedal = Section(page, "Simucube ActivePedal: Simucube Tuner");
            pedal.Controls.Add(RigSwitch(RigPrograms.Pedal, "Send the car's data to Simucube Tuner"));
            pedal.Controls.Add(RigSwitch(RigPrograms.PedalNoRevs, "No engine rumble on the pedal in GT7"));
            pedal.Controls.Add(Hint("For the pedal's own effects: ABS, revs, traction control, wheel lock and G forces, as its profile in Tuner sets them. " +
                "Keep Tuner running. Don't let SimHub drive the pedal's effects at the same time. " +
                "Without engine rumble Tuner does not get the engine's revs from GT7, so shift lights that Tuner drives stay dark. Game updates 1.71 and 1.73."));
        }

        /// A switch kept as one of GT7's variables: 1 on, without the entry off. The Advanced page shows the same
        /// variables: each page reads them again when it is shown.
        ToggleRow RigSwitch(string name, string text)
        {
            return Gt7Switch("Rig", name, text, RigPrograms.On, delegate { RigPrograms.Announce(root, SettingsOf(GameKind.GT7).Env, delegate { }); }); // FIX-GT7-851
        }

        /// RigSwitch on any page (FEAT-GT7-334). on: whether the game would take the variable as on; saved: after a change.
        ToggleRow Gt7Switch(string page, string name, string text, Func<IEnumerable<EnvVar>, string, bool> on, Action saved)
        {
            var row = new ToggleRow { Text = text, Name = name, Checked = on(SettingsOf(GameKind.GT7).Env, name) };
            bool reading = false;
            pages[page].VisibleChanged += delegate
            {
                reading = true;
                try { row.Checked = on(SettingsOf(GameKind.GT7).Env, name); }
                finally { reading = false; }
            };
            row.CheckedChanged += delegate
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                s.Env.RemoveAll(e => e.Name == name);
                if (row.Checked) s.Env.Add(new EnvVar { Enabled = true, Name = name, Value = "1" });
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
                if (saved != null) saved();
            };
            return row;
        }
    }
}
