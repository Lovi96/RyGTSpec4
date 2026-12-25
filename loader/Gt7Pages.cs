// FEAT-GTS-290: what only Gran Turismo 7 has in the unified launcher: its Display, Graphics and
// Controls pages (ControlsPage.cs), Online and Account (Online.cs), its Set up (GT7Setup.cs, the Offline
// mode patch) and how it starts GT7.exe.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;

namespace RyGT
{
    partial class LoaderForm
    {
        /// GT7's Display, Graphics, Controls, Online and Account pages, as ryGT7's launcher had them (the
        /// Game, Shaders, About and Advanced pages are both games'; RyGTLoader.cs). Returns what to run
        /// after Rowify (the Graphics rows it replaced are shown or hidden again).
        Action BuildGt7Pages(TableLayoutPanel graphicsPage, TableLayoutPanel pro, TableLayoutPanel upscaling, TableLayoutPanel frameGen)
        {
            // ---- Graphics
            var graphics = Section(graphicsPage, "Rendering");
            // Sparks, tire smoke and other effects are always on; an older launcher could have
            // turned them off in the config.
            if (!ReadSetting("GPU", "particle_effects", true))
            {
                try { WriteSetting("GPU", "particle_effects", true); } catch { }
            }
            // Upscaling: one method at a time, scaling the game's 1920x1080 picture. AMD FSR 1 is
            // shadGT's own pass; FSR 3.1 goes through amd_fidelityfx_vk.dll (part of the release);
            // NVIDIA DLSS goes through Streamline (sl.dlss.dll and nvngx_dlss.dll in the dlss folder,
            // which the Download button fetches from NVIDIA's GitHub; DlssDownload.cs), or a
            // self-built ryGT_dlss.dll when Streamline's DLSS plugin is absent. Settings:
            // GPU.fsr_enabled, fsr3_enabled, dlss_enabled, rcas_enabled and upscale_quality (the game
            // gets the last as SHADGT_UPSCALE_QUALITY).
            bool fsr3Installed = File.Exists(Path.Combine(root, "amd_fidelityfx_vk.dll"));
            string dlssDir = Path.Combine(root, "dlss");
            Func<string, DarkComboBox, Label, FlowLayoutPanel> comboRow = (text, combo, note) =>
            {
                var row = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 4, 0, 0), WrapContents = false };
                row.Controls.Add(new Label { Text = text, AutoSize = false, Width = 110, Height = 20, BackColor = Color.Transparent, Margin = new Padding(0, 6, 8, 0) });
                row.Controls.Add(combo);
                return row;
            };
            Func<Label> noteLabel = () => new Label
            {
                AutoSize = true, MaximumSize = new Size(860, 0), BackColor = Color.Transparent, ForeColor = Dark.DimText,
                Tag = "heading", Margin = new Padding(2, 2, 0, 4)
            };
            var method = new DarkComboBox { Name = "UpscalingMethod", DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            method.Items.AddRange(new object[] { "Off", "AMD FSR 1", "AMD FSR 3.1", "NVIDIA DLSS" });
            var methodNote = noteLabel();
            methodNote.Name = "ImageQualityGuide";
            upscaling.Controls.Add(comboRow("Method", method, methodNote));
            upscaling.Controls.Add(methodNote);
            // Like the frame generation advice below: an accent line while NVIDIA DLSS is selected.
            var dlssAdvice = noteLabel();
            dlssAdvice.Name = "DlssAdvice";
            dlssAdvice.ForeColor = Dark.AccentText;
            dlssAdvice.Visible = false;
            upscaling.Controls.Add(dlssAdvice);
            // FIX-RT-168: an accent line while AMD FSR is the method, until the FSR crashes are fixed.
            var fsrAdvice = noteLabel();
            fsrAdvice.ForeColor = Dark.AccentText;
            fsrAdvice.Text = FsrCrashAdvice;
            fsrAdvice.Visible = false;
            upscaling.Controls.Add(fsrAdvice);
            // FEAT-GT7-180: shown when a configuration saved before has both NVIDIA DLSS and the PS4 Pro
            // 3200 x 1800 picture on (see the PS4 Pro mode section).
            var methodProWarning = noteLabel();
            methodProWarning.ForeColor = Dark.AccentText;
            methodProWarning.Visible = false;
            upscaling.Controls.Add(methodProWarning);

            // Quality: the size the upscaler scales to. The game always draws 1920x1080, so a mode
            // picks the output (the picture times 1.5, 1.72, 2 or 3), which is then fitted to the
            // window; Auto scales straight to the window (ryty_upscale.h in the renderer).
            var qualityKeys = RenderResolution.DlssModes;
            var qualityScales = new[] { 0.0, 1.0, 1.5, 1.0 / 0.58, 2.0, 3.0 };
            var quality = new DarkComboBox { Name = "UpscalingQuality", DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            quality.Items.AddRange(new object[] { "Auto (window size)", "Native (anti-aliasing only)", "Quality", "Balanced", "Performance", "Ultra Performance" });
            quality.SelectedIndex = Math.Max(0, Array.IndexOf(qualityKeys, ReadStringSetting("GPU", "upscale_quality", "auto")));
            var qualityNote = noteLabel();
            upscaling.Controls.Add(comboRow("Quality", quality, qualityNote));
            upscaling.Controls.Add(qualityNote);
            var rcas = AddOption(upscaling, "Sharpening (FSR)", "GPU", "rcas_enabled", true);

            // FEAT-GT7-181: the texture detail of the renderer's temporal DLSS (DLSS-GT7-002 there). With DLSS
            // the game still draws 1920x1080 and picks its texture levels for that size, so the renderer reads
            // them finer: log2(render / output) - 1 levels, as NVIDIA's DLSS guide asks. The amount follows the
            // size DLSS scales to: -2 to 3840x2160, about -1.4 to 2560x1440, nothing when the picture is not
            // enlarged (a 1080p window, the Native quality). Some may find it too sharp (fine textures can
            // shimmer in motion): Reduced drops the -1, Off the whole bias. The note gives the levels for the
            // chosen quality. GPU.dlss_texture_detail (full, reduced, off); the game gets it as
            // RYGT_DLSS_TEMPORAL_MIP_BIAS and RYGT_DLSS_TEMPORAL_MIP_EXTRA. The row only shows where the renderer
            // applies the bias: NVIDIA DLSS through Streamline (sl.dlss.dll), no frame generation (temporal DLSS
            // is off with it), and a renderer that reads those switches (an older one would ignore the setting).
            var detailKeys = new[] { "full", "reduced", "off" };
            var detail = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            detail.Items.AddRange(new object[] { "Full (recommended)", "Reduced", "Off" });
            detail.SelectedIndex = Math.Max(0, Array.IndexOf(detailKeys, ReadStringSetting("GPU", "dlss_texture_detail", "full")));
            var detailNote = noteLabel();
            var detailRow = comboRow("Texture detail", detail, detailNote);
            upscaling.Controls.Add(detailRow);
            upscaling.Controls.Add(detailNote);
            bool detailKnown = RendererReads("RYGT_DLSS_TEMPORAL_MIP_EXTRA");
            bool guestDlssKnown = RendererReads("RYGT_DLSS_OUTPUT_SIZE");
            // FEAT-RT-041: FSR 3.1 draws the scene below the output too, with the same quality modes.
            bool guestFsrKnown = guestDlssKnown && RendererReads("RYGT_FSR_GUEST_OUTPUT");

            // NVIDIA files: the Download button, the status of what is there, and Add from a folder.
            var dlssStatus = noteLabel();
            dlssStatus.Margin = new Padding(0, 2, 0, 2);
            var dlssButtons = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 8, 0, 0), WrapContents = false };
            downloadDlss = new Button { Text = "Download NVIDIA DLSS " + DlssDownload.DlssVersion, AutoSize = true, Margin = new Padding(0, 0, 6, 0) };
            addDlss = new Button { Text = "Add from a folder...", AutoSize = true, Margin = new Padding(0) };
            dlssButtons.Controls.Add(downloadDlss);
            dlssButtons.Controls.Add(addDlss);
            upscaling.Controls.Add(dlssButtons);
            upscaling.Controls.Add(dlssStatus);

            // Frame generation: one at a time, AMD's (any GPU, about 2x) or NVIDIA's (RTX 40 and
            // newer, Windows' hardware-accelerated GPU scheduling on; 2x-6x, the multiplier is
            // GPU.dlssg_frames, which the renderer gets as SHADGT_DLSSG_FRAMES). Settings:
            // GPU.framegen_enabled, dlssg_enabled.
            var fg = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            fg.Items.AddRange(new object[] { "Off", "AMD FSR 3.1 (any GPU)", "NVIDIA DLSS (RTX 40+)" });
            var fgNote = noteLabel();
            frameGen.Controls.Add(comboRow("Method", fg, fgNote));
            // FEAT-GT7-180: shown, in the warning colour, while NVIDIA DLSS frame generation is the method.
            var fgAdvice = noteLabel();
            fgAdvice.ForeColor = Dark.AccentText;
            fgAdvice.Text = "Not recommended for now: in our tests the game ran smoother without NVIDIA DLSS frame generation.";
            fgAdvice.Visible = false;
            frameGen.Controls.Add(fgAdvice);
            var mult = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            mult.Items.AddRange(new object[] { "2x", "3x (RTX 50)", "4x (RTX 50)", "5x (RTX 50)", "6x (RTX 50)" });
            mult.SelectedIndex = Math.Max(1, Math.Min(5, ReadIntSetting("GPU", "dlssg_frames", 1))) - 1;
            var multRow = comboRow("Multiplier", mult, null);
            frameGen.Controls.Add(multRow);
            frameGen.Controls.Add(fgNote);

            Action proDlssRefresh;
            var checkerboard = AddProSettings(pro, () => method.SelectedIndex == 3, methodProWarning, out proDlssRefresh);

