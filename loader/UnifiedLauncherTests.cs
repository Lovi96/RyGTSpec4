// FEAT-GTS-290: checks of the launcher for both games: RyGT-Launcher.ini (the game picked last and each
// game's folder), each game's settings file read and written as its own launcher did, the accent
// colours, and the pages built for each game and after switching. Built with test-launcher.cmd.
// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Reflection;

namespace RyGT
{
    static class UnifiedLauncherTests
    {
        static int checks;
        static void Check(bool value, string message)
        { checks++; if (!value) throw new Exception(message); }

        static string Folder(string root, string name)
        {
            string path = Path.Combine(root, name);
            Directory.CreateDirectory(path);
            return path;
        }

        static void StateChecks(string root)
        {
            // A RyGTS folder: GT Sport is the default. FEAT-RT-005: both games' folder is the launcher's,
            // and GT7 is ready there once GT7's files are in it.
            string gts = Folder(root, "RyGTS");
            var state = new LauncherState(gts);
            Check(state.Last == GameKind.GTSport, "A RyGTS folder starts with GT Sport");
            Check(state.RootOf(GameKind.GTSport) == gts && state.RootOf(GameKind.GT7) == gts, "Both games' folder is the launcher's");
            Check(state.Ready(GameKind.GTSport) && !state.Ready(GameKind.GT7), "Only GT Sport is ready without GT7's files");
            Check(state.FormerGt7Root() == null, "No former GT7 folder");
            Check(!File.Exists(Path.Combine(gts, LauncherState.FileName)), "Reading writes nothing");
            Directory.CreateDirectory(Path.Combine(gts, "libs"));
            File.WriteAllText(Path.Combine(gts, "libs", "libSceTextToSpeech.prx"), "");
            Check(new LauncherState(gts).Ready(GameKind.GT7), "GT7 is ready once its stubs are in the launcher's folder");
            File.Delete(Path.Combine(gts, "libs", "libSceTextToSpeech.prx"));
            // A GT7 folder an older launcher saved (gt7_root): ignored, shown as the former folder; other lines survive.
            string gt7 = Folder(root, "ryGT7");
            File.WriteAllText(Path.Combine(gt7, "RyGT7.ini"), "game=\n");
            File.WriteAllText(Path.Combine(gts, LauncherState.FileName), "# a comment\nfuture=1\ngt7_root=" + gt7 + "\n");
            state = new LauncherState(gts);
            state.SetRoot(GameKind.GT7, gts + "\\other");
            Check(state.RootOf(GameKind.GT7) == gts && state.FormerGt7Root() == gt7, "A saved GT7 folder is ignored and named as the former one");
            state.Last = GameKind.GT7;
            state.Save();
            var text = File.ReadAllText(Path.Combine(gts, LauncherState.FileName));
            Check(text.Contains("game=gt7") && text.Contains("gt7_root=" + gt7) && text.Contains("gts_root=\r\n"), "Saved: game, the old GT7 folder kept as it was");
            Check(text.Contains("# a comment") && text.Contains("future=1"), "Unknown lines kept");
            var again = new LauncherState(gts);
            Check(again.Last == GameKind.GT7 && again.RootOf(GameKind.GT7) == gts, "Read back");
            // GT Sport's folder is the launcher's own and can't be changed outside a transient session.
            again.SetRoot(GameKind.GTSport, gt7);
            Check(again.Setting(GameKind.GTSport) == "" && again.RootOf(GameKind.GTSport) == gts && again.Ready(GameKind.GTSport),
                  "GT Sport's folder stays the launcher's");
            File.WriteAllText(Path.Combine(gts, LauncherState.FileName), "game=gts\ngts_root=" + gt7 + "\n");
            Check(new LauncherState(gts).RootOf(GameKind.GTSport) == gts, "A saved GT Sport folder is ignored");
            // FIX-RT-007: --game (snapshots, --setup --game) is transient, and it ignores saved folders too.
            File.WriteAllText(Path.Combine(gts, LauncherState.FileName), "game=gt7\ngts_root=" + gt7 + "\ngt7_root=" + gt7 + "\n");
            var forced = new LauncherState(gts) { Transient = true };
            Check(forced.RootOf(GameKind.GT7) == gts && forced.RootOf(GameKind.GTSport) == gts && forced.FormerGt7Root() == gt7,
                  "--game ignores the saved folders and still names the former GT7 folder");
            string empty = Folder(root, "emptyGT7");
            File.WriteAllText(Path.Combine(gts, LauncherState.FileName), "gt7_root=" + empty + "\n");
            Check(new LauncherState(gts).FormerGt7Root() == null, "An empty former GT7 folder is not named");
            // A transient session may still point GT Sport elsewhere. FEAT-GTS-291: GT Sport may use the
            // ryGT7 folder too, every name either game writes there follows its serial.
            var pointed = new LauncherState(gts) { Transient = true };
            pointed.SetRoot(GameKind.GTSport, gt7);
            Check(pointed.Ready(GameKind.GTSport), "GT Sport in a ryGT7 folder is ready");
            // The launcher inside a ryGT7 folder: GT7 is the default, and both games' folder is the launcher's.
            var inside = new LauncherState(gt7);
            Check(inside.Last == GameKind.GT7 && inside.RootOf(GameKind.GT7) == gt7 && inside.RootOf(GameKind.GTSport) == gt7 &&
                  inside.Ready(GameKind.GT7) && inside.Ready(GameKind.GTSport), "A ryGT7 folder starts with GT7, and GT Sport may share it");
            // One folder for both, as set: GT7's folder set to GT Sport's (the launcher's), both ready.
            var shared = new LauncherState(gts) { Transient = true };
            File.WriteAllText(Path.Combine(gts, "GTSport.exe"), "MZ");
            File.WriteAllText(Path.Combine(gts, "GT7.exe"), "MZ");
            shared.SetRoot(GameKind.GTSport, gts); // the RyGT-Launcher.ini above names another one
            shared.SetRoot(GameKind.GT7, gts);
            Check(shared.RootOf(GameKind.GT7) == gts && shared.RootOf(GameKind.GTSport) == gts &&
                  shared.Ready(GameKind.GT7) && shared.Ready(GameKind.GTSport), "Both games in one folder are ready");
            File.Delete(Path.Combine(gts, "GTSport.exe"));
            File.Delete(Path.Combine(gts, "GT7.exe"));
            // Transient (tests, --setup --game): never written.
            var transient = new LauncherState(root) { Transient = true };
            transient.Save();
            Check(!File.Exists(Path.Combine(root, LauncherState.FileName)), "Transient state is not saved");
            Check(GameInfo.Parse("GTS") == GameKind.GTSport && GameInfo.Parse("gt7") == GameKind.GT7 && GameInfo.Parse("gt6") == null, "--game values");
            // FEAT-RT-042: GT7's screen shape as RYGT_ASPECT / SHADGT_ASPECT.
            Check(RenderResolution.ScreenShape("auto", new Size(1920, 1200)) == "1920:1200", "Match the window: a 16:10 window passes 1920:1200");
            Check(RenderResolution.ScreenShape("auto", new Size(2560, 1080)) == "2560:1080", "Match the window: an ultrawide output passes its own shape");
            Check(RenderResolution.ScreenShape("auto", new Size(1920, 1080)) == "16:9", "Match the window: a 16:9 output is the game's 16:9");
            Check(RenderResolution.ScreenShape("16:10", Size.Empty) == "16:10" && RenderResolution.ScreenShape("4:3", Size.Empty) == "4:3", "A chosen shape is passed as saved");
            Check(RenderResolution.ScreenShape(null, Size.Empty) == "16:9" && RenderResolution.ScreenShape("16:9", Size.Empty) == "16:9" &&
                  RenderResolution.ScreenShape("wide", Size.Empty) == "16:9", "No, 16:9 or an unknown shape is 16:9");
        }

        static void SettingsChecks(string root)
        {
            // FEAT-GTS-291: each game's settings file is named after its serial.
            Check(GameInfo.GTSport.IniPath(@"X:\g") == @"X:\g\CUSA03220.RyGT.ini" && GameInfo.GT7.IniPath(@"X:\g") == @"X:\g\CUSA24769.RyGT.ini",
                  "<serial>.RyGT.ini");
            // GT Sport: its settings (RyGT.ini as RyGTS 0.2.2 wrote it, renamed) come back byte for byte.
            string gts = Folder(root, "settings-gts");
            string ini = GameInfo.GTSport.IniPath(gts);
            string old = "game=D:\\GTS\\CUSA03220\r\nupdate=D:\\GTS\\CUSA03220-patch\r\nmodules=D:\\fw\\sys_modules\r\nfonts=\r\n" +
                         "stdout_level=Info\r\nhdd_streaming=1\r\nshow_advanced=1\r\nprompt_obsolete=0\r\nenv=1|SHADGT_PARALLEL_WORKERS=4\r\n";
            File.WriteAllText(ini, old);
            var settings = new Settings(ini);
            Check(settings.Game == "D:\\GTS\\CUSA03220" && settings.HddStreaming && settings.ShowAdvanced && !settings.PromptObsolete &&
                  settings.Env.Count == 1 && settings.StdoutLevel == "Info", "GT Sport's RyGT.ini read");
            settings.Save();
            Check(File.ReadAllText(ini) == old, "GT Sport's settings written as before");
            Check(!settings.IsGt7, "CUSA03220.RyGT.ini is GT Sport's");
            // GT7: RyGT7.ini as ryGT7 0.1.6 wrote it, merged with online play's keys from RyGT.ini.
            string gt7 = Folder(root, "settings-gt7");
            string ini7 = GameInfo.GT7.IniPath(gt7);
            string old7 = "game=E:\\GT7\\CUSA24769\r\nupdate=\r\nmodules=E:\\fw\r\nfonts=E:\\fw\\fonts\r\nstdout_level=Warning\r\nshow_advanced=0\r\nenv=0|RYGT_NEO=1\r\n";
            File.WriteAllText(ini7, old7 + "online=1\r\nonline_id=Racer\r\n");
            var settings7 = new Settings(ini7);
            Check(settings7.IsGt7 && settings7.Game == "E:\\GT7\\CUSA24769" && settings7.Env.Count == 1, "GT7's settings read");
            settings7.Save();
            Check(File.ReadAllText(ini7) == old7 + "online=1\r\nonline_id=Racer\r\n", "GT7's written as before (no GT Sport lines), online play's keys kept");
            Check(!File.Exists(Path.Combine(gt7, "RyGT.ini")), "No copy of GT7's values in RyGT.ini any more");
            settings7.StdoutLevel = "Error";
            settings7.Save();
            OnlinePlay.WriteIni(gt7, new Dictionary<string, string> { { "online_id", "Other" } });
            string both = File.ReadAllText(ini7);
            Check(both.Contains("stdout_level=Error") && both.Contains("online_id=Other") && !both.Contains("online_id=Racer") && both.Contains("online=1"),
                  "The launcher's and online play's settings share GT7's file");
            // A game without a folder keeps its values in memory and writes nothing.
            var none = new Settings(null);
            none.Game = "x";
            none.Save();
            Check(none.Game == "x", "A folderless game's settings stay in memory");
        }

        static void AccentChecks()
        {
            Color red = GameInfo.GTSport.Accent, blue = GameInfo.GT7.Accent;
            Check(red.R > red.B * 3 && GameInfo.GTSport.AccentText.R > GameInfo.GTSport.AccentText.B, "GT Sport is red");
            Check(blue.B > blue.R * 3 && GameInfo.GT7.AccentText.B > GameInfo.GT7.AccentText.R, "GT7 is blue");
            var half = Anim.Mix(red, blue, 0.5f);
            Check(half.R == (red.R + blue.R) / 2 && Math.Abs(half.B - (red.B + blue.B) / 2) <= 1, "The fade passes half way");
            Check(Anim.Mix(red, blue, 0) == Color.FromArgb(red.ToArgb()) && Anim.Mix(red, blue, 1).ToArgb() == blue.ToArgb(), "The fade ends on the colours");
        }

        // FIX-RT-095: Proton replaces Segoe UI with Times New Roman and lacks Bahnschrift, Consolas and the icon font;
        // the launcher takes only a family that GDI+ really makes, else Tahoma.
        static void FontChecks()
        {
            Check(!Dark.IsFamily("Times New Roman", "Segoe UI") && Dark.IsFamily("Segoe UI", "segoe ui"), "A font made from another family is not the one asked for");
            Check(Dark.Installed(Dark.Fallback), "Tahoma is installed");
            Check(!Dark.Installed("RyGT No Such Font") && Dark.FamilyOf("RyGT No Such Font") == Dark.Fallback, "A missing family falls back to Tahoma");
            using (var ui = Dark.Ui(9f)) Check(ui.Name == Dark.UiFamily && Dark.Installed(ui.Name), "The text font is an installed family");
            using (var semibold = Dark.Semibold(9f))
                Check(Dark.Installed("Segoe UI Semibold") ? semibold.Name == "Segoe UI Semibold" : semibold.Bold && semibold.Name == Dark.Fallback,
                      "Semibold text, or Tahoma in bold");
            Check(Dark.Installed(Dark.Caps(9f).Name), "The capitals font is an installed family");
            using (var mono = Dark.Mono(9f))
                Check(Dark.Installed(mono.Name) || mono.Name == FontFamily.GenericMonospace.Name, "The monospace font is an installed family");
            using (var bitmap = new Bitmap(46, 46))
            using (var g = Graphics.FromImage(bitmap))
            {
                Dark.PaintGear(g, new Rectangle(0, 0, 46, 46), Color.White, 13f);
                int lit = 0;
                for (int y = 0; y < 46; ++y) for (int x = 0; x < 46; ++x) if (bitmap.GetPixel(x, y).A > 0) lit++;
                Check(lit > 60 && bitmap.GetPixel(23, 23).A == 0 && bitmap.GetPixel(2, 2).A == 0, "The drawn gear is a ring with a hole, inside the button");
            }
            // FIX-RT-097: under plain Wine Tahoma and its linked fonts lack the hair space, the arrows and the triangles.
            Check(Dark.LinkedFamily("MSGOTHIC.TTC,MS UI Gothic") == "MS UI Gothic" && Dark.LinkedFamily("SIMSUN.TTC,SimSun,128,96") == "SimSun" &&
                  Dark.LinkedFamily("SEGUISYM.TTF") == null && Dark.LinkedFamily(null) == null, "A SystemLink entry gives its family");
            Check(Dark.Draws('A') && Dark.Or("A", "b") == "A", "The fonts draw letters");
            Check(Dark.Spaced("AB") == (Dark.Draws('\u200A') ? "A\u200AB" : "AB"), "Spaced capitals have a hair space only where it is drawn");
            Check(Dark.Or("\u2192", "\u00BB") == Dark.Arrow && (Wine.Detected || Dark.Arrow == "\u2192"), "Windows keeps its arrow");
            using (var bitmap = new Bitmap(14, 18))
            using (var g = Graphics.FromImage(bitmap))
            using (var font = Dark.Ui(9f))
            {
                Dark.DrawTriangle(g, true, font, new Rectangle(0, 0, 14, 18), Color.White,
                                  System.Windows.Forms.TextFormatFlags.HorizontalCenter | System.Windows.Forms.TextFormatFlags.VerticalCenter);
                int lit = 0;
                for (int y = 0; y < 18; ++y) for (int x = 0; x < 14; ++x) if (bitmap.GetPixel(x, y).A > 0) lit++;
                Check(lit > 4 && lit < 14 * 18 / 2, "A folding row's triangle is drawn");
            }
        }

        static List<string> Pages(LoaderForm form)
        {
            var pages = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(form);
            return pages.Keys.ToList();
        }

