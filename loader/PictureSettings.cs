using System;
using System.Collections.Generic;
using System.Drawing;
using System.Linq;
using System.Windows.Forms;

namespace RyGT
{
    /// FEAT-RT-173: one row of the Graphics page's Picture card. Both games' cards are made of the same list
    /// (PictureSettings.For), so a setting has one name, one place and one wording; each game saves its own value
    /// in its own config and is started with its own switch.
    sealed class PictureSetting
    {
        public string Name;     // the list's control name
        public string Label;
        public string Hint;
        public string[] Items;  // as shown, from the cheapest to the most expensive
        public string[] Saved;  // what GPU.<Key> holds for each; null: that item is only the flag below
        public string Key;      // null: the setting is only a flag
        public int Default;     // the game's own
        public string Flag;     // GPU.<Flag> is FlagWhenFirst for the first item, else the opposite; null: none
        public bool FlagWhenFirst;
        public string Warning;  // an accent line from the item WarnFrom on
        public int WarnFrom = int.MaxValue;
        /// The switch for a saved value: name and value; not called for the game's own and for the flag's item.
        public Func<string, KeyValuePair<string, string>> Switch;
        public KeyValuePair<string, string> FlagSwitch;

        /// The item the config's values stand for; anything not offered is the game's own.
        public int Selected(Func<string, object> read)
        {
            if (Flag != null && read(Flag) is bool && (bool)read(Flag) == FlagWhenFirst) return 0;
            if (Key == null) return Default;
            string saved = read(Key) as string;
            int at = saved == null ? -1 : Array.IndexOf(Saved, saved);
            return at < 0 ? Default : at;
        }

        /// What the game is started with, or null for its own way.
        public KeyValuePair<string, string>? Start(Func<string, object> read)
        {
            int at = Selected(read);
            if (at == Default) return null;
            if (Flag != null && at == 0) return FlagSwitch;
            return Switch(Saved[at]);
        }
    }

    static class PictureSettings
    {
        static KeyValuePair<string, string> Pair(string name, string value) { return new KeyValuePair<string, string>(name, value); }

        internal static List<PictureSetting> For(GameKind game)
        {
            bool gt7 = game == GameKind.GT7;
            string own = gt7 ? "SHADGT_GT7_" : "SHADGT_GTS_";
            var list = new List<PictureSetting>();
            // Two levels were far too strong in testing, so the list stops at one.
            list.Add(new PictureSetting
            {
                Name = "TextureSharpness", Label = "Texture sharpness", Key = "texture_lod_bias",
                Items = new[] { "Game default", "Sharper (half a level)", "Sharpest (one level)" },
                Saved = new[] { "0", "-0.5", "-1" },
                Hint = "Sharper textures cost some GPU time and can shimmer in the distance.",
                Switch = value => Pair("RYGT_TEXTURE_LOD_BIAS", value)
            });
            // FEAT-SGT-476. Only in GT7: where GT Sport reads the distance is not known.
            if (gt7) list.Add(new PictureSetting
            {
                Name = "ShadowDistance", Label = "Shadow distance", Key = "shadow_range", Default = 1,
                Items = new[] { "Shorter (half)", "Game default", "Longer (2x)", "Longest (4x)" },
                Saved = new[] { "0.5", "1", "2", "4" },
                Hint = "How far from the car shadows are sharp. Further costs some GPU time.",
                Switch = value => Pair("SHADGT_GT7_SHADOW_RANGE", value == "0.5" ? "far=0.5,split=0.5" : value)
            });
            // FEAT-SGT-477, FEAT-GTS-537
            list.Add(new PictureSetting
            {
                Name = "ShadowResolution", Label = "Shadow resolution", Key = "shadow_map_size", Default = 1,
                Items = new[] { "Low (512)", "Game default (1024)", "High (2048)", "Ultra (4096)", "Extreme (8192)" },
                Saved = new[] { "512", "1024", "2048", "4096", "8192" },
                Hint = "Finer or coarser shadow edges.",
                Warning = "Very experimental: Extreme shadows may lower the frame rate and use about 1 GB more video " +
                          "memory. The game was never made for shadow maps this big, so it may crash or fail to " +
                          "load a race. If it does, pick Ultra.",
                WarnFrom = 4,
                Switch = value => Pair(own + "SHADOW_MAP_SIZE", value)
            });
            // FEAT-SGT-511, 514 and FEAT-GTS-537. GT Sport's own picture is twice as wide and high as GT7's, so its
            // largest is 32x. Off is GTS-007's switch in both games.
            var wetItems = new List<string> { "Off (much faster in the rain)", "Low (half size)", "Game default",
                                              "Smooth (4x)", "Smoother (8x)", "Finer (16x)", "Finer (32x)" };
            var wetSaved = new List<string> { null, "0.5", "1", "4", "8", "16", "32" };
            if (gt7) { wetItems.Add("Finest (64x)"); wetSaved.Add("64"); }
            list.Add(new PictureSetting
            {
                Name = "WetRoadReflections", Label = "Wet road reflections", Key = "wet_mirror_smooth", Default = 2,
                Items = wetItems.ToArray(), Saved = wetSaved.ToArray(),
                Flag = "wet_reflections", FlagWhenFirst = false, FlagSwitch = Pair("SHADGT_WET_REFLECTIONS", "0"),
                Hint = "From 4x lamps on wet roads no longer flicker, from 16x reflections are sharper too; costs GPU time.",
                Switch = value => value == "0.5" ? Pair(own + "WET_MIRROR_STEPS", "-1") : Pair(own + "WET_MIRROR_SMOOTH", value)
            });
            // FEAT-SGT-513, 514 and FEAT-GTS-537
            list.Add(new PictureSetting
            {
                Name = "CarReflections", Label = "Car reflections", Key = "cube_pixels", Default = 2,
                Items = new[] { "Lowest (64)", "Low (128)", "Game default (256)", "High (512)", "Ultra (1024, expensive)" },
                Saved = new[] { "64", "128", "256", "512", "1024" },
                Hint = gt7 ? "On the cars and in rear-view mirrors. High and Ultra need PS4 Pro mode."
                           : "The surroundings on the cars' paint and glass.",
                Warning = "Ultra is expensive: it draws 16 times the pixels of the game default, 4 times those of High, " +
                          "for every picture. It can lower the frame rate noticeably and uses more video memory. " +
                          "If races get slower, pick High.",
                WarnFrom = 4,
                Switch = value => Pair(own + "CUBE_PIXELS", value)
            });
            // FEAT-GT7-322, FEAT-GTS-537
            list.Add(new PictureSetting
            {
                Name = "Spectators", Label = "Spectators", Default = 1,
                Items = new[] { "Off (faster)", "On (game default)" },
                Flag = "no_spectators", FlagWhenFirst = true, FlagSwitch = Pair(own + "NO_SPECTATORS", "1"),
                Hint = "Off removes all crowds, which helps most on start/finish straights."
            });
            return list;
        }