            bool loading = true;
            Func<string, bool> has = name => File.Exists(Path.Combine(dlssDir, name));
            Func<bool> dlssReady = () => has("nvngx_dlss.dll") && ((has("sl.interposer.dll") && has("sl.common.dll") && has("sl.dlss.dll")) || has("ryGT_dlss.dll"));
            Func<bool> dlssgReady = () => has("sl.interposer.dll") && has("sl.common.dll") && has("sl.dlss_g.dll") && has("nvngx_dlssg.dll");
            Action save = delegate
            {
                if (loading) return;
                try
                {
                    int m = method.SelectedIndex;
                    WriteSetting("GPU", "fsr_enabled", m == 1 || m == 2);
                    if (m == 1 || m == 2) WriteSetting("GPU", "fsr3_enabled", m == 2);
                    WriteSetting("GPU", "dlss_enabled", m == 3);
                    WriteSetting("GPU", "upscale_quality", qualityKeys[Math.Max(0, quality.SelectedIndex)]);
                    WriteSetting("GPU", "framegen_enabled", fg.SelectedIndex == 1);
                    WriteSetting("GPU", "dlssg_enabled", fg.SelectedIndex == 2);
                    if (fg.SelectedIndex == 2) WriteSetting("GPU", "dlssg_frames", mult.SelectedIndex + 1);
                }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            Action refresh = delegate
            {
                bool dlssOk = dlssReady(), dlssgOk = dlssgReady();
                int m = method.SelectedIndex;
                bool fsrScene = m == 2 && guestFsrKnown && fsr3Installed;
                string autoLabel = m == 3 || fsrScene ? RenderResolution.DlssLabels[0] : "Auto (window size)";
                if (!Equals(quality.Items[0], autoLabel)) quality.Items[0] = autoLabel;
                string nativeLabel = m == 3 ? DlaaLabel : "Native (anti-aliasing only)";
                if (!Equals(quality.Items[1], nativeLabel)) quality.Items[1] = nativeLabel;
                methodNote.Text = m == 0 ? Native4kGuide
                                : m == 1 ? "Any GPU. Light and simple."
                                : m == 2 ? (fsr3Installed ? "Any GPU. Sharper than FSR 1." : "Needs amd_fidelityfx_vk.dll next to Gran Turismo 7.exe.")
                                : dlssOk && quality.SelectedIndex == 1 ? DlaaGuide
                                : dlssOk ? UseDlssGuide
                                         : "RTX cards only. Download the NVIDIA files below first.";
                dlssAdvice.Text = m == 3 ? DlssAdvice : "";
                dlssAdvice.Visible = m == 3;
                fsrAdvice.Visible = m == 1 || m == 2;
                bool scaler = m == 2 || m == 3;
                quality.Enabled = scaler;
                int q = Math.Max(0, quality.SelectedIndex);
                if (!scaler)
                    qualityNote.Text = m == 1 ? "FSR 1 always scales to the window size." : "Pick FSR 3.1 or DLSS to choose a quality.";
                else if (m == 3)
                    qualityNote.Text = DlssModeGuide(q);
                else if (fsrScene)
                    qualityNote.Text = q == 1 ? "FSR 3.1 anti-aliases the scene at the full render resolution."
                                              : DlssModeGuide(q).Replace("DLAA", "FSR 3.1 native anti-aliasing");
                else if (q == 0)
                    qualityNote.Text = "Auto targets the window size (1920 × 1080 " + Dark.Arrow + " 3840 × 2160 in a 4K window).";
                else
                {
                    int w = (int)Math.Round(1920 * qualityScales[q]), h = (int)Math.Round(1080 * qualityScales[q]);
                    qualityNote.Text = q == 1 ? "Input and output have the same dimensions."
                                              : "Base PS4 renders at 1920 × 1080 and reconstructs to " + w + " × " + h + ".";
                }
                rcas.Visible = m == 1 || m == 2;
                // FEAT-GT7-181 (the row on screen is the list's parent, as for the multiplier below).
                bool detailShown = m == 3 && detailKnown && fg.SelectedIndex == 0 && has("sl.dlss.dll") &&
                    !(guestDlssKnown && has("ryGT_dlss.dll") && (SavedProMode() == "off" || SavedProMode() == "1080p") &&
                      !ReadSetting("GPU", "hdr_allowed", false) && Environment.GetEnvironmentVariable("RYGT_DLSS_GUEST_OUTPUT") != "0");
                (detail.Parent ?? detailRow).Visible = detailShown;
                detailNote.Visible = detailShown;
                int d = Math.Max(0, detail.SelectedIndex);
                // How many levels finer: how much DLSS enlarges the picture (log2 of the scale), plus one for
                // Full. With Auto the scale is the window's, which the launcher does not know: two examples.
                Func<double, string> levels = value =>
                {
                    string text = value.ToString("0.#", System.Globalization.CultureInfo.InvariantCulture);
                    return text + (text == "1" ? " level" : " levels");
                };
                double enlarged = q >= 2 ? Math.Log(qualityScales[q], 2) : 0;
                if (d == 2)
                    detailNote.Text = "Textures as the game reads them at 1920 x 1080: the softest, nothing added.";
                else if (q == 1)
                    detailNote.Text = "DLAA uses the native texture detail.";
                else if (d == 0)
                    detailNote.Text = "Textures are read finer, one level for each doubling of the picture by DLSS plus one more, as NVIDIA advises: " +
                                      (q == 0 ? "about 1.4 levels in a 2560 x 1440 window, 2 in a 3840 x 2160 one, none at 1920 x 1080. "
                                              : levels(enlarged + 1) + " at this quality. ") +
                                      "The sharpest; fine textures can shimmer in motion. It comes on top of Texture sharpness: with Full, leave that on Game default.";
                else
                    detailNote.Text = "One level less than Full: " +
                                      (q == 0 ? "about 0.4 levels in a 2560 x 1440 window, 1 in a 3840 x 2160 one, none at 1920 x 1080. "
                                              : levels(enlarged) + " at this quality. ") +
                                      "A little softer, less shimmer. It comes on top of Texture sharpness.";
                fgNote.Text = fg.SelectedIndex == 0 ? "Off: the game's own frame rate."
                            : fg.SelectedIndex == 1 ? (fsr3Installed ? "About 2x the frames on any GPU." : "Needs amd_fidelityfx_vk.dll next to Gran Turismo 7.exe.")
                            : dlssgOk ? "Generated frames between game frames. RTX 40 or newer; RTX 20/30 with MFG-Unlocker 1.7.3 placed in the dlss folder."
                                      : "RTX 40 or newer. Download the NVIDIA files above first.";
                // The launcher turns the label + list rows into SettingRows (Rowify), so the row on
                // screen is the list's parent, not multRow.
                (mult.Parent ?? multRow).Visible = fg.SelectedIndex == 2;
                // FIX-RT-168: AMD FSR frame generation gets the FSR crash advice.
                fgAdvice.Text = fg.SelectedIndex == 1 ? FsrCrashAdvice
                              : "Not recommended for now: in our tests the game ran smoother without NVIDIA DLSS frame generation.";
                fgAdvice.Visible = fg.SelectedIndex == 1 || fg.SelectedIndex == 2;
                var missing = new List<string>();
                if (!has("nvngx_dlss.dll")) missing.Add("nvngx_dlss.dll");
                if (!has("sl.interposer.dll") || !has("sl.common.dll")) missing.Add("Streamline");
                else if (!has("sl.dlss.dll") && !has("ryGT_dlss.dll")) missing.Add("sl.dlss.dll");
                if (!has("sl.dlss_g.dll") && has("sl.interposer.dll")) missing.Add("sl.dlss_g.dll");
                if (!has("nvngx_dlssg.dll")) missing.Add("nvngx_dlssg.dll");
                bool none = !has("nvngx_dlss.dll") && !has("sl.interposer.dll") && !has("nvngx_dlssg.dll");
                dlssStatus.Text = none
                    ? "NVIDIA DLSS files: not installed. RyGT7 does not include them; the button downloads NVIDIA's own signed files from NVIDIA's GitHub."
                    : "NVIDIA DLSS files: " + (has("nvngx_dlss.dll") ? "DLSS " + FileVersion(Path.Combine(dlssDir, "nvngx_dlss.dll")) : "no DLSS") +
                      ", " + (has("sl.interposer.dll") ? "Streamline " + FileVersion(Path.Combine(dlssDir, "sl.interposer.dll")) : "no Streamline") +
                      (missing.Count == 0 ? ". Ready." : ". Missing: " + string.Join(", ", missing) + ".");
                proDlssRefresh(); // FEAT-GT7-180
            };
            Action load = delegate
            {
                loading = true;
                bool dlssOn = ReadSetting("GPU", "dlss_enabled", false) && dlssReady();
                bool fsrOn = ReadSetting("GPU", "fsr_enabled", false);
                method.SelectedIndex = dlssOn ? 3 : !fsrOn ? 0 : ReadSetting("GPU", "fsr3_enabled", true) && fsr3Installed ? 2 : 1;
                bool dlssgOn = ReadSetting("GPU", "dlssg_enabled", false) && dlssgReady();
                fg.SelectedIndex = dlssgOn ? 2 : ReadSetting("GPU", "framegen_enabled", false) && fsr3Installed ? 1 : 0;
                loading = false;
                refresh();
            };
            Action refreshDlss = delegate { load(); };
            int lastMethod = -1, lastFg = -1;
            method.SelectedIndexChanged += delegate
            {
                if (!loading && ((method.SelectedIndex == 3 && !dlssReady()) || (method.SelectedIndex == 2 && !fsr3Installed)))
                {
                    MessageBox.Show(this, method.SelectedIndex == 3
                        ? "DLSS needs NVIDIA's files. Use \"Download NVIDIA DLSS\" first (RTX cards only)."
                        : "FSR 3.1 needs amd_fidelityfx_vk.dll next to Gran Turismo 7.exe.");
                    method.SelectedIndex = Math.Max(0, lastMethod);
                    return;
                }
                // FEAT-GT7-180: not with the PS4 Pro 3200 x 1800 picture (unless a saved configuration already
                // has both: lastMethod is then DLSS, and the warnings say so).
                if (!loading && method.SelectedIndex == 3 && lastMethod != 3 && checkerboard.Checked)
                {
                    MessageBox.Show(this, CheckerboardWarning + " " + UseDlssGuide, "PS4 Pro and DLSS");
                    method.SelectedIndex = Math.Max(0, lastMethod);
                    return;
                }
                lastMethod = method.SelectedIndex;
                save();
                refresh();
                refreshSceneChoice();
            };
            quality.SelectedIndexChanged += delegate { save(); refresh(); refreshSceneChoice(); };
            detail.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "dlss_texture_detail", detailKeys[Math.Max(0, detail.SelectedIndex)]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
                refresh();
            };
            fg.SelectedIndexChanged += delegate
            {
                if (!loading && ((fg.SelectedIndex == 2 && !dlssgReady()) || (fg.SelectedIndex == 1 && !fsr3Installed)))
                {
                    MessageBox.Show(this, fg.SelectedIndex == 2
                        ? "DLSS frame generation needs NVIDIA's files. Use \"Download NVIDIA DLSS\" first (RTX 40 or newer)."
                        : "FSR frame generation needs amd_fidelityfx_vk.dll next to Gran Turismo 7.exe.");
                    fg.SelectedIndex = Math.Max(0, lastFg);
                    return;
                }
                lastFg = fg.SelectedIndex;
                save();
                refresh();
            };
            mult.SelectedIndexChanged += delegate { save(); };
            load();
            lastMethod = method.SelectedIndex;
            lastFg = fg.SelectedIndex;
            addDlss.Click += delegate
            {
                // The game keeps the DLSS files open while it runs (#61).
                var games = GameInfo.GT7.Running(); // FEAT-RT-082: either name
                bool gameRunning = games.Length != 0;
                foreach (var process in games) process.Dispose();
                if (gameRunning)
                {
                    MessageBox.Show(this, "Close GT7 before adding or replacing the DLSS files.");
                    return;
                }
                using (var dialog = new FolderBrowserDialog
                {
                    Description = "Pick the folder with your NVIDIA DLSS files: nvngx_dlss.dll and Streamline's " +
                                  "sl.*.dll for upscaling; for frame generation also nvngx_dlssg.dll and " +
                                  "NvLowLatencyVk.dll (from NVIDIA's DLSS and Streamline SDKs)."
                })
                {
                    if (dialog.ShowDialog(this) != DialogResult.OK) return;
                    var names = new[] { "nvngx_dlss.dll", "nvngx_dlssg.dll", "sl.interposer.dll", "sl.common.dll",
                                        "sl.dlss.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "NvLowLatencyVk.dll" };
                    string report = CopyDlssFiles(dialog.SelectedPath, names, dlssDir);
                    refreshDlss();
                    MessageBox.Show(this, report);
                }
            };
            // Download NVIDIA DLSS: NVIDIA's DLSS and Streamline files from NVIDIA's GitHub, pinned
            // versions checked by SHA-256 and NVIDIA's signature (DlssDownload.cs); no admin rights.
            downloadDlss.Click += delegate
            {
                var games = GameInfo.GT7.Running(); // FEAT-RT-082: either name
                bool gameRunning = games.Length != 0;
                foreach (var process in games) process.Dispose();
                if (gameRunning)
                {
                    MessageBox.Show(this, "Close GT7 before downloading the DLSS files.");
                    return;
                }
                if (MessageBox.Show(this,
                        "Download NVIDIA DLSS " + DlssDownload.DlssVersion + " and Streamline " + DlssDownload.StreamlineVersion +
                        " (about 70 MB) into the dlss folder?\n\n" +
                        "From: NVIDIA's own GitHub repositories (github.com/NVIDIA/DLSS and github.com/NVIDIA-RTX/Streamline). " +
                        "RyGT7 does not ship these files.\n\n" +
                        "Checks: each file must match a pinned SHA-256 hash and carry NVIDIA Corporation's digital " +
                        "signature, or it is not used.\n\n" +
                        "Needs an NVIDIA RTX card (frame generation: RTX 40 or newer). The files are NVIDIA's, under " +
                        "NVIDIA's licenses (see dlss\\" + DlssDownload.NoticeName + ").", "Download NVIDIA DLSS",
                        MessageBoxButtons.OKCancel) != DialogResult.OK) return;
                // Busy like Set up, so the state timer keeps Play, Set up and both DLSS buttons off
                // while the files in the dlss folder are replaced one by one.
                busy = true;
                RefreshState();
                status.Text = "Downloading the NVIDIA DLSS files...";
                var worker = new Thread(() =>
                {
                    string message;
                    try
                    {
                        int count = DlssDownload.Install(dlssDir, text => BeginInvoke((Action)(() => dlssStatus.Text = text)));
                        message = count == 0 ? "The NVIDIA DLSS files were already up to date."
                                             : "Downloaded and checked " + count + " NVIDIA DLSS file(s).";
                    }
                    catch (Exception e)
                    {
                        message = "Could not download the DLSS files: " + e.Message;
                    }
                    BeginInvoke((Action)(() =>
                    {
                        busy = false;
                        RefreshState();
                        refreshDlss();
                        MessageBox.Show(this, message);
                    }));
                }) { IsBackground = true };
                worker.Start();
            };
            // Race frame rate (GPU.race_fps_lock, the game gets it as SHADGT_FPS_LOCK): an even 30
            // by default; 60 when the PC keeps up. Busy race sections can stay under 60, and frames of
            // 16.7, 33 and 50 ms mixed judder more than an even 30. FEAT-GT7-317: above 60 the race
            // is worked out anew for every picture (SHADGT_RACE_RATE), and an accent line says what that
            // needs.
            var fpsRow = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 4, 0, 2), WrapContents = false };
            var fpsLock = new DarkComboBox { Name = "RaceFrameRate", DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            fpsLock.Items.AddRange(RaceFrameRates.Select(rate => (object)(rate == 30 ? "30 fps (steady)" : rate + " fps")).ToArray());
            fpsRow.Controls.Add(new Label { Text = "Race frame rate", AutoSize = false, Width = 196, Height = 20, BackColor = Color.Transparent, Margin = new Padding(0, 6, 8, 0) });
            fpsRow.Controls.Add(fpsLock);
            graphics.Controls.Add(fpsRow);
            var fpsNote = noteLabel();
            fpsNote.ForeColor = Dark.AccentText;
            fpsNote.Text = "Above 60 fps is experimental and works in offline races. The race is then worked out anew for every " +
                           "picture, which needs a fast processor; with one that is too slow it goes on at 60. Menus, replays " +
                           "and online races stay at 60. The headset has a race rate of its own.";
            graphics.Controls.Add(fpsNote);
            fpsLock.SelectedIndex = Array.IndexOf(RaceFrameRates, OfferedRaceFrameRate(ReadIntSetting("GPU", "race_fps_lock", 30)));
            fpsNote.Visible = RaceFrameRates[fpsLock.SelectedIndex] > 60;
            // Texture sharpness (GPU.texture_lod_bias, the game gets it as RYGT_TEXTURE_LOD_BIAS):
            // textures are read at finer detail levels than GT7 asks for. Two levels were far too
            // strong in testing, so the list stops at one.
            var sharpnessValues = new[] { "0", "-0.5", "-1" };
            var sharpness = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            sharpness.Items.AddRange(new object[] { "Game default", "Sharper (half a level)", "Sharpest (one level)" });
            graphics.Controls.Add(new SettingRow("Texture sharpness", sharpness) { NoLine = true });
            // The setting's line goes under its hint.
            var sharpnessHint = Hint("Sharper textures cost some GPU time and can shimmer in the distance.");
            sharpnessHint.AutoSize = false;
            sharpnessHint.MaximumSize = Size.Empty;
            sharpnessHint.Dock = DockStyle.Fill;
            sharpnessHint.Height = 28;
            sharpnessHint.Margin = new Padding(0);
            sharpnessHint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, sharpnessHint.Height - 1, sharpnessHint.Width, sharpnessHint.Height - 1); };
            graphics.Controls.Add(sharpnessHint);
            sharpness.SelectedIndex = Math.Max(0, Array.IndexOf(sharpnessValues, ReadStringSetting("GPU", "texture_lod_bias", "0")));
            sharpness.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "texture_lod_bias", sharpnessValues[sharpness.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FEAT-SGT-476: shadow distance (GPU.shadow_range, the game gets it as SHADGT_GT7_SHADOW_RANGE):
            // GT7's real-time shadows reach further before the coarse whole-circuit shadow map takes
            // over. The Advanced page's SHADGT_GT7_SHADOW_RANGE wins, for other values.
            var shadowValues = new[] { "1", "2", "4" };
            var shadowRange = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            shadowRange.Items.AddRange(new object[] { "Game default", "Longer (2x)", "Longest (4x)" });
            graphics.Controls.Add(new SettingRow("Shadow distance", shadowRange) { NoLine = true });
            var shadowHint = Hint("Sharp shadows further from the car. Costs some GPU time.");
            shadowHint.AutoSize = false;
            shadowHint.MaximumSize = Size.Empty;
            shadowHint.Dock = DockStyle.Fill;
            shadowHint.Height = 28;
            shadowHint.Margin = new Padding(0);
            shadowHint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, shadowHint.Height - 1, shadowHint.Width, shadowHint.Height - 1); };
            graphics.Controls.Add(shadowHint);
            shadowRange.SelectedIndex = Math.Max(0, Array.IndexOf(shadowValues, ReadStringSetting("GPU", "shadow_range", "1")));
            shadowRange.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "shadow_range", shadowValues[shadowRange.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FEAT-SGT-477: shadow resolution (GPU.shadow_map_size, the game gets it as
            // SHADGT_GT7_SHADOW_MAP_SIZE): the real-time shadow cascades at 2048, 4096 or 8192 texels.
            // Extreme (8192) takes about 1 GB of video memory for the shadows alone: an accent line says so.
            var shadowSizes = new[] { "1024", "2048", "4096", "8192" };
            var shadowSize = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            shadowSize.Items.AddRange(new object[] { "Game default (1024)", "High (2048)", "Ultra (4096)", "Extreme (8192)" });
            graphics.Controls.Add(new SettingRow("Shadow resolution", shadowSize));
            var shadowSizeWarning = noteLabel();
            shadowSizeWarning.ForeColor = Dark.AccentText;
            shadowSizeWarning.Text = "Very experimental: Extreme shadows may lower the frame rate and use about 1 GB more video " +
                                     "memory. The game was never made for shadow maps this big, so it may crash or fail to " +
                                     "load a race. If it does, pick Ultra.";
            graphics.Controls.Add(shadowSizeWarning);
            shadowSize.SelectedIndex = Math.Max(0, Array.IndexOf(shadowSizes, ReadStringSetting("GPU", "shadow_map_size", "1024")));
            shadowSizeWarning.Visible = shadowSize.SelectedIndex == 3;
            shadowSize.SelectedIndexChanged += delegate
            {
                shadowSizeWarning.Visible = shadowSize.SelectedIndex == 3;
                try { WriteSetting("GPU", "shadow_map_size", shadowSizes[shadowSize.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FEAT-SGT-511: wet road reflections (GPU.wet_mirror_smooth, the game gets it as
            // SHADGT_GT7_WET_MIRROR_SMOOTH): the picture a wet road mirrors with 4 to 64 samples for
            // each pixel of the game's 512x256; from 16 on it is larger (1024x512, at 64 2048x1024).
            var wetRoad = new DarkComboBox { Name = "WetRoadReflections", DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            wetRoad.Items.AddRange(new object[] { "Game default", "Smooth (4x)", "Smoother (8x)", "Finer (16x)", "Finer (32x)", "Finest (64x)" });
            graphics.Controls.Add(new SettingRow("Wet road reflections", wetRoad) { NoLine = true });
            var wetRoadHint = Hint("No flickering lamps on wet roads. From 16x the reflections are sharper too; costs GPU time.");
            wetRoadHint.AutoSize = false;
            wetRoadHint.MaximumSize = Size.Empty;
            wetRoadHint.Dock = DockStyle.Fill;
            wetRoadHint.Height = 28;
            wetRoadHint.Margin = new Padding(0);
            wetRoadHint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, wetRoadHint.Height - 1, wetRoadHint.Width, wetRoadHint.Height - 1); };
            graphics.Controls.Add(wetRoadHint);
            wetRoad.SelectedIndex = Math.Max(0, Array.IndexOf(WetRoadSamples, ReadStringSetting("GPU", "wet_mirror_smooth", WetRoadSamples[0])));
            wetRoad.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "wet_mirror_smooth", WetRoadSamples[wetRoad.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FEAT-SGT-513: car reflections (GPU.cube_pixels, the game gets it as SHADGT_GT7_CUBE_PIXELS): the picture
            // around the cars that their paint and glass mirror, with sides of 512 or 1024 pixels.
            var carMirror = new DarkComboBox { Name = "CarReflections", DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            carMirror.Items.AddRange(new object[] { "Game default (256)", "High (512)", "Ultra (1024, expensive)" });
            graphics.Controls.Add(new SettingRow("Car reflections", carMirror) { NoLine = true });
            var carMirrorHint = Hint("Sharper on the cars and in rear-view mirrors. Needs PS4 Pro mode.");
            carMirrorHint.AutoSize = false;
            carMirrorHint.MaximumSize = Size.Empty;
            carMirrorHint.Dock = DockStyle.Fill;
            carMirrorHint.Height = 28;
            carMirrorHint.Margin = new Padding(0);
            carMirrorHint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, carMirrorHint.Height - 1, carMirrorHint.Width, carMirrorHint.Height - 1); };
            graphics.Controls.Add(carMirrorHint);
            // 1024 is 16 times the pixels of the game's own, about three 1080p pictures drawn anew each time: said when chosen.
            var carMirrorWarning = noteLabel();
            carMirrorWarning.Name = "CarReflectionsWarning";
            carMirrorWarning.ForeColor = Dark.AccentText;
            carMirrorWarning.Text = "Ultra is expensive: it draws 16 times the pixels of the game default, 4 times those of High, " +
                                    "for every picture. It can lower the frame rate noticeably and uses more video memory. " +
                                    "If races get slower, pick High.";
            graphics.Controls.Add(carMirrorWarning);
            carMirror.SelectedIndex = Math.Max(0, Array.IndexOf(CarReflectionSizes, ReadStringSetting("GPU", "cube_pixels", CarReflectionSizes[0])));
            carMirrorWarning.Visible = carMirror.SelectedIndex == 2;
            carMirror.SelectedIndexChanged += delegate
            {
                carMirrorWarning.Visible = carMirror.SelectedIndex == 2;
                try { WriteSetting("GPU", "cube_pixels", CarReflectionSizes[carMirror.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FEAT-GT7-322: spectators (GPU.no_spectators, the game gets it as SHADGT_GT7_NO_SPECTATORS=1):
            // Off loads every track without its crowd.
            var spectators = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat };
            spectators.Items.AddRange(new object[] { "On (game default)", "Off (faster)" });
            graphics.Controls.Add(new SettingRow("Spectators", spectators) { NoLine = true });
            var spectatorsHint = Hint("Off removes all crowds. Improves the frame rate a lot on start/finish straights.");
            spectatorsHint.AutoSize = false;
            spectatorsHint.MaximumSize = Size.Empty;
            spectatorsHint.Dock = DockStyle.Fill;
            spectatorsHint.Height = 28;
            spectatorsHint.Margin = new Padding(0);
            spectatorsHint.Paint += (sender, e) => { using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, spectatorsHint.Height - 1, spectatorsHint.Width, spectatorsHint.Height - 1); };
            graphics.Controls.Add(spectatorsHint);
            spectators.SelectedIndex = ReadSetting("GPU", "no_spectators", false) ? 1 : 0;
            spectators.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "no_spectators", spectators.SelectedIndex == 1); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // Shader cache size (GPU.driver_cache_gb, GPU.driver_cache_unlimited; the game gets it as
            // RYGT_DRIVER_CACHE_MAX_MB): the renderer's saved GPU shader cache, like NVIDIA's own
            // setting. 0 turns it off; a bigger cache keeps more cars and tracks compiled, and is saved
            // less often as it grows (each save copies it whole).
            // The driver keeps it in RAM, a little more than the file; a file over the limit is not loaded.
            var cacheRow = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 4, 0, 2), WrapContents = false };
            cacheRow.Controls.Add(new Label { Text = "Shader cache size (GB, 0 = off)", AutoSize = false, Width = 196, Height = 20, BackColor = Color.Transparent, Margin = new Padding(0, 6, 8, 0) });
            var cacheSize = new NumericUpDown { Minimum = 0, Maximum = 100, DecimalPlaces = 0, Increment = 1, Width = 70,
                                                Value = Math.Max(0, Math.Min(100, ReadIntSetting("GPU", "driver_cache_gb", 2))) };
            var cacheUnlimited = new DarkCheckBox { Text = "Unlimited", AutoSize = true, Checked = ReadSetting("GPU", "driver_cache_unlimited", false), Margin = new Padding(10, 4, 0, 0) };
            cacheSize.Enabled = !cacheUnlimited.Checked;
            cacheRow.Controls.Add(cacheSize);
            cacheRow.Controls.Add(cacheUnlimited);
            graphics.Controls.Add(cacheRow);
            cacheSize.ValueChanged += delegate
            {
                try { WriteSetting("GPU", "driver_cache_gb", (int)cacheSize.Value); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            cacheUnlimited.CheckedChanged += delegate
            {
                cacheSize.Enabled = !cacheUnlimited.Checked;
                try { WriteSetting("GPU", "driver_cache_unlimited", cacheUnlimited.Checked); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // FIX-RT-037: the "AMD graphics fix" box (FIX-220, GPU.amd_graphics_fix, passed as
            // RYGT_AMD_SINGLE_SAMPLE_BARYCENTRIC) is gone. The renderer's own AMD fixes made it
            // unneeded, and with it on, shaders loaded slower and RX 6000 cards could crash loading
            // a race. A saved amd_graphics_fix=true is no longer read.
            // (FEAT-GTS-290: the shader pre-translation and compile pack boxes are on the Shaders page.)
            fpsLock.SelectedIndexChanged += delegate
            {
                fpsNote.Visible = RaceFrameRates[fpsLock.SelectedIndex] > 60;
                try { WriteSetting("GPU", "race_fps_lock", RaceFrameRates[fpsLock.SelectedIndex]); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };

            BuildVrDetail(graphicsPage); // FEAT-GT7-899

            // ---- Controls: the page both games share (BuildControlsPage, FEAT-RT-062).
            BuildControlsPage();

            // ---- Online: hosting, joining a friend (Online.cs)
            BuildOnlinePage();
            // ---- Account: the online account (Online.cs); nothing asks for one at start
            BuildAccountPage();
            BuildTrophiesPage();

            return refresh;
        }

        /// FEAT-SGT-511: the samples a pixel of the Graphics page's "Wet road reflections"; the first is the game's own.
        internal static readonly string[] WetRoadSamples = { "1", "4", "8", "16", "32", "64" };

        /// FEAT-SGT-513: the pixels a side of "Car reflections"; the first is the game's own.
        internal static readonly string[] CarReflectionSizes = { "256", "512", "1024" };

        /// What the game is started with for a saved setting; null: nothing, the game's own.
        internal static string WetRoadVariable(object saved) { return Chosen(WetRoadSamples, saved); }
        internal static string CarReflectionVariable(object saved) { return Chosen(CarReflectionSizes, saved); }
        static string Chosen(string[] offered, object saved)
        {
            int at = Array.IndexOf(offered, saved as string);
            return at > 0 ? offered[at] : null;
        }

        static readonly string[] FirmwareModulesGt7 = { "libSceFont", "libSceFontFt", "libSceFreeTypeOt", "libSceJson2", "libSceNgs2" };



        /// The largest dedicated video memory of the display adapters, in GB (0 when unknown):
        /// the drivers' HardwareInformation.qwMemorySize (64-bit, unlike WMI's AdapterRAM).
        static int InstalledVramGb()
        {
            long best = 0;
            try
            {
                using (var cls = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(
                    @"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"))
                {
                    if (cls == null) return 0;
                    foreach (var name in cls.GetSubKeyNames())
                    {
                        try
                        {
                            using (var adapter = cls.OpenSubKey(name))
                            {
                                object size = adapter == null ? null : adapter.GetValue("HardwareInformation.qwMemorySize");
                                if (size is long) best = Math.Max(best, (long)size);
                            }
                        }
                        catch { } // Properties and other keys can't be opened
                    }
                }
            }
            catch { }
            return (int)Math.Round(best / (1024.0 * 1024 * 1024));
        }


        void AddGt7HdrLevels(TableLayoutPanel hdr, CheckBox hdrOutput)
        {
            // FIX-GT7-141: HDR output (GPU.hdr_allowed, the renderer's setting) and the display the
            // game is told of (GPU.hdr_display_peak_nits, which libSceSystemService reads when the
            // game starts: GT7 tone maps its scene to that peak). 1000 unless set, as the library
            // takes it; 0: the display as Windows describes it. The box goes from 0 to 300, the
            // lowest peak offered.
            // A value written by hand may be a decimal or "<peak>,<full frame>,<min>": its peak is
            // shown, and the file keeps it until the box is changed.
            int hdrPeakStored = 1000;
            {
                object stored = GpuSetting(root, "hdr_display_peak_nits");
                string text = stored == null || stored is bool ? null
                    : Convert.ToString(stored, System.Globalization.CultureInfo.InvariantCulture).Split(',')[0];
                double peak;
                if (text != null && double.TryParse(text, System.Globalization.NumberStyles.Float,
                                                    System.Globalization.CultureInfo.InvariantCulture, out peak) &&
                    !double.IsNaN(peak) && !double.IsInfinity(peak))
                {
                    // As the library reads it: 0 asks Windows, under 100 is no peak (1000).
                    hdrPeakStored = peak == 0 ? 0 : peak < 100 ? 1000 : (int)Math.Min(10000, Math.Round(peak));
                }
            }
            if (hdrPeakStored > 0 && hdrPeakStored < 300) hdrPeakStored = 300;
            var hdrPeak = new NumericUpDown { Minimum = 0, Maximum = 10000, DecimalPlaces = 0, Increment = 50, Width = 90,
                                              TextAlign = HorizontalAlignment.Right, Value = hdrPeakStored,
                                              Enabled = hdrOutput.Checked };
            hdr.Controls.Add(new SettingRow("Display peak brightness (nits, 0 = from Windows)", hdrPeak));
            hdr.Controls.Add(Hint("Turn on HDR in Windows first; these settings apply at the next game start. 1000 suits most HDR displays: " +
                                  "set your display's real peak if bright areas lose their detail or look dull. 0 takes the peak Windows reports for the display."));
            // The game's interface on an HDR output (GPU.hdr_paper_white_nits, the renderer's
            // FIX-GT7-143: it replaces the 250 nits GT7 gives its menus and HUD). 250 is the game's
            // own and writes nothing until the box is changed.
            var hdrWhite = new NumericUpDown { Minimum = 50, Maximum = 1000, DecimalPlaces = 0, Increment = 10, Width = 90,
                                               TextAlign = HorizontalAlignment.Right,
                                               Value = Math.Max(50, Math.Min(1000, ReadIntSetting("GPU", "hdr_paper_white_nits", 250))),
                                               Enabled = hdrOutput.Checked };
            hdr.Controls.Add(new SettingRow("Interface brightness (nits)", hdrWhite));
            hdr.Controls.Add(Hint("The white of the game's menus and race HUD on an HDR display. 250 is the game's own; lower it if they glare beside the scenery. Applies at the next game start."));
            hdrWhite.ValueChanged += delegate
            {
                try { WriteSetting("GPU", "hdr_paper_white_nits", (int)hdrWhite.Value); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            hdrOutput.CheckedChanged += delegate { hdrPeak.Enabled = hdrWhite.Enabled = hdrOutput.Checked; };
            int hdrPeakShown = hdrPeakStored;
            hdrPeak.ValueChanged += delegate
            {
                int value = (int)hdrPeak.Value;
                if (value > 0 && value < 300)
                {
                    // One step down from 300 is 0 (Windows' data); anything else under 300, typed
                    // or stepped up from 0, is 300.
                    hdrPeak.Value = hdrPeakShown == 300 && value == 300 - (int)hdrPeak.Increment ? 0 : 300;
                    return;
                }
                if (value == hdrPeakShown) return;
                try
                {
                    WriteSetting("GPU", "hdr_display_peak_nits", value);
                    hdrPeakShown = value;
                }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
        }

        // Video memory (GPU.vram_budget_mb): how much of the graphics card's memory the renderer
        // plans for. Auto (0) uses the driver's budget, as before. A smaller value makes the
        // renderer free cached textures and render targets it hasn't used lately sooner, leaving
        // the rest of the card to other programs (or a card that shares memory).
        void AddVideoMemorySetting(TableLayoutPanel panel)
        {
            var row = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 4, 0, 2), WrapContents = false };
            var label = new Label { Text = "Video memory (VRAM)", AutoSize = false, Width = 196, Height = 20, BackColor = Color.Transparent, Margin = new Padding(0, 6, 8, 0) };
            var vram = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 160, FlatStyle = FlatStyle.Flat };
            int card = InstalledVramGb();
            var sizes = new List<int> { 0 };
            foreach (int gb in new[] { 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 32, 48 })
            {
                if (card == 0 ? gb <= 24 : gb <= card) sizes.Add(gb);
            }
            foreach (int gb in sizes)
            {
                vram.Items.Add(gb == 0 ? (card > 0 ? "Auto (" + card + " GB card)" : "Auto")
                                       : gb + " GB" + (gb == card ? " (all)" : ""));
            }
            int stored = ReadIntSetting("GPU", "vram_budget_mb", 0);
            int index = 0;
            for (int i = 1; i < sizes.Count; ++i)
            {
                if (sizes[i] * 1024 <= stored) index = i; // the largest choice not above the stored value
            }
            vram.SelectedIndex = index;
            vram.SelectedIndexChanged += delegate
            {
                try { WriteSetting("GPU", "vram_budget_mb", sizes[vram.SelectedIndex] * 1024); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            row.Controls.Add(label);
            row.Controls.Add(vram);
            panel.Controls.Add(row);
        }


        // FEAT-RT-032 (RyGT #113): the game's language (General.system_language, the game gets it as
        // RYGT_SYSTEM_LANGUAGE). GT7 follows the console's system language, which the runtime reported
        // as English (US) unless RTY_SYSTEM_LANGUAGE was set by hand (RyGT PR #64). The ids are the
        // PS4's; a language the game doesn't have falls back to its own default.
        static readonly string[] SystemLanguages =
        {
            "Japanese", "English (US)", "French", "Spanish (Spain)", "German", "Italian", "Dutch",
            "Portuguese (Portugal)", "Russian", "Korean", "Chinese (Traditional)", "Chinese (Simplified)",
            "Finnish", "Swedish", "Danish", "Norwegian", "Polish", "Portuguese (Brazil)", "English (UK)",
            "Turkish", "Spanish (Latin America)", "Arabic", "French (Canada)", "Czech", "Hungarian",
            "Greek", "Romanian", "Thai", "Vietnamese", "Indonesian", "Ukrainian",
        };

        void AddLanguageSetting(TableLayoutPanel panel)
        {
            var row = new FlowLayoutPanel { AutoSize = true, BackColor = Color.Transparent, Margin = new Padding(0, 4, 0, 2), WrapContents = false };
            var label = new Label { Text = "Game language", AutoSize = false, Width = 196, Height = 20, BackColor = Color.Transparent, Margin = new Padding(0, 6, 8, 0) };
            var language = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 210, FlatStyle = FlatStyle.Flat };
            language.Items.AddRange(SystemLanguages);
            int stored;
            language.SelectedIndex = int.TryParse(ReadStringSetting("General", "system_language", "1"), out stored) &&
                                     stored >= 0 && stored < SystemLanguages.Length ? stored : 1;
            language.SelectedIndexChanged += delegate
            {
                try { WriteSetting("General", "system_language", language.SelectedIndex.ToString()); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            row.Controls.Add(label);
            row.Controls.Add(language);
            panel.Controls.Add(row);
        }


        /// A GPU section setting from the game's settings file, or null.
        static object GpuSetting(string root, string key)
        {
            object value;
            return ReadGpuSettings(root, GameInfo.GT7).TryGetValue(key, out value) ? value : null;
        }

        /// A setting from a section of the game's settings file, or null.
        static object GameSetting(string root, string section, string key)
        {
            try
            {
                string path = GameInfo.GT7.ConfigPath(root);
                var config = new System.Web.Script.Serialization.JavaScriptSerializer()
                    .DeserializeObject(File.ReadAllText(path)) as Dictionary<string, object>;
                object found, value;
                var part = config != null && config.TryGetValue(section, out found) ? found as Dictionary<string, object> : null;
                if (part != null && part.TryGetValue(key, out value)) return value;
            }
            catch { }
            return null;
        }


        /// The shader cache limit in MB for RYGT_DRIVER_CACHE_MAX_MB: -1 unlimited, 0 off, 2 GB unless set.
        static long DriverCacheMaxMb(string root)
        {
            if (GpuSetting(root, "driver_cache_unlimited") is bool && (bool)GpuSetting(root, "driver_cache_unlimited")) return -1;
            object gb = GpuSetting(root, "driver_cache_gb");
            int size = gb is int ? Math.Max(0, Math.Min(100, (int)gb)) : 2;
            return size * 1024L;
        }


        /// The race frame rates offered (GPU.race_fps_lock). Keep in step with recomplauncher.json and
        /// core/libs/prx/libc/src/LaunchDefaults.cpp.
        internal static readonly int[] RaceFrameRates = { 30, 60, 90, 120, 144, 240 };

        /// A saved race frame rate, 30 unless it is one of those offered.
        internal static int OfferedRaceFrameRate(object saved)
        {
            return saved is int && Array.IndexOf(RaceFrameRates, (int)saved) >= 0 ? (int)saved : 30;
        }

        /// What the renderer gets for a race frame rate. Up to 60 the game's own race is locked to it. Above,
        /// the race shows up to that many pictures a second (FEAT-GT7-317; 60 is the game's own), and the lock
        /// is for what stays at 60 then.
        internal static void SetRaceFrameRate(System.Collections.Specialized.StringDictionary environment, int rate)
        {
            environment["SHADGT_FPS_LOCK"] = Math.Min(rate, 60).ToString();
            environment["SHADGT_RACE_RATE"] = Math.Max(rate, 60).ToString();
        }


        /// GPU.dlssg_frames from the game's settings: DLSS generated frames a game frame (1-5).
        static int DlssgFrames(string root)
        {
            try
            {
                string path = GameInfo.GT7.ConfigPath(root);
                var config = new System.Web.Script.Serialization.JavaScriptSerializer()
                    .DeserializeObject(File.ReadAllText(path)) as Dictionary<string, object>;
                object found, value;
                var gpu = config != null && config.TryGetValue("GPU", out found) ? found as Dictionary<string, object> : null;
                if (gpu != null && gpu.TryGetValue("dlssg_frames", out value) && value is int)
                    return Math.Max(1, Math.Min(5, (int)value));
            }
            catch { }
            return 1;
        }


        /// A DLL's file version ("310.9.16"), or "?" when it has none.
        static string FileVersion(string path)
        {
            try
            {
                var info = FileVersionInfo.GetVersionInfo(path);
                return info.FileMajorPart + "." + info.FileMinorPart + "." + info.FileBuildPart;
            }
            catch (Exception) { return "?"; }
        }


        // FEAT-GT7-312: import a snapshot into a separate RyGT installation.
        internal static partial class SaveImport173
        {
            static string Record(string root)
            {
                return Path.Combine(GameInfo.GT7.OwnFolder(root, "convert"), "offline-patch.txt");
            }

            internal static void Guard(string root, bool newer, Action<string> warn = null)
            {
                if (!newer)
                {
                    // A setup stamp can outlive a restored save. Probe both locations
                    // read-only, including installs reached through a junction.
                    foreach (string parent in new[] { Slot(root), root })
                    {
                        string folder = Path.Combine(parent, "_sd", "gt7offline");
                        if (Gt7SaveLayout.Confirmed173(Path.Combine(folder, "gt7save.bin")))
                            throw new InvalidDataException("GT7 1.73 save detected. Use GT7 saves > Roll back save before opening 1.71.");
                    }
                    return;
                }

                string stamp = File.Exists(Record(root)) ? File.ReadAllText(Record(root)).Trim() : "";
                bool owned = stamp == Gt7Update173.Stamp + "-names171" ||
                    stamp.StartsWith(Gt7Update173.Stamp + "-names171|", StringComparison.Ordinal) ||
                    stamp == "setup-incomplete-173";
                if (Directory.Exists(Path.Combine(root, "_sd")) || Directory.Exists(Path.Combine(root, "download0")))
                    throw new InvalidDataException("Legacy saves found. Set up 1.73 in a fresh RyGT folder and import a copy.");

                // The setup stamp can disappear or outlive a restored save. Never trust it alone.
                string offline = Offline(Slot(root));
                if (!Directory.Exists(offline)) return;
                foreach (string file in new[] { "gt7s173.bin", "milest_173.bin", "gt7s173.tmp", "milest_173.tmp" })
                    if (File.Exists(Path.Combine(offline, file)))
                        throw new InvalidDataException("Use the latest launcher to migrate this older 1.73 save.");
                string progress = Path.Combine(offline, "gt7save.bin");
                if (File.Exists(progress))
                {
                    bool? newerSave = Gt7SaveLayout.ProbeForPlay(progress);
                    if (newerSave == false)
                        throw new InvalidDataException("GT7 1.71 save detected. Use GT7 saves to convert it before starting 1.73.");
                    if (!newerSave.HasValue && warn != null)
                        warn("Unknown gt7save.bin layout. The launcher left the save unchanged. " +
                            "The game may overwrite it. Back up your save before playing.\n\n" + progress);
                    return;
                }
                if (!owned && Directory.EnumerateFileSystemEntries(offline).Any())
                    throw new InvalidDataException("Existing GT7 save found. Use a fresh RyGT folder for 1.73 and import the save there.");
            }

            // FEAT-GT7-312: managed saves may live under a junction or Wine mount. Stop before
            // the shared parent, but still check the entire tree being changed.
            // External imports and relocation retain the full ancestor check.
            static void CheckPath(string path, string stopBefore = null)
            {
                for (var entry = new DirectoryInfo(path); entry != null; entry = entry.Parent)
                {
                    if (String.Equals(entry.FullName, stopBefore, StringComparison.OrdinalIgnoreCase)) break;
                    if ((entry.Attributes & FileAttributes.ReparsePoint) != 0)
                        throw new InvalidDataException("Select local folders without links or junctions.");
                }
            }

            static void CheckEmpty(string path)
            {
                CheckPath(path);
                if (Directory.EnumerateFiles(path).Any())
                    throw new InvalidDataException("Existing save data. Use a fresh RyGT 1.73 folder.");
                foreach (string child in Directory.EnumerateDirectories(path)) CheckEmpty(child);
            }

            static void CheckDestination(string root, string target)
            {
                if (!Gt7Update173.UsesStandardNames(Record(root)))
                    throw new InvalidDataException("Run Set up for GT7 1.73 first.");
                if (IsGameRunning()) throw new InvalidDataException("Close GT7 before importing.");
                Guard(root, true);
                if (Slot(root) != target) throw new InvalidDataException("The active save folder changed. Select it again.");
                SafeCreate(target);
                CheckEmpty(target);
            }

            static Dictionary<string, long> Inventory(string source)
            {
                CheckPath(source, Path.GetDirectoryName(source));
                var pending = new Stack<string>();
                var files = new Dictionary<string, long>(StringComparer.OrdinalIgnoreCase);
                pending.Push("");
                while (pending.Count > 0)
                {
                    string relative = pending.Pop();
                    foreach (var entry in new DirectoryInfo(Path.Combine(source, relative)).EnumerateFileSystemInfos())
                    {
                        if ((entry.Attributes & FileAttributes.ReparsePoint) != 0 ||
                            entry.Name.EndsWith(".tmp", StringComparison.OrdinalIgnoreCase) ||
                            entry.Name.EndsWith(".partial", StringComparison.OrdinalIgnoreCase))
                            throw new InvalidDataException("Remove links or finish pending writes before importing.");
                        string name = Path.Combine(relative, entry.Name);
                        if (entry is DirectoryInfo)
                        {
                            pending.Push(name);
                            files.Add(name, -1);
                        }
                        else files.Add(name, ((FileInfo)entry).Length);
                    }
                }
                return files;
            }

            static void CopyVerified(string source, string stage, Dictionary<string, long> files)
            {
                foreach (var entry in files)
                {
                    string dest = Path.Combine(stage, entry.Key);
                    if (entry.Value < 0) Directory.CreateDirectory(dest);
                    else
                    {
                        Directory.CreateDirectory(Path.GetDirectoryName(dest));
                        string file = Path.Combine(source, entry.Key);
                        using (var input = File.OpenRead(file))
                        using (var output = new FileStream(dest, FileMode.CreateNew, FileAccess.Write))
                            input.CopyTo(output);
                        File.SetLastWriteTimeUtc(dest, File.GetLastWriteTimeUtc(file));
                    }
                }
                var current = Inventory(source);
                if (files.Count != current.Count || files.Any(pair => !current.ContainsKey(pair.Key) || current[pair.Key] != pair.Value))
                    throw new IOException("The source folder changed during import.");
                foreach (var pair in files.Where(p => p.Value >= 0))
                    if (Gt7Update173.FileHash(Path.Combine(source, pair.Key)) != Gt7Update173.FileHash(Path.Combine(stage, pair.Key)))
                        throw new IOException("The save copy failed verification.");
            }

            internal static bool NeedsTemplate(string from)
            {
                string folder = Path.Combine(Slot(from), "_sd", "gt7offline");
                CheckPath(folder);
                string file = Path.Combine(folder, "gt7save.bin");
                if (!File.Exists(file)) file = Path.Combine(folder, "gt7s173.bin");
                return !Gt7SaveLayout.Is173(file);
            }

            internal static int Import(string from, string root, string template = null)
            {
                string source = Slot(from), target = Slot(root);
                string parent = Path.GetDirectoryName(target);
                string suffix = Path.DirectorySeparatorChar.ToString();
                if ((source + suffix).StartsWith(target + suffix, StringComparison.OrdinalIgnoreCase) ||
                    (parent + suffix).StartsWith(source + suffix, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidDataException("Select two separate RyGT installations.");
                CheckDestination(root, target);
                if (!Directory.Exists(source)) throw new InvalidDataException("Select the RyGT folder containing user/savedata/CUSA24769.");
                CheckPath(source);
                var files = Inventory(source);
                string sub = Path.Combine("_sd", "gt7offline");
                Func<string, string> key = name => Path.Combine(sub, name);
                bool legacy = files.ContainsKey(key("gt7s173.bin"));
                if ((legacy && (files.ContainsKey(key("gt7save.bin")) || files.ContainsKey(key("milestones.bin")))) ||
                    (!legacy && files.ContainsKey(key("milest_173.bin"))))
                    throw new InvalidDataException("The source mixes 1.71 and older 1.73 saves. Select a single version.");
                long size;
                if (!files.TryGetValue(key(legacy ? "gt7s173.bin" : "gt7save.bin"), out size) || size <= 0)
                    throw new InvalidDataException("Missing or empty GT7 progress file.");
                SaveKind kind = Inspect(source);
                if (kind == SaveKind.Old171)
                {
                    if (String.IsNullOrEmpty(template)) throw new InvalidDataException("Choose a fresh 1.73 save.");
                    CheckPath(Path.GetDirectoryName(Path.GetFullPath(template)));
                    if (!Gt7SaveLayout.Is173(template)) throw new InvalidDataException("Choose a valid 1.73 template.");
                }
                string id = Guid.NewGuid().ToString("N");
                string stage = Path.Combine(parent, "import-" + id), empty = Path.Combine(parent, "empty-" + id);
                Directory.CreateDirectory(stage);
                try
                {
                    CopyVerified(source, stage, files);
                    // Source stays untouched. Also make a local rollback point before conversion.
                    if (kind == SaveKind.Old171 || kind == SaveKind.Legacy173)
                        CopyBackup(stage, target, kind);
                    if (legacy)
                    {
                        string offline = Path.Combine(stage, sub);
                        File.Move(Path.Combine(offline, "gt7s173.bin"), Path.Combine(offline, "gt7save.bin"));
                        if (File.Exists(Path.Combine(offline, "milest_173.bin")))
                            File.Move(Path.Combine(offline, "milest_173.bin"), Path.Combine(offline, "milestones.bin"));
                    }
                    string progress = Path.Combine(stage, sub, "gt7save.bin");
                    var original = Gt7SaveLayout.Read(progress);
                    if (Gt7SaveLayout.NeedsTemplate(original))
                    {
                        if (String.IsNullOrEmpty(template))
                            throw new InvalidDataException("Select a separate 1.73 gt7save.bin to supply the new records.");
                        var result = Gt7SaveLayout.Upgrade(original, Gt7SaveLayout.Read(template));
                        File.WriteAllBytes(progress, result);
                        if (!Gt7SaveLayout.Read(progress).SequenceEqual(result))
                            throw new IOException("Converted save verification failed.");
                    }
                    if (Inspect(stage) != SaveKind.Current173)
                        throw new InvalidDataException("Could not verify the imported 1.73 save.");
                    CheckDestination(root, target);
                    Directory.Move(target, empty);
                    try
                    {
                        CheckEmpty(empty);
                        Directory.Move(stage, target);
                    }
                    catch
                    {
                        if (!Directory.Exists(target)) Directory.Move(empty, target);
                        throw;
                    }
                    try { RemoveEmpty(empty); }
                    catch (IOException) { }
                    catch (UnauthorizedAccessException) { }
                    return files.Count(pair => pair.Value >= 0);
                }
                finally { if (Directory.Exists(stage)) Directory.Delete(stage, true); }
            }

            static void RemoveEmpty(string dir)
            {
                CheckPath(dir);
                foreach (var child in Directory.GetDirectories(dir)) RemoveEmpty(child);
                Directory.Delete(dir, false);
            }
        }

        Button importGt7Save;
        async System.Threading.Tasks.Task ImportGt7Save()
        {
            if (busy || IsGameRunning()) return;
            try
            {
                using (var picker = new FolderBrowserDialog {
                    Description = "Select the source RyGT folder for a 1.71 or earlier 1.73 save. Close GT7 first.",
                    ShowNewFolderButton = false })
                {
                    if (picker.ShowDialog(this) != DialogResult.OK) return;
                    string template = null;
                    if (SaveImport173.NeedsTemplate(picker.SelectedPath))
                    {
                        using (var file = new OpenFileDialog {
                            Title = "Choose your own fresh 1.73 gt7save.bin from another installation",
                            Filter = "GT7 save|gt7save.bin;gt7s173.bin", CheckFileExists = true })
                        {
                            if (file.ShowDialog(this) != DialogResult.OK) return;
                            template = file.FileName;
                        }
                    }
                    string selected = picker.SelectedPath, dest = root;
                    string media;
                    busy = true;
                    try
                    {
                        RefreshState();
                        media = await System.Threading.Tasks.Task.Run(() => SaveImport173.Media(SaveImport173.Slot(selected), selected));
                    }
                    finally { busy = false; RefreshState(); }
                    string detail = template == null ? "Copy the existing 1.73 save using standard filenames." :
                        "Use the record IDs and four new records from:\n" + template +
                        "\nExisting record contents stay unchanged. The game may need to upgrade them.";
                    if (MessageBox.Show(this, "Copy user/savedata/CUSA24769 from\n" + picker.SelectedPath +
                        "\ninto this 1.73 installation?\n\n" + detail + "\n\n" + media +
                        "\n\nExperimental. Keep both originals and test Offline first.",
                        "Import GT7 save", MessageBoxButtons.YesNo, MessageBoxIcon.Question,
                        MessageBoxDefaultButton.Button2) != DialogResult.Yes) return;
                    if (busy || IsGameRunning()) throw new IOException("Close GT7 first.");
                    int count;
                    busy = true;
                    try
                    {
                        RefreshState();
                        SetStatus("Copying and verifying the GT7 save folder...");
                        count = await System.Threading.Tasks.Task.Run(() => SaveImport173.Import(selected, dest, template));
                    }
                    finally { busy = false; RefreshState(); }
                    MessageBox.Show(this, count + " file(s) copied and verified. Start Offline and check the garage and credits. " +
                        "Reopen the game to check progress before relying on the copy.", "Import GT7 save");
                }
            }
            catch (Exception e) { MessageBox.Show(this, e.Message, "Save import stopped", MessageBoxButtons.OK, MessageBoxIcon.Warning); }
        }

        void RefreshStateGt7()
        {
            bool ready = File.Exists(Exe) && (RuntimeReadsGameFolders() ? GameFile("contents\\gt.idx") != null
                                                         : File.Exists(Path.Combine(App0Layout.Top(root, info.TitleId), "contents", "gt.idx")));
            bool running = IsGameRunning();
            play.Enabled = ready && !busy && !running;
            if (setup != null) setup.Enabled = !busy && !running;
            if (importGt7Save != null)
            {
                importGt7Save.Visible = RootReady(GameKind.GT7);
                importGt7Save.Enabled = !busy && !running;
            }
            if (addDlss != null) addDlss.Enabled = !busy && !running;
            if (downloadDlss != null) downloadDlss.Enabled = !busy && !running;
            if (!busy) status.Text = ready ? "Ready. Press Play." : "Not set up yet: open the settings (the gear), pick your game's folders and press Set up.";
            if (running) status.Text = "GT7 is running. Close the game before running Set up.";
        }


        static bool IsGameRunning()
        {
            var games = GameInfo.GT7.Running(); // FEAT-RT-082: either name
            bool running = games.Length > 0;
            foreach (var game in games) game.Dispose();
            return running;
        }


        /// Set up couldn't use a game or system module file: the dump needs doing again.
        void ShowRedumpHint(DumpFileException problem)
        {
            if (problem is NotDecryptedException) { ShowNotDecrypted((NotDecryptedException)problem); return; } // FIX-RT-029
            MessageBox.Show(this,
                "Set up couldn't use this file:\n" + problem.File + "\n\n" + problem.Message + "\n\n" +
                "Your game dump or system modules (sys_modules) look incomplete or damaged. " +
                "Dump the game and/or the system modules from your PS4 again, then run Set up again.",
                "Set up: redump needed", MessageBoxButtons.OK, MessageBoxIcon.Information);
        }


        void RunSetupGt7()
        {
            if (IsGameRunning())
                throw new Exception("Close GT7 before running Set up.");
            MigrateGt7Serial(); // GAME-004
            string baseDir = settings.Game, updateDir = settings.Update;
            var layout = new GameLayout(baseDir, updateDir, root);
            settings.Save();
            Log("Gran Turismo 7 (" + layout.Edition + "), update " + (layout.Update ?? "unknown") + " (APP_VER " + layout.Version + ")");
            // FEAT-GT7-275, FIX-GT7-276: select the eboot profile by update. Online play is a launch setting.
            bool update173 = Gt7Update173.Candidate(layout.Update);
            if (!update173) SaveImport173.Guard(root, false);
            if (update173)
                MozaModule.Check(root);
            else if (layout.Update == null)
                Log("Warning: unknown GT7 version. Only the standard 1.71 conversion can run without version metadata.");
            else if (layout.Update != GameLayout.RequiredUpdate && layout.Update != "1.71")
                throw new InvalidDataException("Unsupported GT7 update " + layout.Update + ". Select 1.71 or a verified 1.73 dump.");
            foreach (string name in new[] { "libSceVideoOut.prx", "libSceMbus.prx", "libSceTextToSpeech.prx" })
                if (!File.Exists(Path.Combine(root, "libs", name)))
                    throw new Exception("The RyGT runtime is incomplete: libs\\" + name + " is missing. Extract the full release archive first.");

            string fontDir, font2Dir;
            FindFonts(settings.Fonts, out fontDir, out font2Dir);
            var firmware = new Dictionary<string, string>();
            foreach (var name in FirmwareModulesGt7)
            {
                var found = FindModule(settings.Modules, name);
                if (found == null) throw new DumpFileException(name + ".sprx", "System module " + name + " was not found under " + settings.Modules + ".");
                firmware[name] = found;
            }
            foreach (var name in OptionalFirmwareModules)
            {
                var found = FindModule(settings.Modules, name);
                if (found != null) firmware[name] = found;
                else Log("Note: " + name + " is not in the system modules folder; some related game features may be unavailable.");
            }

            // The bundled community Offline mode patch (only that group of the file is used).
            string offlinePath = OfflinePatchPath;
            OfflinePatch offline = null;
            OfflinePatch profile173 = null;
            string sourceHash = null, conversionHash = null;
            if (update173)
                profile173 = OfflinePatch.Load173(Path.Combine(root, "patches"));
            else if (File.Exists(offlinePath))
            {
                offline = OfflinePatch.Load(offlinePath);
                Log("Found the " + OfflinePatch.GroupName + " patch " + offline.Version + " (" + offline.Writes.Count + " lines) in patches\\" + GameLayout.TitleId + ".xml.");
            }

            // 1. The executable and modules to convert, unwrapped to plain ELF.
            SetStatus("Preparing the game files...");
            string work = info.OwnFolder(root, "convert"); // FEAT-GTS-291: convert\CUSA24769
            string workModules = Path.Combine(work, "sce_module");
            if (Directory.Exists(workModules)) Directory.Delete(workModules, true);
            Directory.CreateDirectory(workModules);
            if (update173)
            {
                byte[] prepared = Gt7Update173.Load(layout.Get("eboot.bin"), profile173, out sourceHash, Log, Path.Combine(root, "patches"));
                conversionHash = GameLayout.Sha256(prepared);
                File.WriteAllBytes(Path.Combine(work, "eboot.elf"), prepared);
            }
            else Unwrap(layout.Get("eboot.bin"), Path.Combine(work, "eboot.elf"), offline);
            foreach (var name in new[] { "libc.prx", "libSceFios2.prx" })
            {
                string source = layout.Get("sce_module\\" + name);
                if (source == null) throw new DumpFileException("sce_module\\" + name, "The game's sce_module\\" + name + " is missing.");
                Unwrap(source, Path.Combine(workModules, name), null, update173);
            }
            foreach (var name in new[] { "libSceSecure.prx", "logiWheel.prx" })
            {
                string source = layout.Get(name);
                if (source != null) Unwrap(source, Path.Combine(workModules, name), null, update173);
            }
            foreach (var pair in firmware) Unwrap(pair.Value, Path.Combine(workModules, pair.Key + ".prx"), null, update173);

            // 2. Convert.
            SetStatus("Converting the game for Windows (this takes a while)...");
            string converter = Path.Combine(root, "converter", "ryty.exe");
            if (!File.Exists(converter)) throw new Exception("converter\\ryty.exe is missing from the RyGT folder.");
            string convertedRoot = Path.Combine(work, "runtime-" + Guid.NewGuid().ToString("N"));
            string convertedExe = Path.Combine(convertedRoot, "GT7.exe");
            // FEAT-GTS-291: the converted modules go in app0\CUSA24769 (App0Layout), and GT7.exe loads them from there.
            bool perGame = App0Layout.Supported(root);
            string app0Option;
            string app0Target = App0Layout.SetupFolder(root, info.TitleId, perGame, out app0Option);
            string convertedModules = Path.Combine(perGame ? App0Layout.Folder(convertedRoot, info.TitleId) : Path.Combine(convertedRoot, "app0"), "sce_module");
            if (!perGame) Log("Note: this folder's converter or runtime libraries predate app0\\" + info.TitleId + "; the converted modules go in app0 as before.");
            Directory.CreateDirectory(convertedModules);
            int code = Run(converter, "--windows --ps4 --skip-syscall-check --registry" + app0Option + " --report \"" +
                Path.Combine(work, "port-report.json") + "\" \"" + Path.Combine(work, "eboot.elf") + "\" \"" + convertedExe + "\"", work);
            if (code != 0) // FIX-RT-029: an input the converter couldn't read as an ELF is not a decrypted dump
            {
                var notDecrypted = NotDecryptedException.FromConverterLog(Path.Combine(work, "convert.log"), layout.Get("eboot.bin"));
                if (notDecrypted != null) throw notDecrypted;
            }
            if (code != 0 || !File.Exists(convertedExe)) throw new Exception("The converter failed (exit code " + code + "); the previous game executable was preserved. See convert\\" + info.TitleId + "\\convert.log.");
            if (offline != null)
            {
                int removed = offline.Apply(convertedExe, File.ReadAllBytes(Path.Combine(work, "eboot.elf")));
                // The patch writes its dealership catalog to /data/gt7offline (data\CUSA24769\gt7offline, FEAT-GTS-291).
                Directory.CreateDirectory(Path.Combine(info.OwnFolder(root, "data"), "gt7offline"));
                Log("Applied the " + OfflinePatch.GroupName + " patch to " + info.ExeName + (removed > 0 ? " (" + removed + " overlapping relocations disabled)." : "."));
            }
            if (update173)
            {
                Gt7Update173.VerifyOutput(File.ReadAllBytes(convertedExe), File.ReadAllBytes(Path.Combine(work, "eboot.elf")), profile173, conversionHash);
                Directory.CreateDirectory(Path.Combine(info.OwnFolder(root, "data"), "gt7offline"));
                Log("Verified the GT7 1.73 Offline mode patch on the converted executable.");
            }
            GameExe.PrepareGt7(convertedExe, layout.Get("sce_sys\\icon0.png"));
            Log("Prepared " + info.ExeName + " with the game's icon.");
            string stamp173 = null;
            if (update173)
            {
                if (sourceHash != Gt7Update173.FileHash(layout.Get("eboot.bin")) ||
                    profile173.Identity() != OfflinePatch.Load173(Path.Combine(root, "patches")).Identity())
                    throw new InvalidDataException("GT7 1.73 input or profile changed during Set up. Try again.");
                stamp173 = Gt7Update173.State(sourceHash, profile173, convertedExe);
                PrepareSave173(root, false);
                SaveImport173.Guard(root, true, WarnUnknown173);
            }

            // 3. app0: only the converted modules. The game reads its own files from the update, then the
            //    base game folder (FEAT-GTS-251; see core/libs/prx/libc/include/AppOverlay.hpp).
            SetStatus("Linking the game files...");
            // The new GT7.exe loads app0\CUSA24769\sce_module: the folder's older app0 moves there first.
            if (update173 || Installed173()) File.WriteAllText(OfflineStampPath, update173 ? "setup-incomplete-173" : "setup-incomplete");
            if (perGame) foreach (string note in App0Layout.Migrate(root, info, true)) Log(note);
            if (RuntimeReadsGameFolders()) UseGt7GameFolders(layout, convertedModules, app0Target);
            else
            {
                Log("These runtime libraries need the game's files linked into app0.");
                LinkGameFiles(layout, convertedModules, app0Target);
            }
            File.Copy(convertedExe, Exe, true);
            string registry = Path.ChangeExtension(convertedExe, ".registry.json");
            if (File.Exists(registry)) File.Copy(registry, Path.ChangeExtension(Exe, ".registry.json"), true);
            // The converter's own GT7.exe (and those of earlier Set ups) stay as GT7.exe.converted: started
            // from convert\runtime-*, GT7 found none of the launcher's settings next to it.
            foreach (string runtimeDir in Directory.GetDirectories(work, "runtime-*"))
            {
                string leftover = Path.Combine(runtimeDir, "GT7.exe");
                if (!File.Exists(leftover)) continue;
                string kept = leftover + ".converted";
                if (File.Exists(kept)) File.Delete(kept);
                File.Move(leftover, kept);
            }

            // 4. Fonts.
            SetStatus("Copying the fonts...");
            CopyDirectory(fontDir, Path.Combine(root, "sys", "common", "font"));
            CopyDirectory(font2Dir, Path.Combine(root, "sys", "common", "font2"));

            // GT7's runtime settings and directories; no GT Sport scripts or shader packs.
            ConfigureGT7();
            UsePortableShaderCache();
            // Which Offline mode patch file GT7.exe was built with, so that Play notices a file added,
            // changed or removed later (adding it alone changes nothing until GT7.exe is rebuilt).
            // Record the group used for conversion, even if the XML changes during Set up.
            File.WriteAllText(OfflineStampPath, stamp173 ?? (offline == null ? "none" : "GT7-01.71|" + offline.Identity()));

            Log("Set up finished.");
        }


        bool Installed173()
        {
            if (!File.Exists(OfflineStampPath)) return false;
            string stamp = File.ReadAllText(OfflineStampPath).Trim();
            return stamp == Gt7Update173.Stamp || stamp.StartsWith(Gt7Update173.Stamp + "-names171", StringComparison.Ordinal);
        }

        string OfflinePatchPath { get { return Path.Combine(root, "patches", GameLayout.TitleId + ".xml"); } }

        string OfflineStampPath { get { return Path.Combine(GameInfo.GT7.OwnFolder(root, "convert"), "offline-patch.txt"); } }


        // Set up must run again when the Offline mode patch file differs from the one GT7.exe was built
        // with. A folder set up before this check has no record: it was built without the file unless
        // the dealership catalog folder exists.
        bool OfflinePatchChanged()
        {
            bool newer = Gt7Update173.Selected(settings.Game, settings.Update);
            if (!newer) SaveImport173.Guard(root, false);
            if (newer)
            {
                SetStatus("Checking GT7 1.73 files...");
                bool stale = !File.Exists(OfflineStampPath) ||
                    !Gt7Update173.Current(File.ReadAllText(OfflineStampPath).Trim(), settings.Game,
                        settings.Update, Path.Combine(root, "patches"), Exe);
                if (!stale)
                {
                    PrepareSave173(root, false);
                    SaveImport173.Guard(root, true, WarnUnknown173);
                }
                return stale;
            }
            if (File.Exists(OfflineStampPath))
                return !OfflinePatch.Current171(File.ReadAllText(OfflineStampPath).Trim(), OfflinePatchPath);
            bool applied = Directory.Exists(Path.Combine(GameInfo.GT7.OwnFolder(root, "data"), "gt7offline"));
            return File.Exists(OfflinePatchPath) != applied;
        }


        // FIX-RT-024: why a game file could not be linked. Hard links and symbolic links need NTFS (or
        // ReFS) on both sides; on an exFAT or FAT32 drive, often a removable one, both fail even with
        // RyGT on the game's drive and Developer Mode on, which the old message alone suggested
        // (rygt7 issue 36).
        static string LinkFailure(string source, string link, int error)
        {
            string text = "Could not link " + source + " (Windows error " + error + "). ";
            foreach (string path in new[] { source, link })
            {
                try
                {
                    var drive = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(path)));
                    string format = drive.DriveFormat;
                    if (!format.Equals("NTFS", StringComparison.OrdinalIgnoreCase) &&
                        !format.Equals("ReFS", StringComparison.OrdinalIgnoreCase))
                        return text + drive.Name + " is formatted " + format + ", and Windows can only link files on NTFS. " +
                               "Put the game files and RyGT on an NTFS drive (or convert this one to NTFS).";
                }
                catch { }
            }
            return text + "Keep RyGT on the game's drive or enable Windows Developer Mode.";
        }

        // With a runtime that can't read the game folders (see RuntimeReadsGameFolders), app0 is linked
        // as before.
        void LinkGameFiles(GameLayout layout, string convertedModules, string app0)
        {
            string stage = Path.Combine(root, "app0.setup-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(stage);
            var unixLinks = new Dictionary<string, string>();
            int linked = 0;
            foreach (var pair in layout.Files)
            {
                if ((Gt7Update173.Candidate(layout.Update) && pair.Key.Equals(MozaModule.Name, StringComparison.OrdinalIgnoreCase)) ||
                    pair.Key.Equals("eboot.bin", StringComparison.OrdinalIgnoreCase) ||
                    pair.Key.StartsWith("sce_module\\", StringComparison.OrdinalIgnoreCase)) continue;
                string target = Path.Combine(stage, pair.Key);
                Directory.CreateDirectory(Path.GetDirectoryName(target));
                if (Wine.Detected) unixLinks[target] = pair.Value;
                else if (!Native.CreateHardLink(target, pair.Value, IntPtr.Zero) &&
                         !Native.CreateSymbolicLink(target, pair.Value, 2))
                    throw new Exception(LinkFailure(pair.Value, target, Marshal.GetLastWin32Error()));
                linked++;
            }
            if (Wine.Detected) Wine.Link(unixLinks);
            foreach (var pair in layout.Files)
            {
                if ((Gt7Update173.Candidate(layout.Update) && pair.Key.Equals(MozaModule.Name, StringComparison.OrdinalIgnoreCase)) ||
                    pair.Key.Equals("eboot.bin", StringComparison.OrdinalIgnoreCase) ||
                    pair.Key.StartsWith("sce_module\\", StringComparison.OrdinalIgnoreCase)) continue;
                string problem = ReadProblem(Path.Combine(stage, pair.Key), new FileInfo(pair.Value).Length);
                if (problem != null) throw new Exception("Linked " + pair.Key + " " + problem + ".");
            }
            // The converter writes its modules under app0. Copy those small converted files,
            // never the source PRX files, into the new data tree before swapping directories.
            CopyDirectory(convertedModules, Path.Combine(stage, "sce_module"));
            if (Gt7Update173.Candidate(layout.Update)) MozaModule.Stage(root, stage);
            string previous = PreviousApp0(app0);
            if (Directory.Exists(app0)) Directory.Move(app0, previous);
            Directory.CreateDirectory(Path.GetDirectoryName(app0));
            try { Directory.Move(stage, app0); }
            catch { if (Directory.Exists(previous)) Directory.Move(previous, app0); throw; }
            Log("Linked " + linked + " game files. Update files override matching base files; other base files are preserved.");
        }


        /// FEAT-GT7-334: the Game page's Power Pack switch: the renderer's FEAT-GT7-462, off unless switched on. It is
        /// the Advanced page's entry (one value, shown in both places), so it is not one of SwitchWalker.LauncherManaged.
        internal const string PowerPackName = "SHADGT_GT7_POWER_PACK";

        /// As the game gets it: the last entry that is on counts, and the renderer takes a value that starts with 1.
        internal static bool PowerPackOn(IEnumerable<EnvVar> env, string name)
        {
            var entry = env.LastOrDefault(e => e.Enabled && e.Name == name);
            return entry != null && entry.Value.StartsWith("1", StringComparison.Ordinal);
        }

        void AddPowerPack(TableLayoutPanel page)
        {
            var section = Section(page, "Power Pack");
            var row = Gt7Switch("Game", PowerPackName, "Open the Power Pack (if you own it)", PowerPackOn, null);
            row.Enabled = RootReady(GameKind.GT7);
            section.Controls.Add(row);
            section.Controls.Add(Hint("Shows the Power Pack's ship on the world map from the start; without this GT7 waits for Menu Book 9. " +
                                      "The game can't ask the PlayStation Store here whether you own the pack, so switch this on only if you do. " +
                                      "Game updates 1.71 and 1.73. Applies at the next game start."));
        }


        /// Whether the installed renderer (libs\libSceVideoOut.prx) names this switch, so reads it (FEAT-GT7-181):
        /// an option for a switch an older renderer does not have would do nothing.
        bool RendererReads(string name)
        {
            try { return NamesSwitch(File.ReadAllBytes(Path.Combine(root, SwitchWalker.RendererFile)), name); }
            catch { return false; }
        }


        /// Whether these bytes hold the switch's name as a whole NUL-terminated string: not the start of a longer
        /// name, nor the end of one (as SwitchWalker reads names).
        internal static bool NamesSwitch(byte[] data, string name)
        {
            byte[] text = Encoding.ASCII.GetBytes(name);
            for (int i = 0; i + text.Length < data.Length; i++)
            {
                if (data[i] != text[0]) continue;
                int j = 1;
                while (j < text.Length && data[i + j] == text[j]) j++;
                if (j != text.Length || data[i + j] != 0) continue;
                byte before = i > 0 ? data[i - 1] : (byte)0;
                bool nameByte = before == '_' || (before >= '0' && before <= '9') || (before >= 'A' && before <= 'Z') ||
                                (before >= 'a' && before <= 'z');
                if (!nameByte) return true;
            }
            return false;
        }


        /// FEAT-GT7-181: the renderer's variables for a GPU.dlss_texture_detail value. Full (and anything unknown,
        /// as the page shows it) sets nothing: they are the renderer's defaults, and a script's own values stay.
        internal static void DlssDetailVariables(string setting, out string bias, out string extra)
        {
            bias = setting == "off" ? "0" : setting == "reduced" ? "1" : null;
            extra = setting == "reduced" ? "0" : null;
        }


        /// Whether the installed runtime reads /app0 from the game folders itself (FEAT-GTS-251): its
        /// libc exports ListLayeredDirectory. Release packages can pair a new launcher with older
        /// runtime libraries, which only find the game's files when they are linked into app0.
        bool RuntimeReadsGameFolders()
        {
            try
            {
                byte[] data = File.ReadAllBytes(Path.Combine(root, "libs", "libc.prx"));
                byte[] name = Encoding.ASCII.GetBytes("ListLayeredDirectory_nid_no_patch");
                for (int i = 0; i + name.Length <= data.Length; i++)
                {
                    if (data[i] != name[0]) continue;
                    int j = 1;
                    while (j < name.Length && data[i + j] == name[j]) j++;
                    if (j == name.Length) return true;
                }
            }
            catch { }
            return false;
        }


        // FEAT-GTS-251: the game reads /app0 straight from the update and base game folders (CUSA24769.RyGT.ini
        // game= and update=), so nothing is linked into app0 any more: before, every game file was
        // hard-linked there, which Explorer counted as another copy of the game, once more for each
        // app0.previous-* folder an earlier Set up left. Those links are removed too.
        void UseGt7GameFolders(GameLayout layout, string convertedModules, string app0)
        {
            string stage = Path.Combine(root, "app0.setup-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(stage);
            // The converter writes its modules under app0. Copy those small converted files,
            // never the source PRX files, into the new app0 before swapping directories.
            CopyDirectory(convertedModules, Path.Combine(stage, "sce_module"));
            if (Gt7Update173.Candidate(layout.Update)) MozaModule.Stage(root, stage);
            string previous = PreviousApp0(app0);
            if (Directory.Exists(app0)) Directory.Move(app0, previous);
            Directory.CreateDirectory(Path.GetDirectoryName(app0));
            try { Directory.Move(stage, app0); }
            catch { if (Directory.Exists(previous)) Directory.Move(previous, app0); throw; }
            // app0.previous-* (app0 before FEAT-GTS-291) and app0.<serial>.previous-* (app0\<serial>).
            foreach (string old in Directory.GetDirectories(root, "app0*.previous-*"))
                RemoveGt7GameLinks(old, layout, Log);
            Log("The game reads its files from " + (settings.Update.Length > 0 ? settings.Update + " and " : "") + settings.Game +
                "; update files override matching base files.");
        }


        /// Where the app0 Set up replaces is kept: beside app0 in the runtime folder, never inside app0 (where a
        /// name that is not a serial would count as the layout before FEAT-GTS-291): app0.previous-<time> for
        /// app0, app0.<serial>.previous-<time> for app0\<serial>.
        string PreviousApp0(string app0)
        {
            string stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fffffff");
            string name = string.Equals(Path.GetFullPath(app0).TrimEnd('\\'), Path.GetFullPath(Path.Combine(root, "app0")).TrimEnd('\\'),
                                        StringComparison.OrdinalIgnoreCase) ? "app0" : "app0." + Path.GetFileName(app0);
            return Path.Combine(root, name + ".previous-" + stamp);
        }


        /// Removes from `folder` (an app0 an earlier Set up made) the links to the game's files: a file
        /// only when it is a link or the very same file on disk as the game's, a folder only when it is
        /// a junction or link. Folders left empty go, and so does `folder` itself when only that Set
        /// up's own converted modules are left. Copies and anything else are kept.
        internal static void RemoveGt7GameLinks(string folder, GameLayout layout, Action<string> Log)
        {
            int removed = 0, kept = 0;
            foreach (var pair in layout.Files)
            {
                string old = Path.Combine(folder, pair.Key);
                if (!File.Exists(old)) continue;
                try
                {
                    if ((File.GetAttributes(old) & FileAttributes.ReparsePoint) != 0 || SameFile(old, pair.Value)) { File.Delete(old); removed++; }
                    else kept++;
                }
                catch (Exception e) { kept++; Log("Note: could not remove the old link " + old + " (" + e.Message.TrimEnd('.') + ")."); }
            }
            foreach (string dir in Directory.GetDirectories(folder, "*", SearchOption.AllDirectories).OrderByDescending(d => d.Length))
            {
                try
                {
                    if (!Directory.Exists(dir)) continue;
                    // Deleting a junction or folder link removes the link, never what it points to.
                    if ((File.GetAttributes(dir) & FileAttributes.ReparsePoint) != 0) { Directory.Delete(dir, false); removed++; }
                    else if (!Directory.EnumerateFileSystemEntries(dir).Any()) Directory.Delete(dir, false);
                }
                catch { }
            }
            bool onlyModules = Directory.EnumerateFileSystemEntries(folder)
                .All(entry => Path.GetFileName(entry).Equals("sce_module", StringComparison.OrdinalIgnoreCase));
            if (onlyModules)
            {
                try { Directory.Delete(folder, true); }
                catch (Exception e) { Log("Note: could not remove " + folder + " (" + e.Message.TrimEnd('.') + ")."); }
            }
            if (removed > 0) Log("Removed " + removed + " links to the game's files from " + Path.GetFileName(folder) + ".");
            if (kept > 0) Log("Note: " + Path.GetFileName(folder) + " still has " + kept + " of the game's files that are not links to them; they were left alone.");
        }


        void ConfigureGT7()
        {
            WriteSetting("GPU", "native_renderer", true);
            WriteSetting("GPU", "readbacks_mode", 2);
            if (!LoadConfig().ContainsKey("General")) WriteSetting("General", "show_splash", true);
            // Photos: where the game's gallery Export writes pictures (FEAT-GT7-161), made now so
            // players find it in the ryGT7 folder.
            // GAME-005: GT7's saves are in user/savedata/CUSA24769 (the runtime moves a folder's old _sd and
            // download0 there at the first start; folders made here first, still empty, don't stop that).
            string saves = "user/savedata/" + GameInfo.GT7.TitleId + "/";
            foreach (string folder in new[] { saves + "_sd/local-data", saves + "_sd/sce_sdmemory", saves + "download0/APP_DATA", "temp", "temp0/" + GameInfo.GT7.TitleId, "logs", "patches", "shaders", "Photos" })
                Directory.CreateDirectory(Path.Combine(root, folder));
            for (int i = 1000; i < 1004; i++)
                foreach (string folder in new[] { "savedata", "trophy", "inputs" })
                    Directory.CreateDirectory(Path.Combine(root, "user", "home", i.ToString(), folder));
        }


        void EnsureGT7Defaults()
        {
            DefaultSetting("GPU", "native_renderer", true);
            DefaultSetting("GPU", "readbacks_mode", 2);
            DefaultSetting("GPU", "compile_mode", 2);
            DefaultSetting("GPU", "precompile_shaders", false);
            DefaultSetting("General", "show_splash", true);
            DefaultSetting("General", "player_names", "Player 1,Player 2");
            DefaultSetting("Input", "background_controller_input", true);
        }


        void DefaultSetting(string section, string key, object value)
        {
            var config = LoadConfig();
            object stored;
            var values = config.TryGetValue(section, out stored) ? stored as Dictionary<string, object> : null;
            if (values == null || !values.ContainsKey(key)) WriteSetting(section, key, value);
        }


        void PlayGt7()
        {
            if (IsGameRunning()) { RefreshState(); return; }
            MigrateGt7Serial(); // GAME-004
            if (!File.Exists(Exe)) { MessageBox.Show(this, "Press Set up first."); return; }
            try { ResolveVulkanDevice(); }
            catch (Exception e) { MessageBox.Show(this, e.Message); return; }
            // Without its data index GT7 closes right after the splash screen.
            string dataIndex = RuntimeReadsGameFolders() ? GameFile("contents\\gt.idx") : null;
            string linkedIndex = Path.Combine(App0Layout.Top(root, info.TitleId), "contents", "gt.idx");
            if (dataIndex == null && File.Exists(linkedIndex)) dataIndex = linkedIndex;
            string dataProblem = dataIndex == null ? "is missing" : ReadProblem(dataIndex, -1);
            if (dataProblem != null)
            {
                MessageBox.Show(this, "GT7's data index contents\\gt.idx " + dataProblem + ", so the game can't start.\n\n" +
                                "Check that the game and update folders in the settings still exist, then press Set up again.");
                return;
            }
            if (!ConfirmPageFile()) return; // FEAT-RT-080
            // The one-time steps below can take minutes (copying shaders, preparing them), so they run
            // beside the window, which keeps showing their progress.
            busy = true;
            RefreshState();
            var thread = new Thread(delegate ()
            {
                bool prepared = false;
                DumpFileException playDumpProblem = null;
                string saveProblem = null;
                bool cancelled = false;
                try
                {
                    if (OfflinePatchChanged())
                    {
                        // patches\CUSA24769.xml was added, changed or removed after Set up: GT7.exe is
                        // rebuilt with it first (the dealerships said "Failed to get sales list" otherwise).
                        SetStatus("GT7 files changed. Running Set up again...");
                        Log("The GT7 dump, update or offline profile changed, or Set up has not finished. Running Set up again.");
                        setupLogPath = LogFiles.Prepare(root, "setup.log", info.TitleId);
                        RunSetupGt7();
                    }
                    if (Installed173())
                        MozaModule.Stage(root, App0Layout.Top(root, GameInfo.GT7.TitleId));
                    if (OldShaderCacheExists()) SetStatus("Moving your shaders to the shaders folder (once)...");
                    UsePortableShaderCache();
                    ConfigureGT7();
                    settings.Save();
                    prepared = true;
                }
                catch (OperationCanceledException e) { cancelled = true; Log(e.Message); }
                catch (InvalidDataException e) { saveProblem = e.Message; Log("ERROR: " + e.Message); }
                catch (DumpFileException e) { Log("ERROR: " + e.Message); playDumpProblem = e; }
                catch (Exception e) { Log("ERROR: " + e.Message); }
                PostIfAlive(this, new Action(delegate
                {
                    busy = false;
                    RefreshState();
                    if (cancelled) { status.Text = "Cancelled. Save unchanged."; return; }
                    if (saveProblem != null) MessageBox.Show(this, saveProblem, "GT7 preparation stopped");
                    if (playDumpProblem != null) ShowRedumpHint(playDumpProblem);
                    if (prepared)
                    {
                        StartGameGt7(root, ReportStartFailure);
                        status.Text = "GT7 is starting. Logs: logs\\stdout.log and logs\\stderr.log.";
                    }
                    else status.Text = "Could not prepare GT7. See the log.";
                }));
            });
            thread.IsBackground = true;
            thread.Start();
        }


        /// Starts GT7.exe once, with session log rotation; after a GPU device loss it is not started
        /// again (FIX-GTS-491), the setup log says so.
        static void StartGameGt7(string root, Action<string> failed)
        {
            string exe = GameInfo.GT7.ExePath(root); // FEAT-RT-082
            // Folders set up by an earlier launcher get the icon and the Windows subsystem now.
            try { if (!GameExe.IsPrepared(exe)) GameExe.PrepareGt7(exe); } catch { }
            ThreadPool.QueueUserWorkItem(delegate
            {
                string logDirectory;
                try
                {
                    logDirectory = LogFiles.PrepareRuntimeLogs(root, GameInfo.Of(GameKind.GT7).TitleId);
                }
                catch (Exception e)
                {
                    AppendSetupLog(root, GameInfo.GT7.TitleId, "Could not prepare game logs: " + e.Message);
                    failed("Could not prepare game logs: " + e.Message);
                    return;
                }

                Process started;
                try
                {
                    var start = new ProcessStartInfo(exe)
                    { WorkingDirectory = root, UseShellExecute = false };
                    start.EnvironmentVariables["RYGT_LOG_DIRECTORY"] = logDirectory;
                    Wheel.NameSimucube(start); // FIX-RT-169
                    // GAME-004: the renderer and the runtime take the game from the launcher.
                    start.EnvironmentVariables["SHADGT_GAME"] = "gt7";
                    // FIX-RT-012: patches\scripts holds GT Sport's replacement scripts (GTS-005: GALLERY.ADC,
                    // UI_KIT.ADC...) in a folder both games share; the renderer would serve them to GT7 too.
                    start.EnvironmentVariables["SHADGT_SCRIPTS"] = "0";
                    start.EnvironmentVariables["RYTY_INTEROP_BASE"] = "8000000000";
                    // PERF-161: GT7's per-frame memory (0x200000000-0x208000000), which the CPU rewrites
                    // every frame and a few compute passes write too, stays in guest memory: kept in a
                    // renderer region, each CPU write faulted (about 60,000 a second) and was copied in.
                    // FIX-RT-002: GT7's GPU culling memory as one range (0x1020000000-0x1020412000),
                    // gap included: PS4 Pro mode moves visibility data into the gap the base PS4's
                    // three ranges left out. Keep in step with core/libs/prx/libc/src/LaunchDefaults.cpp.
                    start.EnvironmentVariables["RYGT_NATIVE_INPLACE_RANGES"] = "1020000000+412000,200000000+8000000";
                    // FIX-213: GT7 reads back what the GPU writes into its CPU pools from 0xe000000000
                    // up (GT Sport's are above 0xf000000000, the renderer's default); kept in a
                    // renderer region, the CPU saw stale data and culled the whole rear-view mirror.
                    start.EnvironmentVariables["RYGT_NATIVE_INPLACE_FROM"] = "e000000000";
                    SetRaceFrameRate(start.EnvironmentVariables, OfferedRaceFrameRate(GpuSetting(root, "race_fps_lock")));
                    // Shader cache size from the Graphics page. (FIX-RT-037: the AMD graphics fix is no
                    // longer set from the old setting; the switch stays on the Advanced page for tests.)
                    start.EnvironmentVariables["RYGT_DRIVER_CACHE_MAX_MB"] = DriverCacheMaxMb(root).ToString();
                    // PERF-GT7-111/117 from the Graphics page: each shader translation leaves a record
                    // (shaders\<serial>.manifest) and its code (shaders\<serial>.capture, this PC's only);
                    // at start, the ones the shader store lacks (after a renderer update) are translated
                    // again in the background, so the races after an update start as warm ones.
                    // Only when checked (like the compile pack below): a launcher script that
                    // sets them itself keeps its setting.
                    if (GpuSetting(root, "shader_pretranslate") is bool && (bool)GpuSetting(root, "shader_pretranslate"))
                    {
                        start.EnvironmentVariables["RYGT_MANIFEST_RECORD"] = "1";
                        start.EnvironmentVariables["RYGT_MANIFEST_PRETRANSLATE"] = "1";
                    }
                    // FIX-GT7-269
                    if (!start.EnvironmentVariables.ContainsKey("SHADGT_DLSSG_FRAMES"))
                        start.EnvironmentVariables["SHADGT_DLSSG_FRAMES"] = DlssgFrames(root).ToString();
                    if (!start.EnvironmentVariables.ContainsKey("SHADGT_UPSCALE_QUALITY"))
                        start.EnvironmentVariables["SHADGT_UPSCALE_QUALITY"] = GpuSetting(root, "upscale_quality") as string ?? "auto";
                    // FEAT-SGT-400 from the Shaders page: the preparation tour. On, the renderer runs it with a
                    // new shader store only (FEAT-SGT-322); off sets nothing, which is off, so the Advanced page
                    // can still force it on.
                    if (GpuSetting(root, "prepare_shaders") is bool && (bool)GpuSetting(root, "prepare_shaders") &&
                        !start.EnvironmentVariables.ContainsKey("SHADGT_PREPARE_SHADERS"))
                        start.EnvironmentVariables["SHADGT_PREPARE_SHADERS"] = "auto";
                    // Texture sharpness from the Graphics page (detail levels added to every sampler's bias).
                    start.EnvironmentVariables["RYGT_TEXTURE_LOD_BIAS"] = GpuSetting(root, "texture_lod_bias") as string ?? "0";
                    // FEAT-SGT-476: shadow distance from the Graphics page; the game default sets nothing.
                    string shadowRange = GpuSetting(root, "shadow_range") as string;
                    if (!string.IsNullOrEmpty(shadowRange) && shadowRange != "1")
                        start.EnvironmentVariables["SHADGT_GT7_SHADOW_RANGE"] = shadowRange;
                    // FEAT-SGT-477: shadow resolution from the Graphics page; the game default sets nothing.
                    string shadowMapSize = GpuSetting(root, "shadow_map_size") as string;
                    if (shadowMapSize == "2048" || shadowMapSize == "4096" || shadowMapSize == "8192")
                        start.EnvironmentVariables["SHADGT_GT7_SHADOW_MAP_SIZE"] = shadowMapSize;
                    // FEAT-SGT-511: wet road reflections from the Graphics page; the game default sets nothing.
                    string wetRoad = WetRoadVariable(GpuSetting(root, "wet_mirror_smooth"));
                    if (wetRoad != null) start.EnvironmentVariables["SHADGT_GT7_WET_MIRROR_SMOOTH"] = wetRoad;
                    // FEAT-SGT-513: car reflections, likewise.
                    string carReflections = CarReflectionVariable(GpuSetting(root, "cube_pixels"));
                    if (carReflections != null) start.EnvironmentVariables["SHADGT_GT7_CUBE_PIXELS"] = carReflections;
                    // FEAT-GT7-322: no spectators, from the Graphics page; on sets nothing.
                    object noSpectators = GpuSetting(root, "no_spectators");
                    if (noSpectators is bool && (bool)noSpectators)
                        start.EnvironmentVariables["SHADGT_GT7_NO_SPECTATORS"] = "1";
                    // FEAT-RT-032: the game language from the Display page (a PS4 language id). Never
                    // chosen: nothing is set, so an RTY_SYSTEM_LANGUAGE set by hand still applies.
                    string language = GameSetting(root, "General", "system_language") as string;
                    if (!string.IsNullOrEmpty(language)) start.EnvironmentVariables["RYGT_SYSTEM_LANGUAGE"] = language;
                    // FEAT-GT7-181: DLSS texture detail from the Graphics page. Reduced: the bias without its -1;
                    // Off: no bias; Full sets nothing. A renderer without these switches ignores them.
                    string dlssBias, dlssExtra;
                    DlssDetailVariables(GpuSetting(root, "dlss_texture_detail") as string, out dlssBias, out dlssExtra);
                    if (dlssBias != null) start.EnvironmentVariables["RYGT_DLSS_TEMPORAL_MIP_BIAS"] = dlssBias;
                    if (dlssExtra != null) start.EnvironmentVariables["RYGT_DLSS_TEMPORAL_MIP_EXTRA"] = dlssExtra;
                    // FEAT-GTS-254: the Advanced page's switches and other variables last, so they win.
                    TrophyStore.ApplyEnvironment(root, start);
                    var customEnv = new Settings(GameInfo.GT7.IniPath(root)).Env;
                    ConfigureDisplayLaunch(start, root, GameInfo.GT7, customEnv);
                    // FIX-RT-063: each one by name and value, so a bug report's setup.log shows them.
                    string customLine = CustomEnvironment.Describe(customEnv);
                    if (customLine != null) AppendSetupLog(root, GameInfo.GT7.TitleId, customLine);
                    RigPrograms.Starting(root, customEnv, line => AppendSetupLog(root, GameInfo.GT7.TitleId, line)); // FEAT-GT7-793
                    // FIX-RT-084: not as the launcher's child, so Discord finds the game.
                    started = DetachedStart.Start(start, line => AppendSetupLog(root, GameInfo.GT7.TitleId, line));
                }
                catch (Exception e)
                {
                    AppendSetupLog(root, GameInfo.GT7.TitleId, "Could not start GT7: " + e.Message);
                    failed(e.Message);
                    RigPrograms.Ended(line => AppendSetupLog(root, GameInfo.GT7.TitleId, line)); // FEAT-GT7-793
                    return;
                }
                if (started == null) { RigPrograms.Ended(line => AppendSetupLog(root, GameInfo.GT7.TitleId, line)); return; }
                GameStarted(); // FIX-RT-075: GameEnded below ends the count
                int exitCode = -1; // FIX-RT-075: GameEnded always runs, so the count never stays up
                try { using (Process game = started) { game.WaitForExit(); exitCode = game.ExitCode; } }
                catch (Exception e) { AppendSetupLog(root, GameInfo.GT7.TitleId, "Could not wait for GT7: " + e.Message); }
                RigPrograms.Ended(line => AppendSetupLog(root, GameInfo.GT7.TitleId, line)); // FEAT-GT7-793

                // FIX-GTS-491: after a GPU device loss the game is not started again. The interrupted
                // session could not be resumed anyway, and the restart hid the crash from the player
                // and ran a second session under the first one's launch (tests mixed the two).
                if (RendererReportedDeviceLoss(logDirectory))
                    AppendSetupLog(root, GameInfo.GT7.TitleId, "Vulkan lost the GPU device (" + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + "); GT7 was closed and is not started again. Its log: " + Path.Combine(logDirectory, "stdout.log") + ", renamed stdout-<UTC time>.log at the next start (the first one after this time).");
                GameEnded(root, GameInfo.GT7, exitCode); // FIX-RT-073, FIX-RT-074
            });
        }
    }
}