        static void CheckSceneSelector(LoaderForm form, GameInfo game, string root)
        {
            var pages = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(form);
            // FEAT-RT-154: both games' Game page has the Player section.
            Check(pages["Game"].Controls.Find("PlayerName", true).Length == 1 &&
                  ((System.Windows.Forms.ComboBox)pages["Game"].Controls.Find("PlayerCountry", true).Single()).Items.Count > 200,
                  "The Game page has the player name and country");
            var display = pages["Display"];
            var scene = (System.Windows.Forms.ComboBox)display.Controls.Find("SceneResolution", true).Single();
            var output = (System.Windows.Forms.ComboBox)display.Controls.Find("OutputResolution", true).Single();
            Check((string)scene.SelectedItem == "Game default", "Existing profiles use the game's scene size");
            Check(output.Items.Contains("3840 x 2160"), "4K is a selectable window size");
            // FEAT-RT-042, FIX-RT-049: the screen shape, what reaches each game, and older profiles.
            var shape = (System.Windows.Forms.ComboBox)display.Controls.Find("ScreenShape", true).Single();
            var shapePreview = display.Controls.Find("ScenePreview", true).Single();
            var launch = typeof(LoaderForm).GetMethod("ConfigureDisplayLaunch", BindingFlags.NonPublic | BindingFlags.Static);
            Func<string, System.Diagnostics.ProcessStartInfo> configured = preset => {
                var start = new System.Diagnostics.ProcessStartInfo();
                foreach (string name in new[] { "RYGT_ASPECT", "SHADGT_ASPECT", "RYGT_NATIVE_4K", "SHADGT_PATCH", "RYGT_PATCH",
                                                "RYGT_NEO", "SHADGT_NEO", "SHADGT_PS4_PRO", "SHADGT_WIDE_SCENE", "SHADGT_UI_HIRES", "RYGT_TALL_SCENE" })
                    start.EnvironmentVariables.Remove(name);
                if (preset != null) start.EnvironmentVariables["SHADGT_ASPECT"] = preset;
                launch.Invoke(null, new object[] { start, root, game, new List<EnvVar>() });
                return start;
            };
            bool sport = game.Kind == GameKind.GTSport;
            // FEAT-RT-096: the page names the key of the in-game camera menu, whose settings are not here.
            var cameraHint = display.Controls.Find("CameraHint", true).Single();
            Check(cameraHint.Text.Contains("F4") && cameraHint.Text.Contains("field of view") &&
                  cameraHint.Text.Contains("presets per car") == sport, "The Display page names the camera menu's key for " + game.TitleId);
            // FIX-RT-050: the same two rows for both games; a wider shape is rendered natively by default.
            var widePicture = (System.Windows.Forms.ComboBox)display.Controls.Find("WidePicture", true).Single();
            Check(shape.Enabled && shape.SelectedIndex == 0 && shape.Items.Count == 6 &&
                  shape.Items.Contains("16:10") && shape.Items.Contains("4:3") && shape.Items.Contains("32:9"),
                  "Screen shape starts at 16:9; both games list the same shapes");
            Check(widePicture.Enabled && widePicture.Items.Count == 2 && widePicture.SelectedIndex == 0 &&
                  ((string)widePicture.SelectedItem).StartsWith("Native") && ((string)widePicture.Items[1]).Contains("old method"),
                  "Shape rendering starts at Native; Stretched is named the old method");
            var plain = configured(null);
            Check(plain.EnvironmentVariables["SHADGT_ASPECT"] == "16:9" &&
                  plain.EnvironmentVariables["RYGT_ASPECT"] == (sport ? null : "16:9") &&
                  (!sport || plain.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "0"), "16:9 reaches " + game.TitleId);
            output.SelectedItem = "3440 x 1440";
            // A shape saved by a launcher before 0.3.20 (GPU.aspect_ratio) is shown and reaches the game.
            string fresh = File.ReadAllText(game.ConfigPath(root));
            Check(!fresh.Contains("screen_aspect"), "No screen shape was chosen yet");
            string older = fresh.Contains("\"aspect_ratio\"")
                ? System.Text.RegularExpressions.Regex.Replace(fresh, "\"aspect_ratio\":\"[^\"]*\"", "\"aspect_ratio\":\"3440:1440\"")
                : fresh.Replace("\"GPU\":{", "\"GPU\":{\"aspect_ratio\":\"3440:1440\",");
            Check(older.Contains("\"aspect_ratio\":\"3440:1440\""), "The test profile holds an older launcher's shape");
            File.WriteAllText(game.ConfigPath(root), older);
            using (var before = new LoaderForm(game.Kind, root)) {
                var kept = (System.Windows.Forms.ComboBox)before.Controls.Find("ScreenShape", true).Single();
                Check((string)kept.SelectedItem == "Custom (3440:1440)", "An older launcher's shape is shown, " + game.TitleId);
                var keptPicture = (System.Windows.Forms.ComboBox)before.Controls.Find("WidePicture", true).Single();
                Check(keptPicture.SelectedIndex == 1, "An older launcher's shape stays stretched, " + game.TitleId);
            }
            var legacy = configured(null);
            // GT7 is handed "auto" as the output's width:height (FEAT-RT-042); GT Sport's renderer reads "auto".
            string legacyShape = legacy.EnvironmentVariables["SHADGT_ASPECT"];
            Check((sport ? legacyShape == "auto" && legacy.EnvironmentVariables["RYGT_ASPECT"] == null
                         : legacyShape != null && legacyShape != "auto" && legacyShape != "16:9" && legacyShape.Contains(":") &&
                           legacy.EnvironmentVariables["RYGT_ASPECT"] == legacyShape) &&
                  (!sport || (legacy.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "1" && legacy.EnvironmentVariables["SHADGT_UI_HIRES"] == "1" &&
                              File.ReadAllText(game.ConfigPath(root)).Contains("\"wide_scene_alloc\":false"))),
                  "An older launcher's shape reaches " + game.TitleId + (sport ? " as the wide picture on its 16:9 scene" : ""));
            File.WriteAllText(game.ConfigPath(root), fresh);
            shape.SelectedIndex = 1;
            string matched = File.ReadAllText(game.ConfigPath(root));
            Check((string)shape.SelectedItem == "Match the window or display" && matched.Contains("\"screen_aspect\":\"auto\"") &&
                  matched.Contains("\"screen_stretch\":false") && matched.Contains("\"native_resolution\":\"game\"") &&
                  (!sport || (matched.Contains("\"wide_scene\":true") && matched.Contains("\"wide_scene_alloc\":true") &&
                              matched.Contains("\"wide_scene_height\":1080"))),
                  "Match the window is saved as a native shape for " + game.TitleId);
            Check(shapePreview.Text.Contains("Rendered at 2576 × 1080  " + Dark.Arrow + "  Window 3440 × 1440") && !shapePreview.Text.Contains("Old method"),
                  "Native: the scene takes the window's shape at the game's height, " + game.TitleId);
            // FIX-RT-052: the Render resolution line says the size really rendered, not "Game default".
            Check((string)scene.SelectedItem == "2576 x 1080" && scene.Items.Contains("3440 x 1440") &&
                  !scene.Items.Contains("Game default") && !scene.Items.Contains("2560 x 1440") &&
                  !scene.Items.Cast<string>().Any(line => line.Contains("default")),
                  "The Render resolution list shows the sizes of the chosen shape, and calls none a default, " + game.TitleId);
            Check(scene.Items.Cast<string>().Distinct().Count() == scene.Items.Count && scene.SelectedIndex == 0,
                  "Two lines that render the same scene are shown once, " + game.TitleId);
            if (sport) {
                // GT Sport's native wide scene needs no patch of the executable: the launch is whole here.
                var native = configured(null);
                Check(native.EnvironmentVariables["SHADGT_ASPECT"] == "2576:1080" && native.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "1" &&
                      native.EnvironmentVariables["SHADGT_UI_HIRES"] == "1", "The native shape reaches GT Sport");
            }
            // The launcher closed and opened again: the choices come back as they were made. (GT Sport's
            // native scene saves the keys an older profile used for its wide scene; it must not be
            // read back as an ultrawide Render resolution, which would win over both rows.)
            using (var again = new LoaderForm(game.Kind, root)) {
                var againScene = (System.Windows.Forms.ComboBox)again.Controls.Find("SceneResolution", true).Single();
                var againShape = (System.Windows.Forms.ComboBox)again.Controls.Find("ScreenShape", true).Single();
                var againPicture = (System.Windows.Forms.ComboBox)again.Controls.Find("WidePicture", true).Single();
                Check((string)againScene.SelectedItem == "2576 x 1080" && (string)againShape.SelectedItem == "Match the window or display" &&
                      againPicture.SelectedIndex == 0, "A native shape survives reopening as it was chosen, " + game.TitleId);
                againPicture.SelectedIndex = 1;
                string stretchedAgain = File.ReadAllText(game.ConfigPath(root));
                Check(again.Controls.Find("ScenePreview", true).Single().Text.Contains("Old method") &&
                      stretchedAgain.Contains("\"screen_stretch\":true") && stretchedAgain.Contains("\"native_resolution\":\"game\"") &&
                      (!sport || stretchedAgain.Contains("\"wide_scene\":false")) &&
                      (string)againScene.SelectedItem == "Game default",
                      "Stretched can be chosen after reopening, " + game.TitleId);
                againPicture.SelectedIndex = 0;
            }
            if (sport) {
                var reread = configured(null);
                Check(reread.EnvironmentVariables["SHADGT_ASPECT"] == "2576:1080" &&
                      File.ReadAllText(game.ConfigPath(root)).Contains("\"native_resolution\":\"game\""),
                      "Play reads GT Sport's native shape back from the shape, not as a render resolution");
            }
            scene.SelectedItem = "3440 x 1440";
            Check(shapePreview.Text.Contains("Rendered at 3440 × 1440  " + Dark.Arrow + "  Window 3440 × 1440") &&
                  File.ReadAllText(game.ConfigPath(root)).Contains("\"native_resolution\":\"2560x1440\"") &&
                  (!sport || File.ReadAllText(game.ConfigPath(root)).Contains("\"wide_scene_height\":1440")),
                  "Native: the render resolution gives the height, " + game.TitleId);
            scene.SelectedIndex = 0;
            widePicture.SelectedIndex = 1;
            matched = File.ReadAllText(game.ConfigPath(root));
            Check((string)scene.SelectedItem == "Game default" && matched.Contains("\"screen_stretch\":true") && (!sport || (matched.Contains("\"wide_scene\":false") && matched.Contains("\"wide_scene_alloc\":false"))),
                  "Stretched is saved for " + game.TitleId);
            Check(shapePreview.Text.Contains("Game default render resolution") && shapePreview.Text.Contains("Old method") &&
                  shapePreview.Text.Contains("stretched over the window") &&
                  shapePreview.Text.Contains("race HUD unstretched") == sport, "The preview names the old method");
            var filled = configured(null);
            // GT7 is handed the output's own width:height where GT Sport's renderer reads "auto" (FEAT-RT-042).
            Func<string, bool> followsOutput = v => sport ? v == "auto" : v != null && v.Length >= 8 && v.Contains(":");
            Check(followsOutput(filled.EnvironmentVariables["SHADGT_ASPECT"]) &&
                  filled.EnvironmentVariables["RYGT_ASPECT"] == (sport ? null : filled.EnvironmentVariables["SHADGT_ASPECT"]) &&
                  (!sport || (filled.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "1" && filled.EnvironmentVariables["SHADGT_UI_HIRES"] == "1")),
                  "The screen's shape reaches " + game.TitleId);
            var outside = configured("21:9");
            Check(outside.EnvironmentVariables["SHADGT_ASPECT"] == "21:9" && (!sport || outside.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "0"),
                  "An aspect set outside the Display page wins");
            // "21:9" is 2.333; a 3440 x 1440 screen is 2.389 and gets its own shape, a 32:9 one the named shape.
            shape.SelectedItem = "21:9";
            Check(File.ReadAllText(game.ConfigPath(root)).Contains("\"screen_aspect\":\"21:9\"") &&
                  followsOutput(configured(null).EnvironmentVariables["SHADGT_ASPECT"]), "A named 21:9 follows a real 21:9 screen");
            output.SelectedItem = "5120 x 1440";
            Check(configured(null).EnvironmentVariables["SHADGT_ASPECT"] == "21:9", "A named 21:9 stays 21:9 on a 32:9 screen");
            output.SelectedItem = "1280 x 720";
            if (sport) {
                var narrow = configured(null);
                Check(narrow.EnvironmentVariables["SHADGT_ASPECT"] == "16:9" && narrow.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "0" &&
                      !shapePreview.Text.Contains("Old method"), "GT Sport does not fill a 16:9 window");
                // A 16:10 screen: GT Sport's plain stretch, and the preview says what it does to the interface.
                shape.SelectedItem = "16:10";
                string tallProfile = System.Text.RegularExpressions.Regex.Replace(
                    System.Text.RegularExpressions.Regex.Replace(File.ReadAllText(game.ConfigPath(root)), "\"window_width\":\\d+", "\"window_width\":1920"),
                    "\"window_height\":\\d+", "\"window_height\":1200");
                string wideWindow = File.ReadAllText(game.ConfigPath(root));
                File.WriteAllText(game.ConfigPath(root), tallProfile);
                var tall = configured(null);
                Check(tall.EnvironmentVariables["SHADGT_ASPECT"] == "auto" && tall.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "0" &&
                      tall.EnvironmentVariables["SHADGT_UI_HIRES"] == null, "GT Sport's 16:10 is its plain stretch on a 16:10 screen");
                // FEAT-RT-051: with a renderer that has the taller scene (FEAT-SGT-210) and Native, the
                // launch asks for a 1920 x 1200 scene and saves what the renderer reads from the profile.
                string fakeRenderer = Path.Combine(root, SwitchWalker.RendererFile);
                Check(!File.Exists(fakeRenderer), "The test folder has no renderer of its own");
                Directory.CreateDirectory(Path.GetDirectoryName(fakeRenderer));
                File.WriteAllBytes(fakeRenderer, System.Text.Encoding.ASCII.GetBytes("RYGT_TALL_SCREEN\0RYGT_TALL_SCENE\0"));
                try {
                    var picture = configured(null);
                    Check(picture.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "1" && picture.EnvironmentVariables["SHADGT_UI_HIRES"] == "1" &&
                          picture.EnvironmentVariables["RYGT_TALL_SCENE"] == null && picture.EnvironmentVariables["SHADGT_ASPECT"] == "auto",
                          "Stretched on a 16:10 screen keeps the 16:9 scene with menus and HUD 16:9");
                    Check(tallProfile.Contains("\"screen_stretch\":true"), "The test profile is on Stretched here");
                    File.WriteAllText(game.ConfigPath(root), tallProfile.Replace("\"screen_stretch\":true", "\"screen_stretch\":false"));
                    var nativeTall = configured(null);
                    string savedTall = File.ReadAllText(game.ConfigPath(root));
                    Check(nativeTall.EnvironmentVariables["SHADGT_ASPECT"] == "1920:1200" && nativeTall.EnvironmentVariables["RYGT_TALL_SCENE"] == "1" &&
                          nativeTall.EnvironmentVariables["SHADGT_WIDE_SCENE"] == "1" && nativeTall.EnvironmentVariables["SHADGT_UI_HIRES"] == "1" &&
                          nativeTall.EnvironmentVariables["SHADGT_PATCH"] == null && savedTall.Contains("\"wide_scene_height\":1200") &&
                          savedTall.Contains("\"wide_scene_alloc\":true") && savedTall.Contains("\"native_resolution\":\"game\""),
                          "Native on a 16:10 screen asks GT Sport for a 1920 x 1200 scene");
                } finally { File.Delete(fakeRenderer); }
                File.WriteAllText(game.ConfigPath(root), wideWindow);
                Check(configured(null).EnvironmentVariables["SHADGT_ASPECT"] == "16:9", "GT Sport's 16:10 does nothing in a 16:9 window");
            } else {
                shape.SelectedItem = "16:10";
                var taller = configured(null);
                Check(taller.EnvironmentVariables["SHADGT_ASPECT"] == "16:10" && taller.EnvironmentVariables["RYGT_ASPECT"] == "16:10" &&
                      !shapePreview.Text.Contains("Old method"), "A taller shape reaches GT7 and is not the old method");
                // FEAT-RT-051: Native on a 16:10 window is a 1920 x 1200 scene in GT7 too, and the page says it.
                string wideWindow7 = File.ReadAllText(game.ConfigPath(root));
                Check(wideWindow7.Contains("\"screen_stretch\":true") && wideWindow7.Contains("\"screen_aspect\":\"16:10\""),
                      "The GT7 test profile is on 16:10, Stretched here");
                string tall7 = System.Text.RegularExpressions.Regex.Replace(
                    System.Text.RegularExpressions.Regex.Replace(wideWindow7, "\"window_width\":\\d+", "\"window_width\":1920"),
                    "\"window_height\":\\d+", "\"window_height\":1200").Replace("\"screen_stretch\":true", "\"screen_stretch\":false");
                File.WriteAllText(game.ConfigPath(root), tall7);
                // Only with a renderer that renders GT7's menus at 16:9 inside the taller scene
                // (FEAT-SGT-243, RYGT_GT7_TALL_MENUS): without it the launch keeps the 16:9 scene.
                string fakeRenderer7 = Path.Combine(root, SwitchWalker.RendererFile);
                Check(!File.Exists(fakeRenderer7), "The GT7 test folder has no renderer of its own");
                var olderRenderer = configured(null);
                Check(olderRenderer.EnvironmentVariables["SHADGT_ASPECT"] == "1920:1200" && olderRenderer.EnvironmentVariables["RYGT_ASPECT"] == "1920:1200" &&
                      olderRenderer.EnvironmentVariables["SHADGT_PATCH"] == null,
                      "Native on a 16:10 window keeps GT7's 16:9 scene on a renderer without the taller menus");
                Directory.CreateDirectory(Path.GetDirectoryName(fakeRenderer7));
                File.WriteAllBytes(fakeRenderer7, System.Text.Encoding.ASCII.GetBytes("RYGT_GT7_TALL_MENUS\0"));
                try {
                    using (var tallForm = new LoaderForm(game.Kind, root)) {
                        var tallScene = (System.Windows.Forms.ComboBox)tallForm.Controls.Find("SceneResolution", true).Single();
                        var tallPicture = (System.Windows.Forms.ComboBox)tallForm.Controls.Find("WidePicture", true).Single();
                        var tallPreview = tallForm.Controls.Find("ScenePreview", true).Single();
                        Check((string)tallScene.SelectedItem == "1920 x 1200" && tallPicture.SelectedIndex == 0 &&
                              tallPreview.Text.Contains("Rendered at 1920 × 1200  " + Dark.Arrow + "  Window 1920 × 1200") && !tallPreview.Text.Contains("16:9 picture"),
                              "Native on a 16:10 window is a 1920 x 1200 scene in GT7");
                        tallPicture.SelectedIndex = 1;
                        Check((string)tallScene.SelectedItem == "Game default" && tallPreview.Text.Contains("from the 16:9 picture"),
                              "Stretched on a 16:10 window keeps GT7's 16:9 scene");
                    }
                } finally { File.Delete(fakeRenderer7); }
                File.WriteAllText(game.ConfigPath(root), wideWindow7);
            }
            shape.SelectedIndex = 0;
            Check(File.ReadAllText(game.ConfigPath(root)).Contains("\"screen_aspect\":\"16:9\"") &&
                  configured(null).EnvironmentVariables["SHADGT_ASPECT"] == "16:9", "Back to 16:9");
            scene.SelectedItem = "2560 x 1440";
            var config = File.ReadAllText(game.ConfigPath(root));
            Check(config.Contains("2560x1440"), "Scene preset persisted for " + game.TitleId);
            Check(display.Controls.Find("CameraShape", true).Length == 0 && display.Controls.Find("WideSceneHeight", true).Length == 0,
                  "Render resolution replaces both wide selectors");
            Check(display.Controls.Find("CustomRenderResolution", true).Length == 1, "Custom rendering dimensions are available");
            var preview = display.Controls.Find("ScenePreview", true).Single();
            var screen = (System.Windows.Forms.ComboBox)display.Controls.Find("DisplayMode", true).Single();
            output.SelectedItem = "1280 x 720";
            Check(preview.Text.Contains("Rendered at 2560 × 1440  " + Dark.Arrow + "  Window 1280 × 720"), "Window size and render resolution are distinct");
            screen.SelectedIndex = 1;
            Check(!output.Enabled && preview.Text.Contains("Display " + output.Text.Replace(" x ", " × ")), "Borderless shows the effective display resolution");
            screen.SelectedIndex = 0;
            Check(output.Enabled && (string)output.SelectedItem == "1280 x 720", "Window size is restored after borderless");
            output.SelectedItem = "2560 x 1080";
            scene.SelectedItem = "Auto (fit to window size)";
            Check(preview.Text.Contains("Rendered at 2560 × 1080  " + Dark.Arrow + "  Window 2560 × 1080"), "Auto fits the entire 21:9 window");
            output.SelectedItem = "5120 x 1440";
            Check(preview.Text.Contains("Rendered at 5120 × 1440  " + Dark.Arrow + "  Window 5120 × 1440"), "Auto follows a change to a 32:9 window");
            string automatic = File.ReadAllText(game.ConfigPath(root));
            Check(automatic.Contains("\"native_resolution\":\"auto\"") &&
                  (game.Kind != GameKind.GTSport || automatic.Contains("\"wide_scene_height\":1440")),
                  "Auto and the current ultrawide allocation survive reopening");
            screen.SelectedIndex = 1;
            Check((string)scene.SelectedItem == "Auto (fit to display resolution)", "Fullscreen Auto refers to the display");
            screen.SelectedIndex = 0;
            Check((string)scene.SelectedItem == "Auto (fit to window size)" && preview.Text.Contains("Rendered at 5120 × 1440"),
                  "Windowed Auto is restored after fullscreen");
            output.SelectedItem = "1280 x 720";
            Check(preview.Text.Contains("Rendered at 1280 × 720") && (game.Kind != GameKind.GTSport ||
                  File.ReadAllText(game.ConfigPath(root)).Contains("\"wide_scene\":false")), "Auto returns to 16:9");
            scene.SelectedItem = "2560 x 1440";
            var graphics = pages["Graphics"];
            var hdr = (System.Windows.Forms.CheckBox)display.Controls.Find("HdrOutput", true).Single();
            hdr.Checked = true;
            Check(File.ReadAllText(game.ConfigPath(root)).Contains("\"hdr_allowed\":true"), "HDR on Display writes the current game's profile");
            hdr.Checked = false;
            var pro = (System.Windows.Forms.ComboBox)graphics.Controls.Find("ProMode", true).Single();
            var warning = graphics.Controls.Find("ProReconstructionWarning", true).Single();
            var guide = graphics.Controls.Find("ImageQualityGuide", true).Single();
            var checker = (System.Windows.Forms.CheckBox)graphics.Controls.Find("ps4_pro_checkerboard", true).Single();
            bool gts = game.Kind == GameKind.GTSport;
            Check(graphics.Controls.Find("ps4_pro_garage60", true).Length == (gts ? 0 : 1) &&
                  graphics.Controls.Find("ps4_pro_replay_blur", true).Length == (gts ? 0 : 1),
                  "Only GT7 has the two additional effects");
            pro.SelectedIndex = 2;
            Check(scene.Enabled && !checker.Checked, "Pro with a 1080p TV allows fixed resolution");
            pro.SelectedIndex = 1;
            Check(!scene.Enabled && preview.Text.Contains("checkerboard"), "Pro with a 4K TV owns the scene");
            Check(warning.Text.Contains("DLSS") && warning.Text.Contains("Game default") &&
                  preview.Text.Contains("3840 × 2160") && preview.Text.Contains("1080p TV"),
                  "Checkerboard explains the separate paths to native 4K and DLSS");
            pro.SelectedIndex = 3;
            Check(!scene.Enabled, "Full excludes fixed resolution");
            pro.SelectedIndex = 4;
            Check(!scene.Enabled, "Custom with checkerboard excludes fixed resolution");
            pro.SelectedIndex = 2;
            Check(scene.Enabled && (string)scene.SelectedItem == "2560 x 1440", "Fixed preset survives TV changes");
            output.SelectedItem = "3440 x 1440";
            Check(scene.Enabled && preview.Text.Contains("2560 × 1440") && preview.Text.Contains("centered"),
                  "Fixed 16:9 remains centered on a wide output");
            pro.SelectedIndex = 0;
            // FIX-RT-052: ultrawide sizes are not lines of the list any more: Screen shape gives them,
            // and each line shows the size really rendered.
            Check(!scene.Items.Contains("3440 x 1440") && !scene.Items.Contains("5120 x 1440") && scene.Items.Contains("3840 x 2160"),
                  "At a 16:9 shape the list holds 16:9 sizes");
            widePicture.SelectedIndex = 0;
            shape.SelectedIndex = 1;
            Check((string)scene.SelectedItem == "3440 x 1440" && preview.Text.Contains("Rendered at 3440 × 1440") &&
                  File.ReadAllText(game.ConfigPath(root)).Contains("\"native_resolution\":\"2560x1440\""),
                  "Exact ultrawide render size, from the screen's shape");
            shape.SelectedItem = "21:9";
            output.SelectedItem = "5120 x 1440";
            Check(preview.Text.Contains("same aspect ratio"), "Warn before presenting a different wide aspect");
            shape.SelectedIndex = 1;
            Check((string)scene.SelectedItem == "5120 x 1440" && preview.Text.Contains("Rendered at 5120 × 1440"), "32:9 at 1440p");
            scene.SelectedIndex = 0;
            Check((string)scene.SelectedItem == "3840 x 1080" &&
                  preview.Text.Contains("Rendered at 3840 × 1080  " + Dark.Arrow + "  Window 5120 × 1440"), "32:9 at 1080p in a larger window");
            var stored = File.ReadAllText(game.ConfigPath(root));
            Check(stored.Contains("\"native_resolution\":\"game\"") && (!gts || stored.Contains("\"wide_scene_height\":1080")),
                  "The wide scene reaches the game profile");
            // A size of another shape saved by an older launcher, or typed in Custom, stays as it is.
            File.WriteAllText(game.ConfigPath(root), stored.Replace("\"native_resolution\":\"game\"", "\"native_resolution\":\"4096x1152\""));
            using (var reopened = new LoaderForm(game.Kind, root)) {
                var selected = (System.Windows.Forms.ComboBox)reopened.Controls.Find("SceneResolution", true).Single();
                Check((string)selected.SelectedItem == "4096 x 1152 (fixed shape)" &&
                      reopened.Controls.Find("ScenePreview", true).Single().Text.Contains("Rendered at 4096 × 1152"),
                      "A saved ultrawide size survives reopening");
            }
            File.WriteAllText(game.ConfigPath(root), stored);
            shape.SelectedIndex = 0;
            scene.SelectedItem = "2560 x 1440";
            Check(preview.Text.Contains("centered"), "Switching back to a standard render size restores 16:9");
            scene.SelectedIndex = 0;
            var method = (System.Windows.Forms.ComboBox)graphics.Controls.Find("UpscalingMethod", true).Single();
            method.SelectedItem = "NVIDIA DLSS";
            Check((string)method.SelectedItem == "NVIDIA DLSS" && guide.Text.Contains("Render resolution"),
                  "DLSS guidance matches this game's quality settings");
            // DLSS is not recommended for now, in both games, and only while it is the selected method.
            var dlssAdvice = graphics.Controls.Find("DlssAdvice", true).Single();
            Check(dlssAdvice.Text.StartsWith("Not recommended for now") && dlssAdvice.Text.Contains("RTX 4070") &&
                  dlssAdvice.Text.Contains("graphics card is the limit"), "DLSS carries its advice, " + game.TitleId);
            method.SelectedIndex = 0;
            Check(dlssAdvice.Text == "", "No DLSS advice with upscaling off");
            method.SelectedItem = "NVIDIA DLSS";
            Check(dlssAdvice.Text.StartsWith("Not recommended for now"), "The DLSS advice comes back with DLSS");
            var quality = (System.Windows.Forms.ComboBox)graphics.Controls.Find("UpscalingQuality", true).Single();
            foreach (var label in new[] { "Quality", "Balanced", "Performance", "Ultra Performance", "Auto" }) {
                quality.SelectedItem = label;
                using (var reopened = new LoaderForm(game.Kind, root)) {
                    var restored = (System.Windows.Forms.ComboBox)reopened.Controls.Find("UpscalingQuality", true).Single();
                    Check(Equals(restored.SelectedItem, label), "DLSS preset survives reopening: " + label);
                }
            }
            quality.SelectedItem = "DLAA (native resolution)";
            Check((string)quality.SelectedItem == "DLAA (native resolution)" && guide.Text.Contains("DLAA"),
                  "NVIDIA native quality is DLAA");
            using (var reopened = new LoaderForm(game.Kind, root)) {
                var restored = (System.Windows.Forms.ComboBox)reopened.Controls.Find("UpscalingQuality", true).Single();
                Check((string)restored.SelectedItem == "DLAA (native resolution)", "DLAA survives reopening");
            }
            // FIX-RT-048: the preview announces what Play refuses, with upscaling as it is saved now.
            scene.SelectedItem = "2560 x 1440";
            Check(preview.Text.Contains("Turn off upscaling") && !preview.Text.Contains("Rendered at"),
                  "A fixed render resolution with DLSS on is refused before Play, " + game.TitleId);
            scene.SelectedIndex = 0;
            Check(preview.Text.Contains("Game default render resolution"), "Game default goes with DLSS");
            method.SelectedItem = "Off";
            Check(!quality.Items.Contains("DLAA (native resolution)"), "DLAA is exclusive to NVIDIA");
            Check(guide.Text.Contains("native 4K"), "Upscaling Off explains native 4K");
            scene.SelectedItem = "2560 x 1440";
            Check(preview.Text.Contains("Rendered at 2560 × 1440"), "Without upscaling the fixed size is accepted");
            // Upscaling chosen afterwards, on the Graphics page: the Display page says so when it is shown again.
            method.SelectedItem = "NVIDIA DLSS";
            form.ShowSettings("Display", false);
            Check(preview.Text.Contains("Turn off upscaling"), "The preview follows upscaling turned on later");
            // A DLSS flag left on without the DLSS files upscales nothing and is shown as off: not refused.
            Func<string, object> flagOn = k => k == "dlss_enabled" || k == "fsr_enabled" ? (object)(k == "dlss_enabled") : null;
            string noDlss = Path.Combine(Path.GetTempPath(), "RyGT-no-dlss-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(noDlss);
            try {
                Check(Equals(LoaderForm.ShownUpscaling(root, game.Kind, flagOn)("dlss_enabled"), true) &&
                      Equals(LoaderForm.ShownUpscaling(noDlss, game.Kind, flagOn)("dlss_enabled"), false) &&
                      Equals(LoaderForm.ShownUpscaling(noDlss, game.Kind, flagOn)("fsr_enabled"), false),
                      "DLSS counts as upscaling only with its files, " + game.TitleId);
            } finally { Directory.Delete(noDlss, true); }
            method.SelectedItem = "Off";
            scene.SelectedIndex = 0;
        }

        static void FormChecks(string root)
        {
            var callback = new System.Windows.Forms.Control();
            bool posted = false;
            Action mark = delegate { posted = true; };
            Check(!LoaderForm.PostIfAlive(callback, mark), "Callback queued before a handle existed");
            callback.CreateControl();
            Check(LoaderForm.PostIfAlive(callback, mark), "Callback missed a live control");
            System.Windows.Forms.Application.DoEvents();
            Check(posted, "Posted update never reached the UI");
            posted = false;
            Check(LoaderForm.PostIfAlive(callback, mark), "Could not queue a final callback");
            callback.Dispose();
            System.Windows.Forms.Application.DoEvents();
            Check(!posted, "Callback ran after the control was disposed");
            Check(!LoaderForm.PostIfAlive(callback, mark), "Callback queued after disposal");
            string gts = Folder(root, "form-gts"), gt7 = Folder(root, "form-gt7");
            foreach (var install in new[] { gts, gt7 }) {
                string dlss = Folder(install, "dlss");
                foreach (var dll in new[] { "nvngx_dlss.dll", "ryGT_dlss.dll" }) File.WriteAllText(Path.Combine(dlss, dll), "");
            }
            File.WriteAllText(Path.Combine(gt7, "RyGT7.ini"), "");
            using (var form = new LoaderForm(GameKind.GTSport, gts))
            {
                CheckSceneSelector(form, GameInfo.GTSport, gts);
                var pages = Pages(form);
                Check(pages.Contains("Display") && pages.Contains("Graphics") && pages.Contains("Shaders") && pages.Contains("Controls") &&
                      pages.Contains("Advanced") && !pages.Contains("Online") && !pages.Contains("Account"), "GT Sport's pages");
                Check(Dark.Accent.ToArgb() == GameInfo.GTSport.Accent.ToArgb(), "GT Sport's accent");
                Check(form.Text == GameInfo.GTSport.WindowTitle, "GT Sport's window title");
                // GT7 has no folder here: only the Game and About pages, and Play is off.
                form.SelectGame(GameKind.GT7);
                pages = Pages(form);
                Check(pages.SequenceEqual(new[] { "Game", "About" }), "A folderless GT7 gets the Game and About pages");
                Check(Dark.Accent.ToArgb() == GameInfo.GT7.Accent.ToArgb(), "GT7's accent after the switch");
            }
            using (var form = new LoaderForm(GameKind.GT7, gt7))
            {
                CheckSceneSelector(form, GameInfo.GT7, gt7);
                var pages = Pages(form);
                Check(pages.Contains("Online") && pages.Contains("Account") && pages.Contains("Controls") && pages.Contains("Graphics"), "GT7's pages");
                // ryGT7's defaults are written into GT7's own config, as ryGT7's launcher did.
                // GAME-004: GT7's config follows its own serial.
                string config = File.ReadAllText(Path.Combine(gt7, "user", "custom_configs", "CUSA24769.json"));
                Check(!File.Exists(Path.Combine(gt7, "user", "custom_configs", "CUSA03220.json")), "GT7 never writes GT Sport's config name");
                Check(config.Contains("\"readbacks_mode\":2") && config.Contains("\"native_renderer\":true"), "GT7's defaults written");
                Check(!File.Exists(Path.Combine(gts, "user", "custom_configs", "CUSA03220.json")) ||
                      !File.ReadAllText(Path.Combine(gts, "user", "custom_configs", "CUSA03220.json")).Contains("readbacks_mode"), "GT Sport's config untouched by GT7");
                Check(form.Text == GameInfo.GT7.WindowTitle, "GT7's window title");
            }
        }

        /// A small program whose version information names product as its ProductName.
        static void FakeLauncher(string path, string product)
        {
            var options = new System.CodeDom.Compiler.CompilerParameters { GenerateExecutable = true, OutputAssembly = path };
            var result = new Microsoft.CSharp.CSharpCodeProvider().CompileAssemblyFromSource(options,
                "[assembly: System.Reflection.AssemblyProduct(\"" + product + "\")] static class P { static void Main() { } }");
            if (result.Errors.HasErrors) throw new Exception("Could not build the test launcher " + path);
        }

        /// FEAT-GTS-291: older launchers beside RyGTLauncher.exe go to <name>.old; nothing else does.
        static void OldLauncherChecks(string root)
        {
            string folder = Folder(root, "old-launchers");
            FakeLauncher(Path.Combine(folder, "RyGTS.exe"), "RyGTS");
            FakeLauncher(Path.Combine(folder, "RyGT7.exe"), "ryGT7");
            FakeLauncher(Path.Combine(folder, "GTSport.exe"), "RyGTS"); // a game, even if it claimed the product
            string self = Path.Combine(folder, Updater.LauncherExe);
            File.WriteAllText(self, "");
            var notes = OldLaunchers.Retire(folder, self);
            Check(notes.Count == 2 && notes.All(n => n.StartsWith("Renamed")), "Two older launchers renamed: " + string.Join(" | ", notes));
            Check(!File.Exists(Path.Combine(folder, "RyGTS.exe")) && File.Exists(Path.Combine(folder, "RyGTS.exe.old")), "RyGTS.exe became RyGTS.exe.old");
            Check(!File.Exists(Path.Combine(folder, "RyGT7.exe")) && File.Exists(Path.Combine(folder, "RyGT7.exe.old")), "RyGT7.exe became RyGT7.exe.old");
            Check(File.Exists(Path.Combine(folder, "GTSport.exe")) && File.Exists(self), "The game and the launcher stay");
            Check(LauncherState.LooksLikeGt7(folder), "A ryGT7 folder whose RyGT7.exe was renamed is still one");
            // Not a launcher: a RyGTS.exe without that product (another program, or this launcher under the old name).
            string other = Folder(root, "not-launchers");
            FakeLauncher(Path.Combine(other, "RyGTS.exe"), "RyGT Launcher");
            File.WriteAllText(Path.Combine(other, "RyGT7.exe"), "not a program");
            Check(OldLaunchers.Retire(other, Path.Combine(other, Updater.LauncherExe)).Count == 0, "Neither is renamed");
            Check(File.Exists(Path.Combine(other, "RyGTS.exe")) && File.Exists(Path.Combine(other, "RyGT7.exe")), "Only the old launchers are renamed");
            // The running launcher itself is never renamed.
            string running = Folder(root, "running");
            FakeLauncher(Path.Combine(running, "RyGTS.exe"), "RyGTS");
            Check(OldLaunchers.Retire(running, Path.Combine(running, "RyGTS.exe")).Count == 0 && File.Exists(Path.Combine(running, "RyGTS.exe")), "Not the running launcher");
            // A roll back to a release from before RyGTLauncher.exe puts the old launcher back.
            File.Delete(self);
            Check(OldLaunchers.PutBack(folder) == Path.Combine(folder, "RyGTS.exe") && File.Exists(Path.Combine(folder, "RyGTS.exe")), "Put back after a roll back");
            // One updater: a package only updates the folder of a game it has files for.
            var gtsPackage = new[] { "RyGTLauncher.exe", "libs/libc.prx", "user/custom_configs/CUSA03220.json" };
            var gt7Package = new[] { "RyGTLauncher.exe", "libs/libc.prx", "patches/CUSA24769.xml" };
            Check(Updater.PackageIsFor(gtsPackage, GameInfo.GTSport.TitleId) && !Updater.PackageIsFor(gtsPackage, GameInfo.GT7.TitleId), "GT Sport's package is GT Sport's");
            Check(Updater.PackageIsFor(gt7Package, GameInfo.GT7.TitleId) && !Updater.PackageIsFor(gt7Package, GameInfo.GTSport.TitleId), "GT7's package is GT7's");
            Check(Updater.PackageIsFor(gtsPackage.Concat(gt7Package), GameInfo.GT7.TitleId), "A package for both games updates either");
            // FIX-RT-044: rygt- release tags, and nightlies told apart by their renderer too.
            Check(Updater.TagVersion("rygt-2026-11-23") == "2026-11-23" && Updater.TagVersion("gt-sport-2026-11-16") == "2026-11-16", "Release tags read as dates");
            string rygt = new string('a', 40), shadgt = new string('b', 40), newer = new string('c', 40);
            string nightly = Path.Combine(folder, "nightly-check");
            Directory.CreateDirectory(nightly);
            Put(Path.Combine(nightly, "BUILD_INFO.txt"), "{\"commit\": \"" + rygt + "\", \"renderer_source\": \"https://github.com/RyGT-Team/shadGT.git\n" + shadgt + "\"}");
            string installed = Updater.InstalledVersion(nightly);
            Check(installed == "ci-aaaaaaaa+bbbbbbbb", "An installed nightly names its renderer: " + installed);
            Check(Updater.Display(installed) == "nightly aaaaaaaa, renderer bbbbbbbb" && Updater.Display("ci-aaaaaaaa") == "nightly aaaaaaaa", "Nightlies are shown with their renderer");
            var same = new ReleaseInfo { Artifact = true, Version = "ci-aaaaaaaa+bbbbbbbb", Commit = rygt, RendererCommit = shadgt };
            var renderer = new ReleaseInfo { Artifact = true, Version = "ci-aaaaaaaa+cccccccc", Commit = rygt, RendererCommit = newer };
            var release = new ReleaseInfo { Version = "2026-11-23", Commit = rygt };
            Check(!Updater.IsNewer(same, installed, nightly), "The same build is not offered again");
            Check(Updater.IsNewer(renderer, installed, nightly), "A newer renderer on the same RyGT commit is offered");
            Check(!Updater.IsNewer(release, installed, nightly), "A release of the same RyGT commit is not offered");
            Check(Updater.IsNewer(renderer, "ci-aaaaaaaa", nightly), "An installed version recorded before FIX-RT-044 still compares by renderer");
            // FEAT-RT-058: the renderer is built in RyGT, at the same commit: a nightly is named by that one commit.
            string oneRepo = Path.Combine(folder, "nightly-one-repo");
            Directory.CreateDirectory(oneRepo);
            Put(Path.Combine(oneRepo, "BUILD_INFO.txt"), "{\"commit\": \"" + rygt + "\", \"renderer_source\": \"https://github.com/RyGT-Team/RyGT.git\n" + rygt + "\"}");
            string oneRepoInstalled = Updater.InstalledVersion(oneRepo);
            Check(oneRepoInstalled == "ci-aaaaaaaa", "A nightly whose renderer is its own commit has one commit: " + oneRepoInstalled);
            var sameOneRepo = new ReleaseInfo { Artifact = true, Version = "ci-aaaaaaaa", Commit = rygt, RendererCommit = rygt };
            var nextOneRepo = new ReleaseInfo { Artifact = true, Version = "ci-cccccccc", Commit = newer, RendererCommit = newer };
            Check(!Updater.IsNewer(sameOneRepo, oneRepoInstalled, oneRepo) && Updater.IsNewer(nextOneRepo, oneRepoInstalled, oneRepo), "One-repository nightlies compare by their commit");
            // FEAT-RT-045: a nightly's changelog is its commit description as bullets.
            var run = new Dictionary<string, object> { { "head_commit", new Dictionary<string, object> { { "message",
                "Merge pull request #151 from RyGT-Team/feat/x\n\nFEAT-SGT-189: GT7 DLSS below\nthe output\n\n- one\n- two\n  wrapped\n\nCo-Authored-By: A <a@b>" },
                { "author", new Dictionary<string, object> { { "name", "Will" }, { "email", "w@example.com" } } } } } };
            string nightlyNotes = Updater.CommitNotes(run, "fallback");
            Check(nightlyNotes == "## Changes:\n- FEAT-SGT-189: GT7 DLSS below *(Will)*", "Nightly notes are the commit title and author: " + nightlyNotes);
            Check(Updater.CommitNotes(new Dictionary<string, object>(), "fallback") == "fallback", "Nightly notes fall back without a message");
            // FIX-RT-071: under RecompLauncher the updater installs and rolls back nothing.
            string before = Environment.GetEnvironmentVariable("RECOMPLAUNCHER");
            try
            {
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", null);
                Check(!Updater.ManagedElsewhere, "The updater is on without RecompLauncher");
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                Check(Updater.ManagedElsewhere, "The updater is off under RecompLauncher");
                bool installRefused = false, rollBackRefused = false;
                try { Updater.Install(oneRepo, GameInfo.GTSport.TitleId, nextOneRepo, delegate { }); }
                catch (InvalidOperationException) { installRefused = true; }
                try { Updater.RollBack(oneRepo); }
                catch (InvalidOperationException e) { rollBackRefused = e.Message == Updater.ManagedElsewhereText; }
                Check(installRefused && rollBackRefused && !Directory.Exists(Updater.UpdateFolder(oneRepo)),
                      "Under RecompLauncher an update or roll back is refused before touching the folder");
            }
            finally { Environment.SetEnvironmentVariable("RECOMPLAUNCHER", before); }
            // FIX-RT-074: a game's exit code becomes the launcher's only under RecompLauncher.
            string ended = Path.Combine(folder, "ended-check");
            Put(Path.Combine(ended, "logs", GameInfo.GT7.TitleId, "stdout.log"), "crashed session");
            try
            {
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", null);
                LoaderForm.GameEnded(ended, GameInfo.GT7, unchecked((int)0xC0000005));
                Check(LoaderForm.sessionExitCode == 0 && !File.Exists(Path.Combine(ended, "logs", LogFiles.LastSessionName)),
                      "Without RecompLauncher a game's end changes nothing");
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                LoaderForm.GameEnded(ended, GameInfo.GT7, unchecked((int)0xC0000005));
                string endedLast = Path.Combine(ended, "logs", LogFiles.LastSessionName), endedSetup = Path.Combine(ended, "logs", GameInfo.GT7.TitleId, "setup.log");
                Check(LoaderForm.sessionExitCode == unchecked((int)0xC0000005) &&
                      File.ReadAllText(endedLast).Contains("crashed session") &&
                      File.ReadAllText(endedLast).TrimEnd().EndsWith("exit code -1073741819 (0xC0000005).") &&
                      File.ReadAllText(endedSetup).Contains("exit code -1073741819 (0xC0000005)") &&
                      File.GetLastWriteTimeUtc(endedLast) >= File.GetLastWriteTimeUtc(endedSetup),
                      "Under RecompLauncher the launcher ends with the game's code, the session's logs newest on top and the code in setup.log");
            }
            finally { Environment.SetEnvironmentVariable("RECOMPLAUNCHER", before); LoaderForm.sessionExitCode = 0; }
            // FEAT-RT-079: this PC's Vulkan devices by name in recomplauncher.json's device settings.
            string manifestFolder = Path.Combine(folder, "manifest-check");
            Put(Path.Combine(manifestFolder, RecompManifest.FileName),
                "{\"format\":1,\"settings\":[{\"id\":\"gt7_vulkan_device\",\"label\":\"GT7 Vulkan device\",\"in\":\"gt7\",\"choices\":[" +
                "{\"label\":\"Automatic\",\"set\":{\"Vulkan/gpu_id\":\"-1\"}},{\"label\":\"First GPU\",\"set\":{\"Vulkan/gpu_id\":\"0\"}}]}," +
                "{\"id\":\"gt7_fps_counter\",\"label\":\"GT7 FPS counter\",\"in\":\"gt7\",\"choices\":[]}]}");
            var cards = new List<VulkanDevice> {
                new VulkanDevice { Index = 0, Name = "NVIDIA GeForce RTX 4070", Uuid = "abc", ApiVersion = (1u << 22) | (3u << 12) },
                new VulkanDevice { Index = 1, Name = "AMD Radeon(TM) 610M", Uuid = "def", ApiVersion = (1u << 22) | (2u << 12) } };
            Check(RecompManifest.Refresh(manifestFolder, cards) && !RecompManifest.Refresh(manifestFolder, cards),
                  "The devices are written once, and not again while they stay the same");
            var rewritten = (Dictionary<string, object>)new System.Web.Script.Serialization.JavaScriptSerializer().DeserializeObject(
                File.ReadAllText(Path.Combine(manifestFolder, RecompManifest.FileName)));
            var deviceChoices = ((Dictionary<string, object>)((object[])rewritten["settings"])[0])["choices"] as object[];
            var second = (Dictionary<string, object>)((Dictionary<string, object>)deviceChoices[1])["set"];
            Check(deviceChoices.Length == 3 && (string)((Dictionary<string, object>)deviceChoices[1])["label"] == "NVIDIA GeForce RTX 4070" &&
                  (string)((Dictionary<string, object>)deviceChoices[2])["label"] == "AMD Radeon(TM) 610M (below Vulkan 1.3)" &&
                  (string)second["Vulkan/gpu_id"] == "0" && (string)second["Vulkan/device_uuid"] == "\"abc\"" &&
                  (string)second["Vulkan/device_name"] == "\"NVIDIA GeForce RTX 4070\"",
                  "Each device is a choice by name, written as the Display page saves it");
            Check(!RecompManifest.Refresh(manifestFolder, new List<VulkanDevice>()), "Without a device the file stays as it is");
            Check(LoaderForm.RecompSetup(manifestFolder, new[] { "--recomp-setup", "--modules=X:\\m" }) == 3,
                  "RecompLauncher's setup step without a game folder stops before changing anything");
            // FIX-RT-076: the launcher's own window opened with --game shows that game, and is not transient.
            foreach (var opened in new[] { GameInfo.GTSport, GameInfo.GT7 })
                using (var window = new LoaderForm(opened.Kind, null, false))
                {
                    var openedState = (LauncherState)typeof(LoaderForm).GetField("state", System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Instance).GetValue(window);
                    Check(window.Text == opened.WindowTitle && openedState.Last == opened.Kind && !openedState.Transient,
                          "--game " + opened.Key + " opens the launcher on " + opened.Short + ": " + window.Text);
                }
            // FIX-RT-084: a program started through cmd.exe is followed to its end, exit code
            // included, and isn't this process's child (Discord ties a game to its parent).
            {
                var logged = new List<string>();
                // This exe again, with RYGT_DETACHED_TEST=1: Main waits 1.5 s and exits with 7, so 7 also
                // shows the prepared environment reached it.
                string testExe = System.Reflection.Assembly.GetEntryAssembly().Location;
                var start = new System.Diagnostics.ProcessStartInfo(testExe)
                { WorkingDirectory = Path.GetDirectoryName(testExe), UseShellExecute = false, CreateNoWindow = true };
                start.EnvironmentVariables["RYGT_DETACHED_TEST"] = "1";
                var detached = DetachedStart.Start(start, logged.Add);
                int exitCode = -100, parent = -1;
                string waitError = null;
                if (detached != null)
                    using (detached)
                    {
                        // The exit code first, as the launcher reads it: nothing else opens the handle before.
                        try { detached.WaitForExit(); exitCode = detached.ExitCode; }
                        catch (Exception e) { waitError = e.Message; }
                        try
                        {
                            var info = new ProcessBasicInformation();
                            int length;
                            if (NtQueryInformationProcess(detached.Handle, 0, ref info,
                                    System.Runtime.InteropServices.Marshal.SizeOf(typeof(ProcessBasicInformation)), out length) == 0)
                                parent = (int)info.InheritedFromUniqueProcessId.ToInt64();
                        }
                        catch { }
                    }
                Check(detached != null && exitCode == 7 && waitError == null && logged.Count == 0,
                      "A detached start gets its environment and is followed to its end with its exit code (7): " + exitCode + " " +
                      waitError + " " + string.Join(" | ", logged));
                Check(parent > 0 && parent != System.Diagnostics.Process.GetCurrentProcess().Id,
                      "The detached program's parent is cmd.exe, not the launcher (parent " + parent + ")");
                Check(DetachedStart.CmdCanStart(@"C:\Games\Gran Turismo Sport.exe") &&
                      DetachedStart.CmdCanStart(@"C:\R&D (copy)\GT7.exe") &&
                      !DetachedStart.CmdCanStart(@"C:\100%\GT7.exe"), "A path with % starts directly; spaces, & and ( ) go through cmd");
            }
            // FEAT-RT-082: GTSport.exe and GT7.exe take their new names, with their build record and registry.
            string names = Path.Combine(Path.GetTempPath(), "rygt-exe-names-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(names);
            try
            {
                File.WriteAllText(Path.Combine(names, "GTSport.exe"), "MZ");
                File.WriteAllText(Path.Combine(names, "GTSport.exe.sha256"), "hash");
                File.WriteAllText(Path.Combine(names, "GTSport.registry.json"), "{}");
                Check(GameInfo.GTSport.HasExe(names) && GameInfo.GTSport.ExePath(names).EndsWith("GTSport.exe"),
                      "Before the rename the old exe is found");
                Func<bool> notRunning = delegate { return false; }; // the PC's own games don't count
                var renamed = ExeNames.Migrate(names, GameInfo.GTSport, notRunning);
                Check(File.Exists(Path.Combine(names, "Gran Turismo Sport.exe")) && !File.Exists(Path.Combine(names, "GTSport.exe")) &&
                      File.Exists(Path.Combine(names, "Gran Turismo Sport.exe.sha256")) &&
                      File.Exists(Path.Combine(names, "Gran Turismo Sport.registry.json")) && renamed.Count == 3,
                      "GTSport.exe, its .sha256 and registry take the new name: " + string.Join(" | ", renamed));
                Check(ExeNames.Migrate(names, GameInfo.GTSport, notRunning).Count == 0, "A second run finds nothing to do");
                File.WriteAllText(Path.Combine(names, "GT7.exe"), "old");
                File.WriteAllText(Path.Combine(names, "Gran Turismo 7.exe"), "new");
                Check(ExeNames.Migrate(names, GameInfo.GT7, notRunning).Count == 0 &&
                      File.ReadAllText(Path.Combine(names, "Gran Turismo 7.exe")) == "new",
                      "The new name is never overwritten");
                // An exe renamed by hand: its build record and registry follow it.
                File.Delete(Path.Combine(names, "GT7.exe"));
                File.WriteAllText(Path.Combine(names, "GT7.exe.sha256"), "hash7");
                File.WriteAllText(Path.Combine(names, "GT7.registry.json"), "{}");
                var followed = ExeNames.Migrate(names, GameInfo.GT7, notRunning);
                Check(followed.Count == 2 && File.ReadAllText(Path.Combine(names, "Gran Turismo 7.exe.sha256")) == "hash7" &&
                      File.Exists(Path.Combine(names, "Gran Turismo 7.registry.json")) &&
                      !File.Exists(Path.Combine(names, "GT7.registry.json")) &&
                      File.ReadAllText(Path.Combine(names, "Gran Turismo 7.exe")) == "new",
                      "After a rename by hand the .sha256 and registry follow the exe: " + string.Join(" | ", followed));
                Check(GameInfo.GT7.IsExeName("gt7.EXE") && GameInfo.GT7.IsExeName("Gran Turismo 7.exe") &&
                      !GameInfo.GT7.IsExeName("Gran Turismo Sport.exe"), "Either name is GT7's exe");
            }
            finally { try { Directory.Delete(names, true); } catch { } }
            // FEAT-RT-080: the most commit is RAM plus fixed page files; a page file Windows sizes grows.
            Check(LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys 4096 4096" }) == 20096, "A fixed 4 GB page file adds 4 GB");
            Check(LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys 2048 8192", "D:\\pagefile.sys 1024 1024" }) == 25216,
                  "Each page file counts at its largest size");
            Check(LoaderForm.MostCommitMb(16000, new[] { "?:\\pagefile.sys" }) == -1, "Automatic page files grow: nothing to warn about");
            Check(LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys 0 0" }) == -1 &&
                  LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys" }) == -1, "A system-managed page file grows: nothing to warn about");
            Check(LoaderForm.MostCommitMb(32000, new string[0]) == 32000 && LoaderForm.MostCommitMb(32000, new[] { "" }) == 32000 &&
                  LoaderForm.MostCommitMb(32000, null) == 32000, "No page file: RAM alone");
            // FIX-RT-083: PagingFiles as a plain string (REG_SZ) reads like the multi-string Windows writes.
            {
                long most83; bool managed83;
                var plain = LoaderForm.PagingFilesOf("?:\\pagefile.sys");
                Check(plain != null && plain.Length == 1 &&
                      !LoaderForm.PageFileTooSmall(31937, plain, 58561, out most83, out managed83) && managed83,
                      "A system-managed page file stored as REG_SZ is not warned about (32 GB RAM, 57 GB commit)");
                Check(LoaderForm.PagingFilesOf("C:\\pagefile.sys 4096 4096")[0] == "C:\\pagefile.sys 4096 4096" &&
                      LoaderForm.PagingFilesOf(new[] { "C:\\pagefile.sys 4096 4096" }).Length == 1,
                      "A fixed page file reads the same from REG_SZ and REG_MULTI_SZ");
                Check(LoaderForm.PagingFilesOf(null) == null && LoaderForm.PagingFilesOf(5) == null,
                      "A missing or odd PagingFiles value gives nothing to judge by");
                Check(LoaderForm.PagingFilesOf("").Length == 0 && LoaderForm.PagingFilesOf(new string[0]).Length == 0,
                      "An empty value is still no page file");
            }
            Check(LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys 4096 4096" }) < LoaderForm.PageFileWantedMb &&
                  LoaderForm.MostCommitMb(16000, new[] { "C:\\pagefile.sys 17408 17408" }) >= LoaderForm.PageFileWantedMb,
                  "16 GB with a 4 GB page file is asked about; with the 17 GB the message asks for it isn't");
            long most; bool managed;
            Check(LoaderForm.PageFileTooSmall(16000, new[] { "?:\\pagefile.sys" }, 20000, out most, out managed) && managed && most == 20000,
                  "A system-managed page file small now is asked about, by its size now");
            Check(!LoaderForm.PageFileTooSmall(16000, new[] { "C:\\pagefile.sys 0 0" }, 40000, out most, out managed) && managed,
                  "A system-managed page file already past 32 GB isn't");
            Check(LoaderForm.PageFileTooSmall(16000, new[] { "C:\\pagefile.sys 4096 4096" }, 60000, out most, out managed) && !managed && most == 20096,
                  "A fixed page file is judged by its size, not by the limit now");
            Check(!LoaderForm.PageFileTooSmall(16000, new[] { "C:\\pagefile.sys 17408 17408" }, 33408, out most, out managed),
                  "A fixed page file that reaches 32 GB isn't asked about");
            // FIX-RT-075: closing the launcher while its game runs only hides it under RecompLauncher.
            var user = System.Windows.Forms.CloseReason.UserClosing;
            try
            {
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                Check(!LoaderForm.KeepRunningForGame(user), "No game running: the launcher closes");
                LoaderForm.GameStarted();
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", null);
                Check(!LoaderForm.KeepRunningForGame(user), "Without RecompLauncher the launcher closes while a game runs");
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                Check(LoaderForm.KeepRunningForGame(user), "Under RecompLauncher the launcher stays while its game runs");
                Check(!LoaderForm.KeepRunningForGame(System.Windows.Forms.CloseReason.WindowsShutDown) &&
                      !LoaderForm.KeepRunningForGame(System.Windows.Forms.CloseReason.TaskManagerClosing), "Shutdown and Task Manager still close it");
                LoaderForm.GameEnded(ended, GameInfo.GT7, 0);
                Check(!LoaderForm.KeepRunningForGame(user), "Once the game ended the launcher closes");
            }
            finally { Environment.SetEnvironmentVariable("RECOMPLAUNCHER", before); LoaderForm.sessionExitCode = 0; }
            // FIX-RT-072: shipped defaults are copied only where the player has no file.
            string unpacked = Path.Combine(folder, "defaults-check"), shipped = Path.Combine(unpacked, "launcher", "defaults");
            Put(Path.Combine(shipped, "user", "custom_configs", "CUSA03220.json"), "default settings");
            Put(Path.Combine(shipped, "server", "shadnet", "shadnet.cfg"), "MemberApiKey=");
            Put(Path.Combine(unpacked, "server", "shadnet", "shadnet.cfg"), "MemberApiKey=mine");
            var written = PackagedDefaults.Restore(unpacked);
            Check(written.Count == 1 && File.ReadAllText(Path.Combine(unpacked, "user", "custom_configs", "CUSA03220.json")) == "default settings",
                  "A missing settings file is written from its default: " + string.Join(" | ", written));
            Check(File.ReadAllText(Path.Combine(unpacked, "server", "shadnet", "shadnet.cfg")) == "MemberApiKey=mine", "A player's own file is kept");
            Put(Path.Combine(unpacked, "user", "custom_configs", "CUSA03220.json"), "changed");
            Put(Path.Combine(shipped, "user", "custom_configs", "CUSA03220.json"), "newer default");
            Check(PackagedDefaults.Restore(unpacked).Count == 0 && File.ReadAllText(Path.Combine(unpacked, "user", "custom_configs", "CUSA03220.json")) == "changed",
                  "A newer default never replaces the player's settings");
            // FEAT-RT-078: under RecompLauncher, a settings file it made first gets the default's missing keys.
            string merged = Path.Combine(folder, "merge-check"), mergedConfig = Path.Combine(merged, "user", "custom_configs", "CUSA03220.json");
            Put(Path.Combine(merged, "launcher", "defaults", "user", "custom_configs", "CUSA03220.json"),
                "{\"GPU\":{\"full_screen\":false,\"native_renderer\":true},\"General\":{\"show_splash\":true}}");
            Put(mergedConfig, "{\"GPU\":{\"full_screen\":true}}");
            string mergeBefore = Environment.GetEnvironmentVariable("RECOMPLAUNCHER");
            try
            {
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", null);
                Check(PackagedDefaults.Restore(merged).Count == 0 && File.ReadAllText(mergedConfig) == "{\"GPU\":{\"full_screen\":true}}",
                      "Without RecompLauncher an existing settings file is left alone");
                Environment.SetEnvironmentVariable("RECOMPLAUNCHER", "1");
                var mergeNotes = PackagedDefaults.Restore(merged);
                var result = (Dictionary<string, object>)new System.Web.Script.Serialization.JavaScriptSerializer().DeserializeObject(File.ReadAllText(mergedConfig));
                var gpu = (Dictionary<string, object>)result["GPU"];
                Check(mergeNotes.Count == 1 && Equals(gpu["full_screen"], true) && Equals(gpu["native_renderer"], true) &&
                      Equals(((Dictionary<string, object>)result["General"])["show_splash"], true),
                      "Under RecompLauncher the missing defaults go in and the player's value stays: " + File.ReadAllText(mergedConfig));
                Check(PackagedDefaults.Restore(merged).Count == 0, "A second start adds nothing");
            }
            finally { Environment.SetEnvironmentVariable("RECOMPLAUNCHER", mergeBefore); }
            // FIX-RT-077: GT Sport's shipped picture is told from another by its bytes.
            string picture = Path.Combine(folder, "picture-check.png");
            var big = new byte[200000];
            for (int i = 0; i < big.Length; ++i) big[i] = (byte)(i * 7);
            File.WriteAllBytes(picture, big);
            var changed = (byte[])big.Clone(); changed[150000] ^= 1;
            var longer = new byte[big.Length + 1]; Array.Copy(big, longer, big.Length);
            Check(LoaderForm.SameBytes(picture, new MemoryStream(big)), "The same picture is found the same");
            Check(!LoaderForm.SameBytes(picture, new MemoryStream(changed)) && !LoaderForm.SameBytes(picture, new MemoryStream(longer)),
                  "Another picture, or a longer one, is not the same");
        }

        static void Put(string path, string text)
        {
            Directory.CreateDirectory(Path.GetDirectoryName(path));
            File.WriteAllText(path, text);
        }

        /// GAME-004: in a GT7 folder the old serial's files take GT7's own (CUSA24769); never overwriting,
        /// never in a GT Sport folder, and a second run does nothing.
        static void SerialChecks(string root)
        {
            Check(GameInfo.GTSport.ConfigPath(@"X:\g") == @"X:\g\user\custom_configs\CUSA03220.json" &&
                  GameInfo.GT7.ConfigPath(@"X:\g") == @"X:\g\user\custom_configs\CUSA24769.json", "Each game's config is named after its serial");
            string gt7 = Folder(root, "serial-gt7");
            File.WriteAllText(Path.Combine(gt7, "RyGT7.ini"), "game=\n");
            string configs = Path.Combine(gt7, "user", "custom_configs"), shaders = Path.Combine(gt7, "shaders");
            string inputs = Path.Combine(gt7, "user", "input_config");
            Put(Path.Combine(configs, "CUSA03220.json"), "{\"GPU\":{\"race_fps_lock\":60}}");
            Put(Path.Combine(shaders, "CUSA03220-amd.vkpipelinecache"), "cache");
            Put(Path.Combine(shaders, "CUSA03220.manifest", "a.bin"), "manifest");
            Put(Path.Combine(shaders, "CUSA03220-direct-sets.v3", "b.bin"), "sets");
            Put(Path.Combine(shaders, "CUSA03220-nvidia.vkpipelinecache"), "old");
            Put(Path.Combine(shaders, "CUSA24769-nvidia.vkpipelinecache"), "new"); // already there: kept
            Put(Path.Combine(shaders, "shader-manifest.txt"), "other");
            Put(Path.Combine(inputs, "CUSA03220.ini"), "bindings");
            Put(Path.Combine(inputs, "default.ini"), "default");
            var notes = SerialMigration.MigrateGt7(gt7);
            Check(notes.Count == 5 && notes.All(n => n.Contains("renamed")), "Five renamed: " + string.Join(" | ", notes));
            Check(File.ReadAllText(Path.Combine(configs, "CUSA24769.json")).Contains("race_fps_lock") && !File.Exists(Path.Combine(configs, "CUSA03220.json")),
                  "The config takes GT7's serial");
            Check(File.Exists(Path.Combine(shaders, "CUSA24769-amd.vkpipelinecache")) && !File.Exists(Path.Combine(shaders, "CUSA03220-amd.vkpipelinecache")), "A pipeline cache renamed");
            Check(File.Exists(Path.Combine(shaders, "CUSA24769.manifest", "a.bin")) && !Directory.Exists(Path.Combine(shaders, "CUSA03220.manifest")), "The manifest folder renamed");
            Check(File.Exists(Path.Combine(shaders, "CUSA24769-direct-sets.v3", "b.bin")), "The direct sets renamed");
            Check(File.ReadAllText(Path.Combine(shaders, "CUSA24769-nvidia.vkpipelinecache")) == "new" &&
                  File.ReadAllText(Path.Combine(shaders, "CUSA03220-nvidia.vkpipelinecache")) == "old", "An existing new name is never overwritten");
            Check(File.Exists(Path.Combine(shaders, "shader-manifest.txt")) && File.Exists(Path.Combine(inputs, "default.ini")), "Other files stay");
            Check(File.Exists(Path.Combine(inputs, "CUSA24769.ini")) && !File.Exists(Path.Combine(inputs, "CUSA03220.ini")), "The input config renamed");
            Check(SerialMigration.MigrateGt7(gt7).Count == 0, "A second run does nothing");
            // The new config already there: the old one stays, untouched.
            Put(Path.Combine(configs, "CUSA03220.json"), "{}");
            Check(SerialMigration.MigrateGt7(gt7).Count == 0 && File.ReadAllText(Path.Combine(configs, "CUSA24769.json")).Contains("race_fps_lock") &&
                  File.ReadAllText(Path.Combine(configs, "CUSA03220.json")) == "{}", "The new config is never overwritten");
            // A GT Sport folder is never touched.
            string gts = Folder(root, "serial-gts");
            Put(Path.Combine(gts, "user", "custom_configs", "CUSA03220.json"), "{}");
            Put(Path.Combine(gts, "shaders", "CUSA03220.manifest", "a.bin"), "manifest");
            Check(SerialMigration.MigrateGt7(gts).Count == 0 && File.Exists(Path.Combine(gts, "user", "custom_configs", "CUSA03220.json")) &&
                  Directory.Exists(Path.Combine(gts, "shaders", "CUSA03220.manifest")) && !File.Exists(Path.Combine(gts, "user", "custom_configs", "CUSA24769.json")),
                  "GT Sport's folder untouched");
            // The launcher renames when GT7's folder is opened, before its pages read the settings, and logs it.
            string opened = Folder(root, "serial-open");
            File.WriteAllText(Path.Combine(opened, "RyGT7.ini"), "game=\n");
            Put(Path.Combine(opened, "user", "custom_configs", "CUSA03220.json"), "{\"GPU\":{\"race_fps_lock\":60}}");
            using (var form = new LoaderForm(GameKind.GT7, opened)) { }
            string migrated = Path.Combine(opened, "user", "custom_configs", "CUSA24769.json");
            Check(File.Exists(migrated) && File.ReadAllText(migrated).Contains("\"race_fps_lock\":60") &&
                  !File.Exists(Path.Combine(opened, "user", "custom_configs", "CUSA03220.json")), "Opening GT7's folder keeps its settings under the new name");
            string log = Path.Combine(LogFiles.Folder(opened, GameInfo.Of(GameKind.GT7).TitleId), "setup.log"); // logs\<serial>
            Check(File.Exists(log) && File.ReadAllText(log).Contains("CUSA03220.json to CUSA24769.json"), "The rename is in the setup log");
        }

        // FEAT-GTS-291: each game's app0 is app0\<serial>; App0Layout.Migrate moves a folder's older app0 there.
        static void App0Checks(string root)
        {
            const string flat = "app0\\sce_module\\libc.prx.guest.prx", perGame = "app0\\CUSA03220\\sce_module\\libc.prx.guest.prx";
            var gts = GameInfo.GTSport;
            Check(App0Layout.Folder("D:\\RyGT", "CUSA03220") == "D:\\RyGT\\app0\\CUSA03220" && App0Layout.IsSerial("CUSA24769") &&
                  !App0Layout.IsSerial("sce_module") && !App0Layout.IsSerial("cusa03220"), "app0\\<serial> names");
            string option;
            Check(App0Layout.SetupFolder("D:\\RyGT", "CUSA24769", true, out option) == "D:\\RyGT\\app0\\CUSA24769" && option == " --app0 app0/CUSA24769",
                  "Set up writes app0\\<serial> and tells the converter");
            Check(App0Layout.SetupFolder("D:\\RyGT", "CUSA24769", false, out option) == "D:\\RyGT\\app0" && option == "",
                  "Set up writes app0 as before with an older converter or runtime");

            // Fresh: nothing to move.
            string fresh = Folder(root, "a0-new");
            Check(App0Layout.Migrate(fresh, gts, false).Count == 0 && !Directory.Exists(Path.Combine(fresh, "app0")), "A fresh folder: nothing done");
            Check(App0Layout.Top(fresh, "CUSA03220") == Path.Combine(fresh, "app0"), "Top is app0 without app0\\<serial>");

            // Existing, with a GTSport.exe converted before --app0: kept until Set up, then moved.
            string old = Folder(root, "a0-old");
            Put(Path.Combine(old, "GTSport.exe"), "MZ " + flat);
            Put(Path.Combine(old, "app0", "sce_module", "libc.prx.guest.prx"), "converted");
            Put(Path.Combine(old, "app0", "gt.idx"), "a real copy");
            Check(App0Layout.LoadsFlatApp0(Path.Combine(old, "GTSport.exe")), "An older exe loads app0\\sce_module");
            Check(App0Layout.Migrate(old, gts, false).Count == 0 && File.Exists(Path.Combine(old, "app0", "sce_module", "libc.prx.guest.prx")),
                  "Play keeps app0 for an exe that loads app0\\sce_module");
            var notes = App0Layout.Migrate(old, gts, true);
            string own = Path.Combine(old, "app0", "CUSA03220");
            Check(notes.Count == 3 && File.ReadAllText(Path.Combine(own, "sce_module", "libc.prx.guest.prx")) == "converted" &&
                  File.ReadAllText(Path.Combine(own, "gt.idx")) == "a real copy" &&
                  Directory.GetFileSystemEntries(Path.Combine(old, "app0")).Length == 1 &&
                  Directory.GetDirectories(old, "app0.moving-*").Length == 0, "Set up moves app0 into app0\\CUSA03220 in three steps");
            Check(App0Layout.Top(old, "CUSA03220") == own && App0Layout.Top(old, "CUSA24769") == Path.Combine(old, "app0"), "Top follows the serial");
            // Idempotent: a second run finds nothing, also with a new exe.
            Put(Path.Combine(old, "GTSport.exe"), "MZ " + perGame);
            Check(!App0Layout.LoadsFlatApp0(Path.Combine(old, "GTSport.exe")), "A new exe loads app0\\<serial>");
            Check(App0Layout.Migrate(old, gts, false).Count == 0 && App0Layout.Migrate(old, gts, true).Count == 0, "A second run does nothing");

            // A new exe beside an older app0 (Set up cut short before it moved it): Play moves it.
            string leftover = Folder(root, "a0-left");
            Put(Path.Combine(leftover, "GTSport.exe"), "MZ " + perGame);
            Put(Path.Combine(leftover, "app0", "sce_module", "libc.prx.guest.prx"), "converted");
            Check(App0Layout.Migrate(leftover, gts, false).Count == 3 &&
                  File.Exists(Path.Combine(leftover, "app0", "CUSA03220", "sce_module", "libc.prx.guest.prx")), "Play moves app0 for a new exe");

            // Interrupted after step 1 (app0 renamed, no new app0) and after step 2 (new, empty app0).
            foreach (bool afterStep2 in new[] { false, true })
            {
                string cut = Folder(root, "a0-cut" + (afterStep2 ? "2" : "1"));
                Put(Path.Combine(cut, "GTSport.exe"), "MZ " + perGame);
                Put(Path.Combine(cut, "app0.moving-CUSA03220-1", "sce_module", "libc.prx.guest.prx"), "converted");
                if (afterStep2) Directory.CreateDirectory(Path.Combine(cut, "app0"));
                notes = App0Layout.Migrate(cut, gts, false);
                Check(notes.Count == (afterStep2 ? 1 : 2) && File.Exists(Path.Combine(cut, "app0", "CUSA03220", "sce_module", "libc.prx.guest.prx")) &&
                      Directory.GetDirectories(cut, "app0.moving-*").Length == 0, "An interrupted move is finished" + (afterStep2 ? " after step 2" : " after step 1"));
                Check(App0Layout.Migrate(cut, gts, false).Count == 0, "And not done twice");
            }
            // An interrupted move whose app0\<serial> exists meanwhile: nothing overwritten, both kept.
            string clash = Folder(root, "a0-clash");
            Put(Path.Combine(clash, "app0.moving-CUSA03220-1", "gt.idx"), "older");
            Put(Path.Combine(clash, "app0", "CUSA03220", "gt.idx"), "newer");
            notes = App0Layout.Migrate(clash, gts, true);
            Check(notes.Count == 1 && notes[0].Contains("already exists") && File.ReadAllText(Path.Combine(clash, "app0", "CUSA03220", "gt.idx")) == "newer" &&
                  File.ReadAllText(Path.Combine(clash, "app0.moving-CUSA03220-1", "gt.idx")) == "older", "Never overwritten");
            // Both exes: whose app0 it is isn't clear, so nothing moves.
            string both = Folder(root, "a0-both");
            Put(Path.Combine(both, "GTSport.exe"), "MZ " + perGame);
            Put(Path.Combine(both, "GT7.exe"), "MZ app0\\CUSA24769\\sce_module\\");
            Put(Path.Combine(both, "app0", "sce_module", "libc.prx.guest.prx"), "converted");
            notes = App0Layout.Migrate(both, gts, true);
            Check(notes.Count == 1 && notes[0].Contains("both") && File.Exists(Path.Combine(both, "app0", "sce_module", "libc.prx.guest.prx")) &&
                  !Directory.Exists(Path.Combine(both, "app0", "CUSA03220")), "Both exes: app0 left as it is");
            // The other game's folder: GT7's app0 is never moved for GT Sport.
            string other = Folder(root, "a0-gt7");
            Put(Path.Combine(other, "GT7.exe"), "MZ");
            Put(Path.Combine(other, "app0", "sce_module", "libc.prx.guest.prx"), "converted");
            Check(App0Layout.Migrate(other, gts, true).Count == 0 && File.Exists(Path.Combine(other, "app0", "sce_module", "libc.prx.guest.prx")),
                  "Another game's folder untouched");
            // GT7 moves into its own serial, and an app0 holding another game's serial folder beside older files is left alone.
            Check(App0Layout.Migrate(other, GameInfo.GT7, true).Count == 3 &&
                  File.Exists(Path.Combine(other, "app0", "CUSA24769", "sce_module", "libc.prx.guest.prx")), "GT7's app0 goes to app0\\CUSA24769");
            Put(Path.Combine(other, "app0", "sce_module", "stray.prx"), "older");
            File.Delete(Path.Combine(other, "GT7.exe"));
            notes = App0Layout.Migrate(other, gts, true);
            Check(notes.Count == 1 && File.Exists(Path.Combine(other, "app0", "sce_module", "stray.prx")) && !Directory.Exists(Path.Combine(other, "app0", "CUSA03220")),
                  "Another game's app0\\<serial> beside older files: left alone");

            // The launcher moves it before Play, with each step in the game's setup log.
            string played = Folder(root, "a0-play");
            Put(Path.Combine(played, "GTSport.exe"), "MZ " + perGame);
            Put(Path.Combine(played, "app0", "sce_module", "libc.prx.guest.prx"), "converted");
            using (var form = new LoaderForm(GameKind.GTSport, played))
                typeof(LoaderForm).GetMethod("MigrateApp0", BindingFlags.NonPublic | BindingFlags.Instance).Invoke(form, null);
            string log = Path.Combine(LogFiles.Folder(played, "CUSA03220"), "setup.log");
            Check(Directory.Exists(Path.Combine(played, "app0", "CUSA03220", "sce_module")) && File.Exists(log) &&
                  File.ReadAllText(log).Contains("step 3 of 3"), "Play's move is in logs\\CUSA03220\\setup.log");
        }

        static List<string> Moves(string folder, GameInfo game) { return SharedNames.Migrate(folder, game); }

        /// FEAT-GTS-291: the settings file, convert, temp0 and data take the game's serial (SharedNames).
        static void SharedNameChecks(string root)
        {
            var gts = GameInfo.GTSport;
            var gt7 = GameInfo.GT7;
            Check(gts.OwnFolder(@"X:\g", "convert") == @"X:\g\convert\CUSA03220" && gt7.OwnFolder(@"X:\g", "data") == @"X:\g\data\CUSA24769",
                  "<name>\\<serial>");
            // A RyGTS folder: RyGT.ini renamed byte for byte, convert, temp0 and data moved in three steps each.
            string sport = Folder(root, "sn-gts");
            Put(Path.Combine(sport, "GTSport.exe"), "MZ");
            string ini = "game=D:\\GTS\\CUSA03220\r\nupdate=\r\nstdout_level=Info\r\n";
            Put(Path.Combine(sport, "RyGT.ini"), ini);
            Put(Path.Combine(sport, "convert", "eboot.elf"), "elf");
            Put(Path.Combine(sport, "convert", "sce_module", "libc.prx"), "module");
            Put(Path.Combine(sport, "temp0", "a.tmp"), "tmp");
            var notes = Moves(sport, gts);
            Check(notes.Count == 7, "One rename and two moves of three steps: " + string.Join(" | ", notes));
            Check(File.ReadAllText(gts.IniPath(sport)) == ini && !File.Exists(Path.Combine(sport, "RyGT.ini")), "RyGT.ini is CUSA03220.RyGT.ini");
            Check(File.ReadAllText(Path.Combine(sport, "convert", "CUSA03220", "eboot.elf")) == "elf" &&
                  File.Exists(Path.Combine(sport, "convert", "CUSA03220", "sce_module", "libc.prx")) &&
                  Directory.GetFileSystemEntries(Path.Combine(sport, "convert")).Length == 1, "convert is convert\\CUSA03220");
            Check(File.Exists(Path.Combine(sport, "temp0", "CUSA03220", "a.tmp")) && !Directory.Exists(Path.Combine(sport, "data")), "temp0 moved, no data made");
            Check(Directory.GetDirectories(sport, "*.moving-*").Length == 0, "nothing left on the way");
            Check(Moves(sport, gts).Count == 0, "A second run does nothing");
            Check(Moves(sport, gt7).Count == 0 && !File.Exists(gt7.IniPath(sport)), "GT7 never takes GT Sport's files");

            // A ryGT7 folder: RyGT7.ini and the RyGT.ini beside it (online play) become CUSA24769.RyGT.ini.
            string seven = Folder(root, "sn-gt7");
            Put(Path.Combine(seven, "GT7.exe"), "MZ");
            Put(Path.Combine(seven, "RyGT7.ini"), "game=E:\\GT7\r\nstdout_level=Warning\r\nenv=1|RYGT_NEO=1\r\n");
            Put(Path.Combine(seven, "RyGT.ini"), "online=1\r\naccount_key=k\r\nstdout_level=Warning\r\ngame=E:\\GT7\r\nupdate=\r\n");
            Put(Path.Combine(seven, "data", "gt7offline", "catalog.bin"), "cars");
            Put(Path.Combine(seven, "convert", "offline-patch.txt"), "none");
            notes = Moves(seven, gt7);
            string merged = File.ReadAllText(gt7.IniPath(seven));
            Check(merged == "game=E:\\GT7\r\nstdout_level=Warning\r\nenv=1|RYGT_NEO=1\r\nonline=1\r\naccount_key=k\r\nupdate=\r\n",
                  "RyGT7.ini's lines, then RyGT.ini's other keys: " + merged);
            Check(!File.Exists(Path.Combine(seven, "RyGT7.ini")) && !File.Exists(Path.Combine(seven, "RyGT.ini")) &&
                  Directory.GetFiles(seven, "RyGT7.ini.moved-*").Length == 1 && Directory.GetFiles(seven, "RyGT.ini.moved-*").Length == 1,
                  "Both old files kept as .moved-<date>");
            Check(File.ReadAllText(Path.Combine(seven, "data", "CUSA24769", "gt7offline", "catalog.bin")) == "cars" &&
                  File.Exists(Path.Combine(seven, "convert", "CUSA24769", "offline-patch.txt")), "data and convert moved into CUSA24769");
            Check(LauncherState.LooksLikeGt7(seven), "Still a ryGT7 folder after its RyGT7.ini was renamed");
            Check(new Settings(gt7.IniPath(seven)).Env.Count == 1 && OnlinePlay.Enabled(seven), "GT7's settings and online play read from the new file");
            Check(Moves(seven, gt7).Count == 0, "And not done twice");
            // A newer file that lacks a key of an old one: the old one stays.
            Put(Path.Combine(seven, "RyGT.ini"), "account_pass=p\r\n");
            notes = Moves(seven, gt7);
            Check(notes.Count == 1 && File.Exists(Path.Combine(seven, "RyGT.ini")) && !File.ReadAllText(gt7.IniPath(seven)).Contains("account_pass"),
                  "Nothing dropped, nothing overwritten");
            File.Delete(Path.Combine(seven, "RyGT.ini"));

            // GT Sport in a ryGT7 folder before GT7.exe exists: RyGT.ini there is GT7's, never taken.
            string fresh7 = Folder(root, "sn-gt7-fresh");
            Put(Path.Combine(fresh7, "RyGT7.ini"), "game=\r\n");
            Put(Path.Combine(fresh7, "RyGT.ini"), "online=0\r\n");
            Put(Path.Combine(fresh7, "convert", "eboot.elf"), "gt7");
            Check(Moves(fresh7, gts).Count == 0 && File.Exists(Path.Combine(fresh7, "RyGT.ini")) && File.Exists(Path.Combine(fresh7, "convert", "eboot.elf")),
                  "GT Sport leaves a ryGT7 folder's old files alone");

            // Interrupted after step 1 and step 2, and a move whose target exists meanwhile.
            foreach (bool afterStep2 in new[] { false, true })
            {
                string cut = Folder(root, "sn-cut" + (afterStep2 ? "2" : "1"));
                Put(Path.Combine(cut, "GTSport.exe"), "MZ");
                Put(Path.Combine(cut, "convert.moving-CUSA03220-1", "eboot.elf"), "elf");
                if (afterStep2) Directory.CreateDirectory(Path.Combine(cut, "convert"));
                notes = Moves(cut, gts);
                Check(notes.Count == (afterStep2 ? 1 : 2) && File.Exists(Path.Combine(cut, "convert", "CUSA03220", "eboot.elf")) &&
                      Directory.GetDirectories(cut, "convert.moving-*").Length == 0, "An interrupted move is finished" + (afterStep2 ? " after step 2" : " after step 1"));
                Check(Moves(cut, gts).Count == 0, "And not twice");
            }
            string clash = Folder(root, "sn-clash");
            Put(Path.Combine(clash, "GTSport.exe"), "MZ");
            Put(Path.Combine(clash, "temp0.moving-CUSA03220-1", "a.tmp"), "older");
            Put(Path.Combine(clash, "temp0", "CUSA03220", "a.tmp"), "newer");
            notes = Moves(clash, gts);
            Check(notes.Count == 1 && notes[0].Contains("already exists") && File.ReadAllText(Path.Combine(clash, "temp0", "CUSA03220", "a.tmp")) == "newer" &&
                  File.ReadAllText(Path.Combine(clash, "temp0.moving-CUSA03220-1", "a.tmp")) == "older", "Never overwritten");

            // The launcher moves them when the game's folder is opened, before the pages read the settings,
            // and the top-level setup.log is now the game's logs\<serial>\setup.log.
            string opened = Folder(root, "sn-open");
            Put(Path.Combine(opened, "GT7.exe"), "MZ");
            Put(Path.Combine(opened, "RyGT7.ini"), "game=E:\\GT7\\CUSA24769\r\n");
            Put(Path.Combine(opened, "data", "gt7offline", "catalog.bin"), "cars");
            using (var form = new LoaderForm(GameKind.GT7, opened)) { }
            Check(new Settings(gt7.IniPath(opened)).Game == "E:\\GT7\\CUSA24769" && File.Exists(Path.Combine(opened, "data", "CUSA24769", "gt7offline", "catalog.bin")),
                  "Opening GT7's folder moves its settings and data");
            string log = Path.Combine(LogFiles.Folder(opened, gt7.TitleId), "setup.log");
            Check(File.Exists(log) && File.ReadAllText(log).Contains("CUSA24769.RyGT.ini") && File.ReadAllText(log).Contains("data\\CUSA24769") &&
                  !File.Exists(Path.Combine(opened, "setup.log")), "Each step is in logs\\CUSA24769\\setup.log");
            typeof(LoaderForm).GetMethod("AppendSetupLog", BindingFlags.NonPublic | BindingFlags.Static).Invoke(null, new object[] { opened, gt7.TitleId, new[] { "a line" } });
            Check(File.ReadAllText(log).Contains("a line") && !File.Exists(Path.Combine(opened, "setup.log")), "AppendSetupLog writes logs\\<serial>\\setup.log");
        }

        /// FEAT-GTS-291: ONE folder for both games: GTSport.exe and GT7.exe side by side, each game's files apart.
        static void OneFolderChecks(string root)
        {
            var gts = GameInfo.GTSport;
            var gt7 = GameInfo.GT7;
            string folder = Folder(root, "one-folder");
            Put(Path.Combine(folder, "GTSport.exe"), "MZ");
            Put(Path.Combine(folder, "GT7.exe"), "MZ");
            Put(Path.Combine(folder, "patches", "CUSA24769.xml"), "<patch/>");
            // An old RyGT.ini beside both exes: whose it is isn't clear, so it stays as it is.
            Put(Path.Combine(folder, "RyGT.ini"), "game=?\r\n");
            Put(Path.Combine(folder, "data", "gt7offline", "catalog.bin"), "cars");
            Check(Moves(folder, gts).Count == 0 && Moves(folder, gt7).Count == 0 && File.Exists(Path.Combine(folder, "RyGT.ini")) &&
                  Directory.Exists(Path.Combine(folder, "data", "gt7offline")), "Old files beside both exes: left as they are");
            File.Delete(Path.Combine(folder, "RyGT.ini"));
            Directory.Delete(Path.Combine(folder, "data"), true);

            var state = new LauncherState(folder) { Transient = true };
            state.SetRoot(GameKind.GT7, folder);
            Check(state.RootOf(GameKind.GTSport) == folder && state.RootOf(GameKind.GT7) == folder &&
                  state.Ready(GameKind.GTSport) && state.Ready(GameKind.GT7), "Both games ready in one folder");

            // Every name either game writes is its own.
            var paths = new List<string[]>
            {
                new[] { gts.IniPath(folder), gt7.IniPath(folder) },
                new[] { gts.ConfigPath(folder), gt7.ConfigPath(folder) },
                new[] { gts.OwnFolder(folder, "convert"), gt7.OwnFolder(folder, "convert") },
                new[] { gts.OwnFolder(folder, "temp0"), gt7.OwnFolder(folder, "temp0") },
                new[] { gts.OwnFolder(folder, "data"), gt7.OwnFolder(folder, "data") },
                new[] { LogFiles.Folder(folder, gts.TitleId), LogFiles.Folder(folder, gt7.TitleId) },
                new[] { App0Layout.Folder(folder, gts.TitleId), App0Layout.Folder(folder, gt7.TitleId) },
                new[] { Path.Combine(folder, "user", "savedata", gts.TitleId), Path.Combine(folder, "user", "savedata", gt7.TitleId) },
            };
            Check(paths.All(p => !string.Equals(p[0], p[1], StringComparison.OrdinalIgnoreCase)), "Each game's settings, config, convert, temp0, data, logs, app0 and saves apart");

            // Each game's settings, written through the launcher, stay in its own file.
            var sportSettings = new Settings(gts.IniPath(folder)) { Game = "D:\\GTS\\CUSA03220", StdoutLevel = "Info" };
            sportSettings.Save();
            var sevenSettings = new Settings(gt7.IniPath(folder)) { Game = "E:\\GT7\\CUSA24769", StdoutLevel = "Error" };
            sevenSettings.Save();
            OnlinePlay.WriteIni(folder, new Dictionary<string, string> { { "online", "1" } });
            Check(new Settings(gts.IniPath(folder)).Game == "D:\\GTS\\CUSA03220" && new Settings(gts.IniPath(folder)).StdoutLevel == "Info" &&
                  !File.ReadAllText(gts.IniPath(folder)).Contains("online"), "GT Sport's settings untouched by GT7's and online play's");
            Check(new Settings(gt7.IniPath(folder)).Game == "E:\\GT7\\CUSA24769" && OnlinePlay.Enabled(folder), "GT7's settings and online play in GT7's file");
            Check(!File.Exists(Path.Combine(folder, "RyGT.ini")) && !File.Exists(Path.Combine(folder, "RyGT7.ini")), "No shared settings file");

            // Both games' launcher pages on the one folder: each writes only its own files, and GT Sport's
            // CUSA03220 files are never taken for GT7's old names (GAME-004's rename is for ryGT7 folders only).
            Put(Path.Combine(folder, "shaders", "CUSA03220-amd.vkpipelinecache"), "gt sport");
            Put(Path.Combine(folder, "user", "input_config", "CUSA03220.ini"), "gt sport");
            Check(SerialMigration.MigrateGt7(folder).Count == 0, "No GAME-004 rename in a folder with GTSport.exe");
            using (var form = new LoaderForm(GameKind.GT7, folder)) { }
            using (var form = new LoaderForm(GameKind.GTSport, folder)) { }
            Check(File.Exists(gt7.ConfigPath(folder)) && File.ReadAllText(gt7.ConfigPath(folder)).Contains("\"readbacks_mode\":2") &&
                  (!File.Exists(gts.ConfigPath(folder)) || !File.ReadAllText(gts.ConfigPath(folder)).Contains("readbacks_mode")),
                  "GT7's defaults in CUSA24769.json, GT Sport's config untouched");
            Check(new Settings(gts.IniPath(folder)).Game == "D:\\GTS\\CUSA03220" && new Settings(gt7.IniPath(folder)).Game == "E:\\GT7\\CUSA24769",
                  "Opening both games keeps each one's settings");
            Check(File.ReadAllText(Path.Combine(folder, "shaders", "CUSA03220-amd.vkpipelinecache")) == "gt sport" &&
                  !File.Exists(Path.Combine(folder, "shaders", "CUSA24769-amd.vkpipelinecache")) &&
                  File.Exists(Path.Combine(folder, "user", "input_config", "CUSA03220.ini")), "GT Sport's shaders and input config stay GT Sport's");
            // GT Sport's settings in a ryGT7 folder without GTSport.exe yet: GAME-004 leaves its CUSA03220 files too.
            string gt7Only = Folder(root, "one-folder-gt7");
            Put(Path.Combine(gt7Only, "GT7.exe"), "MZ");
            Put(gt7.IniPath(gt7Only), "game=\r\n");
            Put(gts.IniPath(gt7Only), "game=D:\\GTS\r\n");
            Put(Path.Combine(gt7Only, "shaders", "CUSA03220.manifest", "a.bin"), "gt sport");
            Check(SerialMigration.MigrateGt7(gt7Only).Count == 0 && Directory.Exists(Path.Combine(gt7Only, "shaders", "CUSA03220.manifest")),
                  "GT Sport's settings in GT7's folder: no GAME-004 rename");
            Check(!Directory.Exists(Path.Combine(folder, "convert")) || Directory.GetFileSystemEntries(Path.Combine(folder, "convert")).All(e => App0Layout.IsSerial(Path.GetFileName(e))),
                  "Nothing written to convert outside a game's own folder");
        }

        /// A little-endian ELF64 x86-64 header with one PT_LOAD of 16 bytes at 0x1000, then those bytes.
        static byte[] TestElf(ulong shoff, ushort shnum)
        {
            var e = new byte[0x1010];
            new byte[] { 0x7f, (byte)'E', (byte)'L', (byte)'F', 2, 1, 1 }.CopyTo(e, 0);
            BitConverter.GetBytes((ushort)0xfe10).CopyTo(e, 0x10); BitConverter.GetBytes((ushort)62).CopyTo(e, 0x12);
            BitConverter.GetBytes(1u).CopyTo(e, 0x14); BitConverter.GetBytes(0x40ul).CopyTo(e, 0x20);
            BitConverter.GetBytes(shoff).CopyTo(e, 0x28); BitConverter.GetBytes((ushort)64).CopyTo(e, 0x34);
            BitConverter.GetBytes((ushort)56).CopyTo(e, 0x36); BitConverter.GetBytes((ushort)1).CopyTo(e, 0x38);
            BitConverter.GetBytes((ushort)64).CopyTo(e, 0x3a); BitConverter.GetBytes(shnum).CopyTo(e, 0x3c);
            BitConverter.GetBytes(1u).CopyTo(e, 0x40); BitConverter.GetBytes(0x1000ul).CopyTo(e, 0x48);
            BitConverter.GetBytes(0x10ul).CopyTo(e, 0x60); BitConverter.GetBytes(0x10ul).CopyTo(e, 0x68);
            return e;
        }

        /// A SELF wrapping TestElf(0, 0) with one segment entry of the given flags (blocked, for segment 0).
        static byte[] TestSelf(ulong flags)
        {
            byte[] elf = TestElf(0, 0);
            int header = 32 + 32, data = header + 0x40 + 0x38;
            var d = new byte[data + 0x10];
            new byte[] { 0x4f, 0x15, 0x3d, 0x1d }.CopyTo(d, 0);
            BitConverter.GetBytes((ulong)d.Length).CopyTo(d, 16); BitConverter.GetBytes((ushort)1).CopyTo(d, 24);
            BitConverter.GetBytes(flags | 0x800).CopyTo(d, 32); BitConverter.GetBytes((ulong)data).CopyTo(d, 40);
            BitConverter.GetBytes(0x10ul).CopyTo(d, 48); BitConverter.GetBytes(0x10ul).CopyTo(d, 56);
            Array.Copy(elf, 0, d, header, 0x40 + 0x38);
            return d;
        }

        static bool NotDecrypted(byte[] file)
        {
            try { byte[] elf = Self.ToElf(file, "eboot.bin"); return Self.HeaderProblem(elf) != null; }
            catch (NotDecryptedException) { return true; }
        }

        /// FIX-RT-029: Set up tells an encrypted (not decrypted) dump from a usable one before the converter.
        static void DumpChecks(string root)
        {
            Check(!NotDecrypted(TestElf(0, 0)), "A decrypted ELF without sections is usable");
            Check(!NotDecrypted(TestSelf(0x4)), "A fake-signed SELF (signed, not encrypted) is usable");
            Check(Self.ToElf(TestSelf(0x4), "eboot.bin").Length == 0x1010, "The fake-signed SELF unwraps to its ELF");
            Check(NotDecrypted(TestSelf(0x4 | 0x2)), "A SELF with encrypted segments is not decrypted");
            Check(NotDecrypted(new byte[] { 0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0 }), "A file without SELF or ELF magic is not decrypted");
            Check(NotDecrypted(TestElf(0xa63e75c, 10)), "RyGT#87: a section header table past the end of the file is not decrypted");
            Check(!NotDecrypted(TestElf(0x1000, 0)), "A section offset without sections is ignored, as the converter does");
            string log = Path.Combine(Folder(root, "convert-log"), "convert.log");
            File.WriteAllLines(log, new[] { "Console: ps4; System: Windows", "FAIL: Invalid ELF section header table (offset 0xa63e75c)" });
            var fromLog = NotDecryptedException.FromConverterLog(log, @"X:\FPKG\eboot.bin");
            Check(fromLog != null && fromLog.File == @"X:\FPKG\eboot.bin" && fromLog.Explanation.Contains("decrypt"), "The converter's ELF header error means not decrypted");
            File.WriteAllLines(log, new[] { "FAIL: relocation out of range" });
            Check(NotDecryptedException.FromConverterLog(log, "eboot.bin") == null, "Other converter failures keep the generic message");
        }

        static void WheelSettingsChecks(string root)
        {
            var folder = Path.Combine(root, "wheel-settings");
            Directory.CreateDirectory(folder);
            var legacy = Path.Combine(folder, "ryty-wheel.ini");
            const string oldSettings = "Present = 046d:c24f\r\nFfbGain = 55\r\nCapability = 0x10\r\n";
            File.WriteAllText(legacy, oldSettings);

            var gt7 = new Wheel(folder, GameInfo.GT7);
            Check(gt7.Present == 1 && gt7.Gain == 55, "GT7 inherits the shared wheel settings");
            gt7.Present = Array.IndexOf(Wheel.PresentIds, "044f:b66d");
            gt7.Save();

            var gts = new Wheel(folder, GameInfo.GTSport);
            Check(gts.Present == 1, "GT Sport keeps its wheel profile after GT7 saves");
            gts.Present = 0;
            gts.Save();

            gt7 = new Wheel(folder, GameInfo.GT7);
            gts = new Wheel(folder, GameInfo.GTSport);
            Check(Wheel.PresentIds[gt7.Present] == "044f:b66d", "GT7 reloads the native T300RS identity");
            Check(Wheel.PresentIds[gts.Present] == "0eb7:0e05", "GT Sport reloads its own profile");
            Check(File.ReadAllText(legacy) == oldSettings, "Saving preserves the shared wheel settings");
            Check(File.ReadAllText(Wheel.SettingsPath(folder, GameInfo.GT7)).Contains("Capability = 0x10"),
                "The per-game file keeps settings that are not edited by the launcher");
        }

        /// FIX-RT-063: the setup log line names each applied custom variable and its value.
        static void CustomEnvironmentLogChecks()
        {
            var entries = new List<EnvVar>
            {
                new EnvVar { Enabled = true, Name = "SHADGT_EXAMPLE", Value = "1" },
                new EnvVar { Enabled = false, Name = "SHADGT_OFF", Value = "1" },
                new EnvVar { Enabled = true, Name = "RYGT_OTHER", Value = "" },
                new EnvVar { Enabled = true, Name = "bad name", Value = "1" },
            };
            string line = CustomEnvironment.Describe(entries);
            Check(line == "2 custom environment variable(s) applied: SHADGT_EXAMPLE=1, RYGT_OTHER removed.",
                  "The setup log names each applied custom variable: " + line);
            Check(CustomEnvironment.Describe(new List<EnvVar>()) == null, "No line without custom variables");
        }

        /// FEAT-RT-173: the Picture card of both games: what is offered, what each choice saves, and what the game is started with.
        static void PictureChecks(string root)
        {
            foreach (GameKind game in new[] { GameKind.GT7, GameKind.GTSport })
            {
                bool gt7 = game == GameKind.GT7;
                string own = gt7 ? "SHADGT_GT7_" : "SHADGT_GTS_", folder = Folder(root, "picture-" + game), config = GameInfo.Of(game).ConfigPath(folder);
                Put(Path.Combine(folder, gt7 ? "GT7.exe" : "GTSport.exe"), "MZ");
                Put(config, "{\"GPU\":{\"wet_reflections\":true}}");
                Func<Dictionary<string, string>> started = delegate
                {
                    var found = new System.Collections.Specialized.StringDictionary();
                    var gpu = (Dictionary<string, object>)new System.Web.Script.Serialization.JavaScriptSerializer()
                        .Deserialize<Dictionary<string, object>>(File.ReadAllText(config))["GPU"];
                    PictureSettings.Apply(game, key => gpu.ContainsKey(key) ? gpu[key] : null, found);
                    return found.Keys.Cast<string>().ToDictionary(key => key.ToUpperInvariant(), key => found[key]);
                };
                // List, item, the switch and its value; no switch: the game's own.
                var expected = new List<string[]> {
                    new[] { "TextureSharpness", "0", null, null }, new[] { "TextureSharpness", "2", "RYGT_TEXTURE_LOD_BIAS", "-1" },
                    new[] { "ShadowResolution", "0", own + "SHADOW_MAP_SIZE", "512" }, new[] { "ShadowResolution", "1", null, null },
                    new[] { "ShadowResolution", "4", own + "SHADOW_MAP_SIZE", "8192" },
                    new[] { "WetRoadReflections", "0", "SHADGT_WET_REFLECTIONS", "0" }, new[] { "WetRoadReflections", "1", own + "WET_MIRROR_STEPS", "-1" },
                    new[] { "WetRoadReflections", "2", null, null }, new[] { "WetRoadReflections", "3", own + "WET_MIRROR_SMOOTH", "4" },
                    new[] { "WetRoadReflections", "6", own + "WET_MIRROR_SMOOTH", "32" },
                    new[] { "CarReflections", "0", own + "CUBE_PIXELS", "64" }, new[] { "CarReflections", "2", null, null },
                    new[] { "CarReflections", "4", own + "CUBE_PIXELS", "1024" },
                    new[] { "Spectators", "0", own + "NO_SPECTATORS", "1" }, new[] { "Spectators", "1", null, null } };
                if (gt7)
                {
                    expected.Add(new[] { "WetRoadReflections", "7", own + "WET_MIRROR_SMOOTH", "64" });
                    expected.Add(new[] { "ShadowDistance", "0", own + "SHADOW_RANGE", "far=0.5,split=0.5" });
                    expected.Add(new[] { "ShadowDistance", "3", own + "SHADOW_RANGE", "4" });
                }
                using (var form = new LoaderForm(game, folder))
                {
                    var pages = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                        .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(form);
                    Func<string, System.Windows.Forms.ComboBox> list = name => (System.Windows.Forms.ComboBox)pages["Graphics"].Controls.Find(name, true).SingleOrDefault();
                    foreach (var setting in PictureSettings.For(game))
                    {
                        Check(setting.Saved == null || setting.Saved.Length == setting.Items.Length, game + ", " + setting.Label + ": a saved value for each item");
                        Check(list(setting.Name) != null && list(setting.Name).SelectedIndex == setting.Default, game + ", " + setting.Label + ": the game's own unless chosen");
                    }
                    Check((list("ShadowDistance") != null) == gt7, game + ": shadow distance only in GT7");
                    Check(started().Count == 0, game + ": nothing is set for the game's own way");
                    foreach (var row in expected)
                    {
                        list(row[0]).SelectedIndex = int.Parse(row[1]);
                        var set = started();
                        Check(row[2] == null ? set.Count == 0 : set.Count == 1 && set.ContainsKey(row[2]) && set[row[2]] == row[3],
                              game + ", " + row[0] + ", " + list(row[0]).SelectedItem + ": what the game is started with");
                        using (var again = new LoaderForm(game, folder))
                        {
                            var pagesAgain = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                                .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(again);
                            Check(((System.Windows.Forms.ComboBox)pagesAgain["Graphics"].Controls.Find(row[0], true).Single()).SelectedIndex == int.Parse(row[1]),
                                  game + ", " + row[0] + ", " + list(row[0]).SelectedItem + ": selected again");
                        }
                        list(row[0]).SelectedIndex = PictureSettings.For(game).Single(s => s.Name == row[0]).Default;
                    }
                }
                // Values nobody offers, and those an older launcher saved.
                foreach (string saved in new[] { "\"128x\"", "8", "true", "null" })
                {
                    Put(config, "{\"GPU\":{\"wet_mirror_smooth\":" + saved + ",\"cube_pixels\":" + saved + ",\"shadow_map_size\":" + saved + "}}");
                    Check(started().Count == 0, game + ": the game's own for the saved value " + saved);
                }
                Put(config, "{\"GPU\":{\"wet_reflections\":false,\"wet_mirror_smooth\":\"16\"}}");
                Check(started().Count == 1 && started()["SHADGT_WET_REFLECTIONS"] == "0", game + ": wet road reflections off wins over their quality");
            }
        }

        /// FEAT-GT7-317, FEAT-GTS-536: both games' race frame rates: the Graphics page's list and what it saves, what
        /// the renderer gets for each, and RecompLauncher's list (recomplauncher.json), which has to offer the same.
        static void RaceFrameRateChecks(string root, string recompLauncher)
        {
            foreach (object saved in new object[] { null, "120", true, 0, 45, 100, 1000, 120.0 })
                Check(LoaderForm.OfferedRaceFrameRate(saved) == 30, "A race frame rate that is not offered counts as 30: " + saved);
            string folder = Folder(root, "race-frame-rate"), config = GameInfo.GT7.ConfigPath(folder);
            Put(Path.Combine(folder, "GT7.exe"), "MZ");
            Put(config, "{\"GPU\":{\"race_fps_lock\":120}}");
            using (var form = new LoaderForm(GameKind.GT7, folder))
            {
                var pages = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                    .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(form);
                var list = (System.Windows.Forms.ComboBox)pages["Graphics"].Controls.Find("RaceFrameRate", true).Single();
                Check(list.Items.Cast<string>().SequenceEqual(new[] { "30 fps (steady)", "60 fps", "90 fps", "120 fps", "144 fps", "240 fps" }),
                      "The race frame rates offered");
                Check((string)list.SelectedItem == "120 fps", "The saved race frame rate is selected");
                for (int i = 0; i < list.Items.Count; ++i)
                {
                    int rate = LoaderForm.RaceFrameRates[i];
                    list.SelectedIndex = i;
                    Check(File.ReadAllText(config).Contains("\"race_fps_lock\":" + rate), list.SelectedItem + " is saved as " + rate);
                    Check(LoaderForm.OfferedRaceFrameRate(rate) == rate, "A saved " + rate + " is kept");
                    var environment = new System.Collections.Specialized.StringDictionary();
                    LoaderForm.SetRaceFrameRate(environment, rate);
                    Check(environment["SHADGT_FPS_LOCK"] == (rate == 30 ? "30" : "60") && environment["SHADGT_RACE_RATE"] == (rate > 60 ? rate : 60).ToString(),
                          rate + " fps: the lock and the race's steps");
                }
            }
            foreach (int saved in new[] { 0, 30, 45, 100, 1000 })
                Check(LoaderForm.OfferedGtsRaceFrameRate(saved) == 60, "GT Sport's race frame rate is 60 unless another is offered: " + saved);
            folder = Folder(root, "race-frame-rate-gts");
            config = GameInfo.GTSport.ConfigPath(folder);
            Put(Path.Combine(folder, "GTSport.exe"), "MZ");
            Put(config, "{\"GPU\":{\"race_frame_rate\":120}}");
            using (var form = new LoaderForm(GameKind.GTSport, folder))
            {
                var pages = (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm)
                    .GetField("pages", BindingFlags.NonPublic | BindingFlags.Instance).GetValue(form);
                var list = (System.Windows.Forms.ComboBox)pages["Graphics"].Controls.Find("RaceFrameRate", true).Single();
                Check(list.Items.Cast<string>().SequenceEqual(new[] { "60 fps", "90 fps", "120 fps", "144 fps", "240 fps" }),
                      "GT Sport's race frame rates offered");
                Check((string)list.SelectedItem == "120 fps", "GT Sport's saved race frame rate is selected");
                for (int i = 0; i < list.Items.Count; ++i)
                {
                    int rate = LoaderForm.GtsRaceFrameRates[i];
                    list.SelectedIndex = i;
                    Check(File.ReadAllText(config).Contains("\"race_frame_rate\":" + rate), list.SelectedItem + " is saved as " + rate + " for GT Sport");
                    Check(LoaderForm.OfferedGtsRaceFrameRate(rate) == rate, "GT Sport's saved " + rate + " is kept");
                }
            }
            if (recompLauncher == null) return;
            var settings = (object[])((Dictionary<string, object>)new System.Web.Script.Serialization.JavaScriptSerializer { MaxJsonLength = int.MaxValue }
                .DeserializeObject(File.ReadAllText(recompLauncher)))["settings"];
            Func<string, string, IEnumerable<string>> offered = (id, key) =>
                ((object[])settings.Cast<Dictionary<string, object>>().Single(setting => (string)setting["id"] == id)["choices"])
                .Select(choice => (string)((Dictionary<string, object>)((Dictionary<string, object>)choice)["set"])[key]);
            Check(offered("gt7_race_fps", "GPU/race_fps_lock").SequenceEqual(LoaderForm.RaceFrameRates.Select(rate => rate.ToString())),
                  "RecompLauncher offers the same race frame rates");
            Check(offered("gts_race_fps", "GPU/race_frame_rate").SequenceEqual(LoaderForm.GtsRaceFrameRates.Select(rate => rate.ToString())),
                  "RecompLauncher offers the same race frame rates for GT Sport");
        }

        /// The Controls page's feel sliders (FEAT-RT-062), by key.
        static Dictionary<string, Slider> FeelSliders(LoaderForm form)
        {
            var flags = System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Instance;
            var page = (ControlsPage)typeof(LoaderForm).GetField("controls", flags).GetValue(form);
            return (Dictionary<string, Slider>)typeof(ControlsPage).GetField("feel", flags).GetValue(page);
        }

        /// FEAT-RT-062: both games' Controls pages read and write one controller settings file; the
        /// games' own settings move into it once, the selected game's first, and stay where they were.
        static void SharedControlsChecks(string root)
        {
            var gts = GameInfo.GTSport;
            var gt7 = GameInfo.GT7;
            string folder = Folder(root, "shared-controls");
            Put(Path.Combine(folder, "GTSport.exe"), "MZ");
            Put(Path.Combine(folder, "GT7.exe"), "MZ");
            Put(Path.Combine(folder, "patches", "CUSA24769.xml"), "<patch/>");
            string sportConfig = "{\"Input\":{\"trigger_strength\":42,\"haptics_engine\":60,\"keyboard_player\":2,\"controller_ports\":\"x\"}}";
            string sevenConfig = "{\"Input\":{\"trigger_strength\":120,\"background_controller_input\":true}}";
            Put(gts.ConfigPath(folder), sportConfig);
            Put(gt7.ConfigPath(folder), sevenConfig);
            string shared = SharedControls.PathOf(folder);
            Check(shared == Path.Combine(folder, "user", "input_config", "controller.json"), "Shared controller settings beside the bindings");

            var notes = SharedControls.Migrate(folder, gt7, gts);
            Check(notes.Count == 3 && SharedControls.ReadInt(folder, "trigger_strength", 0) == 120 &&
                  SharedControls.ReadInt(folder, "haptics_engine", 0) == 60 && SharedControls.ReadInt(folder, "keyboard_player", 0) == 1 &&
                  SharedControls.ReadInt(folder, "haptics_road", -1) == -1,
                  "Moved once: both pages' keys as the selected game had them (its default when unsaved), GT Sport's rumble, " +
                  "nothing neither had: " + string.Join(" | ", notes));
            Check(!File.ReadAllText(shared).Contains("controller_ports") && !File.ReadAllText(shared).Contains("background_controller_input"),
                  "Ports and GT7's background input stay per game");
            Check(File.ReadAllText(gts.ConfigPath(folder)) == sportConfig && File.ReadAllText(gt7.ConfigPath(folder)) == sevenConfig,
                  "The games' configs are left as they were (older renderers still read them)");
            Check(SharedControls.Migrate(folder, gts, gt7).Count == 0 && SharedControls.ReadInt(folder, "trigger_strength", 0) == 120,
                  "A second run takes nothing, even with the other game first");

            // A change on one game's page is the other's.
            using (var form = new LoaderForm(GameKind.GT7, folder))
            {
                var sliders = FeelSliders(form);
                Check(sliders.Count == SharedControls.Rumble.Length + SharedControls.Triggers.Length, "GT7's page has the HD rumble and trigger sliders");
                Check(sliders["trigger_strength"].Value == 120 && sliders["haptics_engine"].Value == 60 && sliders["haptics_road"].Value == 100,
                      "GT7's page shows the shared values (100 when unset)");
                sliders["haptics_road"].Value = 150;
            }
            Check(SharedControls.ReadInt(folder, "haptics_road", 0) == 150 && !File.ReadAllText(gt7.ConfigPath(folder)).Contains("haptics_road"),
                  "GT7's page saves to the shared file");
            using (var form = new LoaderForm(GameKind.GTSport, folder))
            {
                var sliders = FeelSliders(form);
                Check(sliders["haptics_road"].Value == 150 && sliders["trigger_strength"].Value == 120, "GT Sport's page shows GT7's change");
                sliders["trigger_lock"].Value = 0;
            }
            using (var form = new LoaderForm(GameKind.GT7, folder))
                Check(FeelSliders(form)["trigger_lock"].Value == 0, "GT7's page shows GT Sport's change");
            Check(SharedControls.ReadInt(folder, "trigger_strength", 0) == 120, "Opening the pages moves nothing again");

            // GT Sport's package ships trigger_strength 42; a GT7 player who never moved GT7's slider played at 100.
            foreach (var selected in new[] { gt7, gts })
            {
                string packaged = Folder(root, "shared-controls-packaged-" + selected.Key);
                Put(gts.ConfigPath(packaged), "{\"Input\":{\"trigger_strength\":42}}");
                Put(gt7.ConfigPath(packaged), "{\"GPU\":{\"race_fps_lock\":60}}");
                SharedControls.Migrate(packaged, selected, selected == gt7 ? gts : gt7);
                int expected = selected == gt7 ? 100 : 42;
                Check(SharedControls.ReadInt(packaged, "trigger_strength", 0) == expected,
                      selected.Short + " picked last keeps its trigger strength (" + expected + "%)");
            }
        }

        // FEAT-RT-056: the wheel UI writes H-shifter gears as joystick lines with an optional
        // device suffix; the runtime reads those exact lines.
        // FIX-RT-067: a config-only Handbrake line and an external edit survive both save paths.
        static List<string> GridNames(System.Windows.Forms.Control of)
        {
            var names = new List<string>();
            var grid = of as System.Windows.Forms.DataGridView;
            if (grid != null)
                foreach (System.Windows.Forms.DataGridViewRow row in grid.Rows)
                    foreach (System.Windows.Forms.DataGridViewCell cell in row.Cells) names.Add(Convert.ToString(cell.Value));
            foreach (System.Windows.Forms.Control child in of.Controls) names.AddRange(GridNames(child));
            return names;
        }

        static void Gt4MusicChecks() // FEAT-GT7-340
        {
            string root = Path.Combine(Path.GetTempPath(), "rygt-gt4-" + Guid.NewGuid().ToString("N"));
            try
            {
                Directory.CreateDirectory(root);
                Check(LoaderForm.Gt4MusicState("").StartsWith("Empty"), "GT4 music: no folder");
                Check(LoaderForm.Gt4MusicState(Path.Combine(root, "none")).Contains("does not exist"), "GT4 music: a missing folder");
                Check(LoaderForm.Gt4MusicState(root).StartsWith("No GT4 music"), "GT4 music: an empty folder");
                File.WriteAllText(Path.Combine(root, "GT4.VOL"), "");
                Check(LoaderForm.Gt4MusicState(root).Contains("still packed"), "GT4 music: the packed disc is named");
                string races = Path.Combine(root, "disc", "extracted", "bgm", "us");
                Directory.CreateDirectory(races);
                File.WriteAllText(Path.Combine(races, "race_01.ads"), "");
                Check(LoaderForm.Gt4MusicState(root).StartsWith("Found GT4's race music, but not"), "GT4 music: race music only");
                string menus = Path.Combine(root, "disc", "extracted", "music", "us");
                Directory.CreateDirectory(menus);
                File.WriteAllText(Path.Combine(menus, "map.sqt"), "");
                File.WriteAllText(Path.Combine(menus, "map.ins"), "");
                Check(LoaderForm.Gt4MusicState(root).StartsWith("Found GT4's menu and race music"), "GT4 music: found below the chosen folder");
                Check(LoaderForm.Gt4MusicState(menus).StartsWith("Found GT4's menu and race music"), "GT4 music: race music beside the chosen menu folder");
                Directory.Delete(races, true);
                Check(LoaderForm.Gt4MusicState(menus).StartsWith("Found GT4's menu music, but not"), "GT4 music: menu music only");

                string songs = Path.Combine(root, "songs"), list = Path.Combine(root, "found.txt");
                Directory.CreateDirectory(songs);
                Check(LoaderForm.Gt4FilesState("", list).StartsWith("Empty"), "GT4 music files: no folder");
                Check(LoaderForm.Gt4FilesState(songs, list).StartsWith("No FLAC"), "GT4 music files: an empty folder");
                File.WriteAllText(Path.Combine(songs, "Van Halen - Panama.mp3"), "");
                Check(LoaderForm.Gt4FilesState(songs, list).StartsWith("1 music file."), "GT4 music files: counted before the first start");
                File.WriteAllLines(list, new[] { "9 of GT4's 18 menu tunes and 43 of its 50 race songs", "", songs + "\\" });
                Check(LoaderForm.Gt4FilesState(songs, list).Contains("found 9 of GT4's 18 menu tunes and 43"), "GT4 music files: what the last start found");
                Check(LoaderForm.Gt4FilesState(root, list).StartsWith("1 music file."), "GT4 music files: not what another folder had");
            }
            finally { try { Directory.Delete(root, true); } catch { } }
        }

        static void SophyTrackChecks() // FEAT-GT7-333
        {
            const string name = "SHADGT_GT7_SOPHY_OFFICIAL_TRACKS";
            var env = new List<EnvVar> { new EnvVar { Enabled = true, Name = "RYGT_KEPT", Value = "1" } };
            Check(LoaderForm.SophyOfficialOnly(env), "Sophy only on official layouts: on by default");
            LoaderForm.SetSophyOfficialOnly(env, false);
            Check(env.Count == 2 && env[1].Name == name && env[1].Enabled && env[1].Value == "0" && !LoaderForm.SophyOfficialOnly(env),
                  "Sophy only on official layouts: off is the renderer's 0");
            env[1].Enabled = false;
            Check(LoaderForm.SophyOfficialOnly(env), "Sophy only on official layouts: a variable that is off does not count");
            LoaderForm.SetSophyOfficialOnly(env, true);
            Check(env.Count == 1 && env[0].Name == "RYGT_KEPT", "Sophy only on official layouts: on leaves no variable, others stay");
        }

        static void VrDetailChecks() // FEAT-GT7-899
        {
            var env = new List<EnvVar> { new EnvVar { Enabled = true, Name = "RYGT_A", Value = "1" }, new EnvVar { Enabled = false, Name = VrDetail.Cars, Value = "2" },
                                         new EnvVar { Enabled = true, Name = "RYGT_B", Value = "1" } };
            Check(VrDetail.Read(env, VrDetail.Cars, VrDetail.CarsDefault) == 3.4, "VR car detail: 3.4 while its variable is off");
            var before = System.Threading.Thread.CurrentThread.CurrentCulture;
            try
            {
                System.Threading.Thread.CurrentThread.CurrentCulture = new System.Globalization.CultureInfo("de-DE");
                VrDetail.Write(env, VrDetail.Cars, 22 / 10.0);
                Check(env.Count == 3 && env[1].Name == VrDetail.Cars && env[1].Enabled && env[1].Value == "2.2", "VR car detail: written with a point, in its old place");
                Check(VrDetail.Read(env, VrDetail.Cars, VrDetail.CarsDefault) == 2.2, "VR car detail: read again");
                VrDetail.Write(env, VrDetail.Cars, 34 / 10.0);
                Check(env[1].Value == "3.4", "VR car detail: the default is written out");
            }
            finally { System.Threading.Thread.CurrentThread.CurrentCulture = before; }
            env[1].Value = "abc";
            Check(VrDetail.Read(env, VrDetail.Cars, VrDetail.CarsDefault) == 3.4, "VR car detail: no number is the default");
            VrDetail.Write(env, VrDetail.Scenery, 0);
            Check(env.Count == 4 && env[3].Value == "0.0" && VrDetail.Read(env, VrDetail.Scenery, VrDetail.SceneryDefault) == 0, "VR scenery detail: the game's own");
            Check(VrDetail.SceneryValues.Length == VrDetail.SceneryNames.Length && VrDetail.SceneryValues[1] == VrDetail.SceneryDefault, "VR scenery detail: names and values go together");
        }

        /// FEAT-GT7-334: the Game page's Power Pack switch: off at first, for GT7 only, one value with the Advanced page's
        /// entry, and what the game is started with.
        static void PowerPackChecks(string root)
        {
            const string name = "SHADGT_GT7_POWER_PACK";
            var flags = BindingFlags.NonPublic | BindingFlags.Instance;
            string folder = Folder(root, "power-pack"), ini = GameInfo.GT7.IniPath(folder);
            Put(Path.Combine(folder, "GT7.exe"), "MZ");
            Put(Path.Combine(folder, "GTSport.exe"), "MZ");
            Func<LoaderForm, Dictionary<string, System.Windows.Forms.Panel>> pagesOf = form =>
                (Dictionary<string, System.Windows.Forms.Panel>)typeof(LoaderForm).GetField("pages", flags).GetValue(form);
            Func<LoaderForm, System.Windows.Forms.CheckBox> find = form =>
                (System.Windows.Forms.CheckBox)pagesOf(form)["Game"].Controls.Find(name, true).SingleOrDefault();
            // What StartGameGt7 gives the game from the saved settings.
            Func<string> started = delegate
            {
                var start = new System.Diagnostics.ProcessStartInfo();
                start.EnvironmentVariables.Remove(name);
                typeof(LoaderForm).GetMethod("ConfigureDisplayLaunch", BindingFlags.NonPublic | BindingFlags.Static)
                    .Invoke(null, new object[] { start, folder, GameInfo.GT7, new Settings(ini).Env });
                return start.EnvironmentVariables[name];
            };
            using (var form = new LoaderForm(GameKind.GTSport, folder))
                Check(find(form) == null, "GT Sport's Game page has no Power Pack switch");
            using (var form = new LoaderForm(GameKind.GT7, folder))
            {
                var row = find(form);
                Check(row != null && row.Enabled && !row.Checked && started() == null, "The Power Pack is off until switched on");
                row.Checked = true;
                Check(File.ReadAllLines(ini).Count(line => line == "env=1|" + name + "=1") == 1 && started() == "1", "Switched on: saved, and the game gets 1");
            }
            using (var form = new LoaderForm(GameKind.GT7, folder))
            {
                var row = find(form);
                Check(row.Checked, "The saved Power Pack switch is shown on");
                row.Checked = false;
                Check(!File.ReadAllText(ini).Contains(name) && started() == null, "Switched off: its entry is gone, the game gets nothing");

                // The Advanced page changed the same entry while the launcher was open.
                var settings = (Settings)typeof(LoaderForm).GetMethod("SettingsOf", flags).Invoke(form, new object[] { GameKind.GT7 });
                settings.Env.Add(new EnvVar { Enabled = true, Name = "RYGT_KEPT", Value = "2" });
                settings.Env.Add(new EnvVar { Enabled = true, Name = name, Value = "1" });
                form.ShowSettings("Display", false);
                form.ShowSettings("Game", false);
                typeof(System.Windows.Forms.Control).GetMethod("OnVisibleChanged", flags).Invoke(pagesOf(form)["Game"], new object[] { EventArgs.Empty });
                Check(row.Checked, "Switched on in Advanced: the Game page shows it");
                row.Checked = false;
                Check(settings.Env.Count == 1 && settings.Env[0].Name == "RYGT_KEPT" && File.ReadAllText(ini).Contains("RYGT_KEPT=2"), "The other variables stay");
            }
            Func<string, bool, EnvVar> entry = (value, enabled) => new EnvVar { Enabled = enabled, Name = name, Value = value };
            Check(!LoaderForm.PowerPackOn(new[] { entry("1", false) }, name) && !LoaderForm.PowerPackOn(new[] { entry("0", true) }, name) &&
                  !LoaderForm.PowerPackOn(new[] { entry("", true) }, name) && !LoaderForm.PowerPackOn(new[] { entry("1", true), entry("0", true) }, name) &&
                  LoaderForm.PowerPackOn(new[] { entry("0", true), entry("1", true), entry("0", false) }, name),
                  "Power Pack: on as the game would take the entries");
        }

        static void RigChecks(string root) // FEAT-GT7-793
        {
            string data = Folder(root, "rig-appdata"), game = Folder(root, "rig game");
            string link = RigPrograms.SimHubLink(data);
            Check(RigPrograms.RegisterSimHub(game, data, false) == null && !File.Exists(link), "SimHub: nothing is written while it is off");
            Check(RigPrograms.RegisterSimHub(game, data, true) != null, "SimHub: registered");
            string definition = File.ReadAllText(link);
            Check(Path.IsPathRooted(definition) && definition.StartsWith(game) && File.Exists(definition), "SimHub's link holds the definition's path, nothing else");
            string text = File.ReadAllText(definition);
            Check(text.Contains(RigPrograms.SimHubId) && text.Contains("\"DefaultUDPPort\": 33760") && text.Contains("\"ProcessName\": \"Gran Turismo 7\""),
                  "The definition names the game, its port and its process");
            // FIX-GT7-851: SimHub reads both while it runs, so what is right already is not written again.
            var old = new DateTime(2020, 1, 1);
            File.SetLastWriteTime(link, old);
            File.SetLastWriteTime(definition, old);
            Check(RigPrograms.RegisterSimHub(game, data, true).Contains("already") && File.GetLastWriteTime(link) == old && File.GetLastWriteTime(definition) == old,
                  "SimHub: registered once more, nothing is written");
            File.WriteAllText(definition, "old");
            Check(!RigPrograms.RegisterSimHub(game, data, true).Contains("already") && File.ReadAllText(definition) == text, "SimHub: an older definition is replaced");
            Check(RigPrograms.RegisterSimHub(game, data, false) != null && !File.Exists(link), "SimHub: taken out again");

            var env = new List<EnvVar> { new EnvVar { Name = RigPrograms.Pedal, Value = "1" }, new EnvVar { Name = RigPrograms.SimHub, Value = "1", Enabled = false }, new EnvVar { Name = RigPrograms.Qubic, Value = "0" } };
            Check(RigPrograms.On(env, RigPrograms.Pedal) && !RigPrograms.On(env, RigPrograms.SimHub) && !RigPrograms.On(env, RigPrograms.Qubic) && !RigPrograms.On(env, RigPrograms.Sensit),
                  "A rig switch is on only with a value, enabled");

            var other = CustomEnvironment.Copy(env);
            other.Reverse();
            Check(AdvancedPage.Same(env, other), "The Advanced page stays as it is while the list says the same");
            other[0].Enabled = !other[0].Enabled;
            Check(!AdvancedPage.Same(env, other), "The Advanced page reads the list again when the Rig page changed it");

            // The page itself: what another page switched off is gone from it, and does not come back with its next change.
            using (var form = new System.Windows.Forms.Form())
            using (var page = new System.Windows.Forms.TableLayoutPanel { Dock = System.Windows.Forms.DockStyle.Fill })
            {
                form.Controls.Add(page);
                var both = new List<EnvVar> { new EnvVar { Enabled = true, Name = RigPrograms.Qubic, Value = "1" }, new EnvVar { Enabled = true, Name = "RYGT_KEPT", Value = "2" } };
                AdvancedPage.Build(page, new System.Windows.Forms.Label(), System.Drawing.Color.Black, game, both, delegate { });
                Check(GridNames(page).Contains(RigPrograms.Qubic) && GridNames(page).Contains("RYGT_KEPT"), "The Advanced page shows a rig switch");
                AdvancedPage.ShowEnv(page, new List<EnvVar> { both[1] });
                Check(!GridNames(page).Contains(RigPrograms.Qubic) && GridNames(page).Contains("RYGT_KEPT"), "Shown again after the Rig page switched it off, it is gone there too");
            }

            // Cockpit's one button for both ways: it answers with what it became.
            bool active = false, done;
            int presses = 0;
            Func<string> press = delegate { presses++; active = !active; return "<button hx-post=\"/games/gt7/force-active\">" + (active ? "Stop Forcing Active" : "Force Active") + "</button>"; };
            RigPrograms.SwitchCockpit(true, press, out done);
            Check(done && active && presses == 1, "Cockpit is switched on");
            RigPrograms.SwitchCockpit(true, press, out done);
            Check(done && active && presses == 3, "Cockpit already on stays on");
            RigPrograms.SwitchCockpit(false, press, out done);
            Check(done && !active && presses == 4, "Cockpit is let go");
            presses = 0;
            RigPrograms.SwitchCockpit(true, delegate { presses++; return "404"; }, out done);
            Check(!done && presses == 1, "An unknown answer is not pressed again");

            // FIX-GT7-851: Cockpit without an address for GT7 does not reach it. The field as Cockpit 2.1.1 writes it.
            string ip = "", asked = null;
            int sent = 0;
            Func<string, string> cockpit = delegate (string f)
            {
                if (f != null) { sent++; asked = f; ip = f.Substring(3); }
                return "<input type=\"text\" class=\"x\" name=\"port\" value=\"33740\"/><input type=\"text\" name=\"ip\" id=\"ip\" value=\"" + ip + "\"\n placeholder=\"192.168.1.50\" hx-post=\"/settings/games/gt7/device-ip\" />";
            };
            Check(RigPrograms.PointCockpitHere(cockpit).Contains("is now") && sent == 1 && asked == "ip=127.0.0.1", "Cockpit's empty device IP becomes this PC");
            Check(RigPrograms.PointCockpitHere(cockpit) == null && sent == 1, "This PC already: nothing is sent");
            ip = "192.168.1.50";
            Check(RigPrograms.PointCockpitHere(cockpit).Contains(ip) && sent == 1 && ip == "192.168.1.50", "A console's address stays");
            ip = "";
            Check(RigPrograms.PointCockpitHere(delegate (string f) { return cockpit(null); }).Contains("did not take"), "An address that was not taken is said");
            Check(RigPrograms.PointCockpitHere(delegate (string f) { if (f != null) sent += 100; return "<html>404</html>"; }).Contains("not understood") && sent == 1, "An unknown page gets nothing sent");

            // The request itself, to a stand-in on a port of its own.
            var listener = new System.Net.Sockets.TcpListener(System.Net.IPAddress.Loopback, 0);
            listener.Start();
            string got = null;
            var server = new System.Threading.Thread(delegate ()
            {
                using (var client = listener.AcceptTcpClient())
                using (var stream = client.GetStream())
                {
                    var buffer = new byte[4096];
                    got = "";
                    while (!got.EndsWith("ip=127.0.0.1")) { int n = stream.Read(buffer, 0, buffer.Length); if (n <= 0) break; got += System.Text.Encoding.ASCII.GetString(buffer, 0, n);
                        if (got.Contains("100-continue") && got.EndsWith("\r\n\r\n")) { var go = System.Text.Encoding.ASCII.GetBytes("HTTP/1.1 100 Continue\r\n\r\n"); stream.Write(go, 0, go.Length); } }
                    var answer = System.Text.Encoding.ASCII.GetBytes("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
                    stream.Write(answer, 0, answer.Length);
                }
            });
            server.IsBackground = true;
            server.Start();
            string reply = RigPrograms.AskCockpit("http://127.0.0.1:" + ((System.Net.IPEndPoint)listener.LocalEndpoint).Port + "/settings/games/gt7/device-ip", "ip=127.0.0.1");
            server.Join(3000);
            listener.Stop();
            Check(reply == "ok" && got.StartsWith("POST /settings/games/gt7/device-ip ") && got.Contains("application/x-www-form-urlencoded") && got.Contains("HX-Request: true") && got.EndsWith("ip=127.0.0.1"),
                  "Cockpit gets the address as its own page sends it");
        }

        static void SimucubeChecks(string root) // FIX-RT-169, FEAT-GT7-450
        {
            var start = new System.Diagnostics.ProcessStartInfo("x.exe") { UseShellExecute = false };
            start.EnvironmentVariables.Remove(Wheel.WheelVariable);
            Wheel.NameSimucube(start);
            Wheel.NameSimucube(start);
            Check(start.EnvironmentVariables[Wheel.WheelVariable] == "0x16d0/0x0d66", "The Simucube Link Hub is named to SDL, once");
            start.EnvironmentVariables[Wheel.WheelVariable] = "0x1234/0x5678";
            Wheel.NameSimucube(start);
            Check(start.EnvironmentVariables[Wheel.WheelVariable] == "0x1234/0x5678,0x16d0/0x0d66", "A player's own list of wheels is kept");
            var folder = Path.Combine(root, "wheel-smoothing");
            Directory.CreateDirectory(folder);
            Check(new Wheel(folder, GameInfo.GT7).Smoothing == 50, "Smoothing starts at half");
            new Wheel(folder, GameInfo.GT7) { Smoothing = 40 }.Save();
            Check(new Wheel(folder, GameInfo.GT7).Smoothing == 40, "Smoothing is saved and read back");
        }

        static void WheelBindingChecks(string root)
        {
            var folder = Path.Combine(root, "wheel-bindings");
            Directory.CreateDirectory(folder);
            var input = Path.Combine(folder, "ryty-input.ini");
            File.WriteAllText(input, "# keep me\nCross = KEY:R1\nGear1 = JOYBUTTON:3 @ Old shifter\nHandbrake = JOYAXIS:4 @ Side device\n");

            for (int gameIndex = 0; gameIndex < 2; ++gameIndex)
            {
                GameInfo game = gameIndex == 0 ? GameInfo.GTSport : GameInfo.GT7;
                var wheel = new Wheel(folder, game);
                Check(wheel.RowOf("Handbrake") == null, "Handbrake stays config-only: no launcher row");
                var gear1 = wheel.RowOf("Gear1");
                Check(gear1 != null && !gear1.Analog, "Wheel has a discrete Gear1 row");
                var gearR = wheel.RowOf("GearR");
                Check(gearR != null && !gearR.Analog, "Wheel has a discrete GearR row");
                gear1.Source = "JOYBUTTON:16";
                gear1.DeviceName = "Shifter";
                gearR.Source = "JOYHAT:UP";
                wheel.Save();

                var text = File.ReadAllText(input);
                Check(text.Contains("Gear1 = JOYBUTTON:16 @ Shifter"), "Gear1 keeps its device suffix");
                Check(text.Contains("GearR = JOYHAT:UP"), "GearR accepts a hat binding");
                Check(text.Contains("Cross = KEY:R1"), "Non-joystick lines stay in ryty-input.ini");
                Check(text.Contains("Handbrake = JOYAXIS:4 @ Side device"), "A config-only Handbrake line survives a wheel save");
                string[] headers = {
                    "# Racing wheel (written by the RyGT launcher)",
                    "# Racing wheel (written by the RyGTS launcher)",
                    "# Racing wheel (written by RyGT Launcher)"
                };
                int headerCount = 0;
                foreach (var header in headers)
                    headerCount += text.Split(new[] { header }, StringSplitOptions.None).Length - 1;
                Check(headerCount == 1, "Only one wheel header is written");

                // FIX-RT-067: a second normal save, after an unrelated setting changes, starts
                // from the lines the first save wrote. The remapped row must not come back twice.
                wheel.InvertForces = true;
                wheel.Save();
                text = File.ReadAllText(input);
                Check(text.Split(new[] { "Gear1 = JOYBUTTON:16 @ Shifter" }, StringSplitOptions.None).Length - 1 == 1,
                    "A second normal save keeps the remapped Gear1 line once");
                Check(text.Split(new[] { "GearR = JOYHAT:UP" }, StringSplitOptions.None).Length - 1 == 1,
                    "A second normal save keeps the hat gear line once");
                Check(!text.Contains("Gear1 = JOYBUTTON:3 @ Old shifter"), "A second normal save drops the old Gear1 line");

                var reloaded = new Wheel(folder, game);
                Check(reloaded.RowOf("Gear1").Source == "JOYBUTTON:16" && reloaded.RowOf("Gear1").DeviceName == "Shifter",
                    "Gear bindings round-trip");
                Check(reloaded.RowOf("GearR").Source == "JOYHAT:UP" && reloaded.RowOf("GearR").DeviceName == null,
                    "Hat gear bindings round-trip without a device");

                // The file changing under the launcher takes the conservative save path, where the
                // rewritten header and tail block are easiest to get wrong.
                File.AppendAllText(input, "# edited outside the launcher\n");
                gear1.Source = "JOYBUTTON:20";
                gearR.Source = "JOYHAT:DOWN";
                wheel.Save();
                text = File.ReadAllText(input);
                Check(text.Contains("Gear1 = JOYBUTTON:20 @ Shifter"), "Fallback save rewrites an owned gear line");
                Check(text.Contains("GearR = JOYHAT:DOWN"), "Fallback save rewrites a hat gear line");
                Check(text.Split(new[] { "Handbrake = JOYAXIS:4 @ Side device" }, StringSplitOptions.None).Length - 1 == 1,
                    "Fallback save keeps the config-only Handbrake line once");
                Check(text.Contains("# edited outside the launcher"), "Fallback save keeps an external edit");
                headerCount = 0;
                foreach (var header in headers)
                    headerCount += text.Split(new[] { header }, StringSplitOptions.None).Length - 1;
                Check(headerCount == 1, "Fallback save still writes only one wheel header");
            }
            Check(Wheel.GearActions.Length == 8 && Wheel.GearActions[7] == "GearR", "All eight H-shifter gears are exposed");
        }

        [System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)]
        struct ProcessBasicInformation
        {
            public IntPtr ExitStatus, PebBaseAddress, AffinityMask, BasePriority, UniqueProcessId, InheritedFromUniqueProcessId;
        }

        [System.Runtime.InteropServices.DllImport("ntdll.dll")]
        static extern int NtQueryInformationProcess(IntPtr process, int infoClass, ref ProcessBasicInformation info, int size, out int length);

        /// FEAT-RT-154: the Player section's name rule, the name list and player 1's country in user\users.json.
        static void PlayerProfileChecks(string root)
        {
            Check(PlayerProfile.ValidName("Ryty_Racer-1"), "A name of letters, digits, - and _ is valid");
            Check(!PlayerProfile.ValidName("ab"), "A name under 3 characters is refused");
            Check(!PlayerProfile.ValidName("abcdefghijklmnopq"), "A name over 16 characters is refused");
            Check(!PlayerProfile.ValidName("Two words"), "A name with a space is refused");
            Check(PlayerProfile.WithFirstName("Player 1,Player 2", "Ryty") == "Ryty,Player 2", "The name replaces player 1's only");
            Check(PlayerProfile.WithFirstName("", "Ryty") == "Ryty,", "A name list is made when there is none");
            Check(PlayerProfile.WithFirstName("Ryty,Second", "") == ",Second", "An empty name sets player 1 back to default");
            string folder = Path.Combine(root, "player-profile");
            Directory.CreateDirectory(folder);
            Check(OnlinePlay.PlayerCountry(folder) == "us", "Without user\\users.json the country is us");
            OnlinePlay.SetPlayerCountry(folder, "JP");
            Check(OnlinePlay.PlayerCountry(folder) == "jp", "The country is saved lowercase for player 1");
            string users = File.ReadAllText(Path.Combine(folder, "user", "users.json"));
            Check(users.Contains("\"np_country\":\"jp\"") && users.Contains("\"np_country\":\"us\""), "Only player 1's country changes");
            bool refused = false;
            try { OnlinePlay.SetPlayerCountry(folder, "zz"); } catch (ArgumentException) { refused = true; }
            Check(refused && OnlinePlay.PlayerCountry(folder) == "jp", "An unknown code is refused");
            Check(PlayerProfile.Gt7CountryPatch("ca") == "3956750:" + PlayerProfile.Gt7CountryOriginal +
                  ":41c707434100" + "00e97afdffff0f1f840000000000", "GT7's offline country fallback writes CA");
            Check(PlayerProfile.Gt7CountryPatch("ca").Split(':')[2].Length == PlayerProfile.Gt7CountryOriginal.Length,
                  "The country patch is as long as the bytes it replaces");
        }

        static int Main(string[] args)
        {
            // FIX-RT-084: the detached-start check starts this exe again with this variable.
            if (Environment.GetEnvironmentVariable("RYGT_DETACHED_TEST") == "1") { System.Threading.Thread.Sleep(1500); return 7; }
            string root = Path.Combine(Path.GetTempPath(), "RyGT-unified-test-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(root);
            try
            {
                StateChecks(root);
                SettingsChecks(root);
                WheelSettingsChecks(root);
                WheelBindingChecks(root);
                SimucubeChecks(root);
                PowerPackChecks(root);
                RigChecks(root);
                VrDetailChecks();
                SophyTrackChecks();
                Gt4MusicChecks();
                AccentChecks();
                FontChecks();
                FormChecks(root);
                OldLauncherChecks(root);
                SerialChecks(root);
                App0Checks(root);
                SharedNameChecks(root);
                OneFolderChecks(root);
                SharedControlsChecks(root);
                DumpChecks(root);
                CustomEnvironmentLogChecks();
                RaceFrameRateChecks(root, args.Length > 0 ? args[0] : null);
                PictureChecks(root);
                PlayerProfileChecks(root);
            }
            catch (Exception e) { Console.Error.WriteLine("FAIL: " + e); return 1; }
            finally { try { Directory.Delete(root, true); } catch { } }
            Console.WriteLine("PASS: " + checks + " unified launcher checks");
            return 0;
        }
    }
}
