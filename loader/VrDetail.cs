// FEAT-GT7-899: how far away cars and scenery keep their finer models in the headset, on the Graphics page. Kept as two of
// GT7's variables, which the renderer reads and the Advanced page shows too.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Drawing;
using System.Globalization;
using System.Windows.Forms;

namespace RyGT
{
    static class VrDetail
    {
        public const string Cars = "SHADGT_VR_CAR_LOD", Scenery = "SHADGT_VR_EVEN_DETAIL";
        /// The renderer's own values when nothing is set (ryty_vr.cpp).
        public const double CarsDefault = 3.4, SceneryDefault = 1.5;
        /// What the renderer takes at most.
        public const double Least = 0.5, Most = 10;

        public static string Text(double value) { return value.ToString("0.0###", CultureInfo.InvariantCulture); }

        /// The value the game would use: the variable's, or the renderer's own without one that is on and a number.
        public static double Read(IEnumerable<EnvVar> env, string name, double standard)
        {
            double value = standard;
            foreach (EnvVar entry in env)
            {
                double set;
                if (entry.Enabled && entry.Name == name &&
                    double.TryParse(entry.Value, NumberStyles.Float, CultureInfo.InvariantCulture, out set)) value = set;
            }
            return value;
        }

        /// Written out for the default too: an older game file has another default.
        public static void Write(List<EnvVar> env, string name, double value)
        {
            int at = env.FindIndex(e => e.Name == name);
            var entry = new EnvVar { Enabled = true, Name = name, Value = Text(value) };
            env.RemoveAll(e => e.Name == name);
            if (at < 0 || at > env.Count) env.Add(entry); else env.Insert(at, entry);
        }

        /// The scenery list: what each line stands for, finest first. 0 leaves the game's own numbers alone.
        public static readonly double[] SceneryValues = { 1, SceneryDefault, 2, 0 };
        public static readonly string[] SceneryNames = { "Finest (slowest)", "Fine (default)", "Medium (faster)", "As the game made it" };
    }

    partial class LoaderForm
    {
        void BuildVrDetail(TableLayoutPanel graphicsPage)
        {
            var vr = Section(graphicsPage, "VR headset");
            var row = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0), BackColor = Color.Transparent };
            var cars = new Slider { Minimum = 10, Maximum = 60, SmallChange = 1, LargeChange = 5, Size = new Size(230, 28), AccessibleName = "Car detail in VR",
                                    Format = v => VrDetail.Text(v / 10.0) };
            var standard = new Button { Text = "Default", Size = new Size(74, 26), Margin = new Padding(6, 1, 0, 1), AccessibleName = "Car detail in VR: default" };
            row.Controls.Add(cars);
            row.Controls.Add(standard);
            vr.Controls.Add(new SettingRow("Car detail", row));
            vr.Controls.Add(Hint("How far away cars keep their finer models. " + VrDetail.Text(VrDetail.CarsDefault) + " is the default; lower is faster with many cars in view, " +
                                 "and distant cars get simpler sooner. Used in the headset only."));
            var scenery = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Scenery detail in VR" };
            vr.Controls.Add(new SettingRow("Scenery detail", scenery));
            vr.Controls.Add(Hint("Makes a difference on tracks that GT7 simplifies for the headset, such as Spa, Goodwood, Kyoto, Le Mans and Mount Panorama. " +
                                 "It acts on cars there too. Used in the headset only."));

            bool reading = false;
            var values = new List<double>();
            Action read = delegate
            {
                reading = true;
                try
                {
                    var env = SettingsOf(GameKind.GT7).Env;
                    int tenths = (int)Math.Round(Math.Max(VrDetail.Least, Math.Min(VrDetail.Most, VrDetail.Read(env, VrDetail.Cars, VrDetail.CarsDefault))) * 10);
                    // A value from the Advanced page beyond the slider's ends makes it longer.
                    cars.Minimum = Math.Min(10, tenths);
                    cars.Maximum = Math.Max(60, tenths);
                    cars.Value = tenths;
                    double kept = VrDetail.Read(env, VrDetail.Scenery, VrDetail.SceneryDefault);
                    values.Clear();
                    values.AddRange(VrDetail.SceneryValues);
                    scenery.Items.Clear();
                    scenery.Items.AddRange(VrDetail.SceneryNames);
                    if (!values.Contains(kept)) { values.Add(kept); scenery.Items.Add("Own value (" + VrDetail.Text(kept) + ")"); }
                    scenery.SelectedIndex = values.IndexOf(kept);
                }
                finally { reading = false; }
            };
            Action<string, double> write = delegate (string name, double value)
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                VrDetail.Write(s.Env, name, value);
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            read();
            graphicsPage.VisibleChanged += delegate { if (graphicsPage.Visible) read(); }; // the Advanced page may have changed them
            cars.ValueChanged += delegate { write(VrDetail.Cars, cars.Value / 10.0); };
            standard.Click += delegate { cars.Value = (int)Math.Round(VrDetail.CarsDefault * 10); };
            scenery.SelectedIndexChanged += delegate { if (scenery.SelectedIndex >= 0) write(VrDetail.Scenery, values[scenery.SelectedIndex]); };
        }
    }
}