        /// The switches of a game's saved settings, for its start. The Advanced page's come later and win.
        internal static void Apply(GameKind game, Func<string, object> read, System.Collections.Specialized.StringDictionary environment)
        {
            foreach (var setting in For(game))
            {
                var pair = setting.Start(read);
                if (pair != null) environment[pair.Value.Key] = pair.Value.Value;
            }
        }
    }

    partial class LoaderForm
    {
        /// FEAT-RT-173: the Picture card, the same for both games but for what only one of them can do.
        void AddPictureSettings(TableLayoutPanel graphicsPage, GameKind game)
        {
            var card = Section(graphicsPage, "Picture");
            var gpu = ReadGpuSettings(root, GameInfo.Of(game));
            foreach (var each in PictureSettings.For(game))
            {
                var setting = each;
                var list = new DarkComboBox { Name = setting.Name, DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
                list.Items.AddRange(setting.Items);
                card.Controls.Add(new SettingRow(setting.Label, list) { NoLine = true });
                // The setting's line goes under its hint.
                var hint = Hint(setting.Hint);
                hint.AutoSize = false;
                hint.MaximumSize = Size.Empty;
                hint.Dock = DockStyle.Fill;
                hint.Height = 28;
                hint.Margin = new Padding(0);
                hint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, hint.Height - 1, hint.Width, hint.Height - 1); };
                card.Controls.Add(hint);
                Label warning = null;
                if (setting.Warning != null)
                {
                    warning = Hint(setting.Warning);
                    warning.Name = setting.Name + "Warning";
                    warning.ForeColor = Dark.AccentText;
                    card.Controls.Add(warning);
                }
                list.SelectedIndex = setting.Selected(key => gpu.ContainsKey(key) ? gpu[key] : null);
                if (warning != null) warning.Visible = list.SelectedIndex >= setting.WarnFrom;
                list.SelectedIndexChanged += delegate
                {
                    int at = list.SelectedIndex;
                    if (warning != null) warning.Visible = at >= setting.WarnFrom;
                    try
                    {
                        if (setting.Flag != null) WriteSetting("GPU", setting.Flag, (at == 0) == setting.FlagWhenFirst);
                        if (setting.Key != null && setting.Saved[at] != null) WriteSetting("GPU", setting.Key, setting.Saved[at]);
                    }
                    catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
                };
            }
        }
    }
}