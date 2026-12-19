// FEAT-RT-154: the Game page's Player section, the player's name and country (flag) as a PS4 gives them
// to the game.
//   Name: General.player_names, its first entry, in the selected game's settings (the controller ports
//         window edits the same list). libSceUserService answers sceUserServiceGetUserName with it.
//   Country: np_country of player 1 in user\users.json, which both games in a folder share. The NP
//         libraries (renderer/src/core/libraries/np/np_manager.cpp) answer sceNpGetAccountCountryA with it
//         while player 1 is signed in to shadNet (online); offline they answer "signed out".
// Empty keeps the defaults: the runtime's name ("Player", or RYGT_USER_NAME) and "us".
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Drawing;
using System.Linq;
using System.Text.RegularExpressions;
using System.Windows.Forms;

namespace RyGT
{
    static class PlayerProfile
    {
        /// A PSN online ID: 3 to 16 letters, digits, hyphens and underscores.
        static readonly Regex OnlineIdPattern = new Regex("^[A-Za-z0-9_-]{3,16}$");

        public static bool ValidName(string name)
        {
            return name != null && OnlineIdPattern.IsMatch(name);
        }

        public const string DefaultCountry = "us";

        // GT7 fills its player profile (eboot 0x3946280) with the name and the country of the PSN
        // account (account +0x5e, through vfunc 0x30bdfe0). Offline that country is empty, so it
        // writes "UN" (the literal at 0x42327fa), and the race list, results and helmet draw a
        // globe for it; the race entries are rebuilt from this profile. The patch makes that
        // fallback write the chosen country instead: at 0x3946750, in place of
        // lea rsi, ["UN"]; mov edx, 4; mov rdi, r15; call memcpy, it does
        // mov dword [r15], "<CC>\0\0"; jmp 0x39464d6 (where the memcpy returns to). An account
        // with a country of its own (online) still gives its own. RVA = eboot address + 0x10000.
        public const int Gt7CountryRva = 0x3956750;
        public const string Gt7CountryOriginal = "488d35a3c08e00ba040000004c89ffe8fcea4000";

        /// The SHADGT_PATCH entry that makes GT7's offline profile carry this country (e.g. "ca").
        public static string Gt7CountryPatch(string country)
        {
            string code = country.ToUpperInvariant();
            if (code.Length != 2 || !KnownCountry(country.ToLowerInvariant())) throw new ArgumentException("not a country code: " + country);
            return Gt7CountryRva.ToString("x") + ":" + Gt7CountryOriginal + ":41c707" +
                   ((int)code[0]).ToString("x2") + ((int)code[1]).ToString("x2") + "0000e97afdffff0f1f840000000000";
        }

        /// ISO 3166-1 alpha-2 codes (lowercase, as PSN gives them) and their English names.
        public static readonly string[,] Countries = {
            { "ad", "Andorra" }, { "ae", "United Arab Emirates" }, { "af", "Afghanistan" }, { "ag", "Antigua and Barbuda" },
            { "ai", "Anguilla" }, { "al", "Albania" }, { "am", "Armenia" }, { "ao", "Angola" }, { "aq", "Antarctica" },
            { "ar", "Argentina" }, { "as", "American Samoa" }, { "at", "Austria" }, { "au", "Australia" }, { "aw", "Aruba" },
            { "ax", "Åland Islands" }, { "az", "Azerbaijan" }, { "ba", "Bosnia and Herzegovina" }, { "bb", "Barbados" },
            { "bd", "Bangladesh" }, { "be", "Belgium" }, { "bf", "Burkina Faso" }, { "bg", "Bulgaria" }, { "bh", "Bahrain" },
            { "bi", "Burundi" }, { "bj", "Benin" }, { "bl", "Saint Barthélemy" }, { "bm", "Bermuda" }, { "bn", "Brunei" },
            { "bo", "Bolivia" }, { "bq", "Caribbean Netherlands" }, { "br", "Brazil" }, { "bs", "Bahamas" }, { "bt", "Bhutan" },
            { "bv", "Bouvet Island" }, { "bw", "Botswana" }, { "by", "Belarus" }, { "bz", "Belize" }, { "ca", "Canada" },
            { "cc", "Cocos (Keeling) Islands" }, { "cd", "Congo (DRC)" }, { "cf", "Central African Republic" },
            { "cg", "Congo" }, { "ch", "Switzerland" }, { "ci", "Côte d'Ivoire" }, { "ck", "Cook Islands" }, { "cl", "Chile" },
            { "cm", "Cameroon" }, { "cn", "China" }, { "co", "Colombia" }, { "cr", "Costa Rica" }, { "cu", "Cuba" },
            { "cv", "Cabo Verde" }, { "cw", "Curaçao" }, { "cx", "Christmas Island" }, { "cy", "Cyprus" }, { "cz", "Czechia" },
            { "de", "Germany" }, { "dj", "Djibouti" }, { "dk", "Denmark" }, { "dm", "Dominica" }, { "do", "Dominican Republic" },
            { "dz", "Algeria" }, { "ec", "Ecuador" }, { "ee", "Estonia" }, { "eg", "Egypt" }, { "eh", "Western Sahara" },
            { "er", "Eritrea" }, { "es", "Spain" }, { "et", "Ethiopia" }, { "fi", "Finland" }, { "fj", "Fiji" },
            { "fk", "Falkland Islands" }, { "fm", "Micronesia" }, { "fo", "Faroe Islands" }, { "fr", "France" }, { "ga", "Gabon" },
            { "gb", "United Kingdom" }, { "gd", "Grenada" }, { "ge", "Georgia" }, { "gf", "French Guiana" }, { "gg", "Guernsey" },
            { "gh", "Ghana" }, { "gi", "Gibraltar" }, { "gl", "Greenland" }, { "gm", "Gambia" }, { "gn", "Guinea" },
            { "gp", "Guadeloupe" }, { "gq", "Equatorial Guinea" }, { "gr", "Greece" }, { "gs", "South Georgia and the South Sandwich Islands" },
            { "gt", "Guatemala" }, { "gu", "Guam" }, { "gw", "Guinea-Bissau" }, { "gy", "Guyana" }, { "hk", "Hong Kong" },
            { "hm", "Heard Island and McDonald Islands" }, { "hn", "Honduras" }, { "hr", "Croatia" }, { "ht", "Haiti" },
            { "hu", "Hungary" }, { "id", "Indonesia" }, { "ie", "Ireland" }, { "il", "Israel" }, { "im", "Isle of Man" },
            { "in", "India" }, { "io", "British Indian Ocean Territory" }, { "iq", "Iraq" }, { "ir", "Iran" }, { "is", "Iceland" },
            { "it", "Italy" }, { "je", "Jersey" }, { "jm", "Jamaica" }, { "jo", "Jordan" }, { "jp", "Japan" }, { "ke", "Kenya" },
            { "kg", "Kyrgyzstan" }, { "kh", "Cambodia" }, { "ki", "Kiribati" }, { "km", "Comoros" }, { "kn", "Saint Kitts and Nevis" },
            { "kp", "North Korea" }, { "kr", "South Korea" }, { "kw", "Kuwait" }, { "ky", "Cayman Islands" }, { "kz", "Kazakhstan" },
            { "la", "Laos" }, { "lb", "Lebanon" }, { "lc", "Saint Lucia" }, { "li", "Liechtenstein" }, { "lk", "Sri Lanka" },
            { "lr", "Liberia" }, { "ls", "Lesotho" }, { "lt", "Lithuania" }, { "lu", "Luxembourg" }, { "lv", "Latvia" },
            { "ly", "Libya" }, { "ma", "Morocco" }, { "mc", "Monaco" }, { "md", "Moldova" }, { "me", "Montenegro" },
            { "mf", "Saint Martin" }, { "mg", "Madagascar" }, { "mh", "Marshall Islands" }, { "mk", "North Macedonia" },
            { "ml", "Mali" }, { "mm", "Myanmar" }, { "mn", "Mongolia" }, { "mo", "Macao" }, { "mp", "Northern Mariana Islands" },
            { "mq", "Martinique" }, { "mr", "Mauritania" }, { "ms", "Montserrat" }, { "mt", "Malta" }, { "mu", "Mauritius" },
            { "mv", "Maldives" }, { "mw", "Malawi" }, { "mx", "Mexico" }, { "my", "Malaysia" }, { "mz", "Mozambique" },
            { "na", "Namibia" }, { "nc", "New Caledonia" }, { "ne", "Niger" }, { "nf", "Norfolk Island" }, { "ng", "Nigeria" },
            { "ni", "Nicaragua" }, { "nl", "Netherlands" }, { "no", "Norway" }, { "np", "Nepal" }, { "nr", "Nauru" },
            { "nu", "Niue" }, { "nz", "New Zealand" }, { "om", "Oman" }, { "pa", "Panama" }, { "pe", "Peru" },
            { "pf", "French Polynesia" }, { "pg", "Papua New Guinea" }, { "ph", "Philippines" }, { "pk", "Pakistan" },
            { "pl", "Poland" }, { "pm", "Saint Pierre and Miquelon" }, { "pn", "Pitcairn Islands" }, { "pr", "Puerto Rico" },
            { "ps", "Palestine" }, { "pt", "Portugal" }, { "pw", "Palau" }, { "py", "Paraguay" }, { "qa", "Qatar" },
            { "re", "Réunion" }, { "ro", "Romania" }, { "rs", "Serbia" }, { "ru", "Russia" }, { "rw", "Rwanda" },
            { "sa", "Saudi Arabia" }, { "sb", "Solomon Islands" }, { "sc", "Seychelles" }, { "sd", "Sudan" }, { "se", "Sweden" },
            { "sg", "Singapore" }, { "sh", "Saint Helena" }, { "si", "Slovenia" }, { "sj", "Svalbard and Jan Mayen" },
            { "sk", "Slovakia" }, { "sl", "Sierra Leone" }, { "sm", "San Marino" }, { "sn", "Senegal" }, { "so", "Somalia" },
            { "sr", "Suriname" }, { "ss", "South Sudan" }, { "st", "São Tomé and Príncipe" }, { "sv", "El Salvador" },
            { "sx", "Sint Maarten" }, { "sy", "Syria" }, { "sz", "Eswatini" }, { "tc", "Turks and Caicos Islands" },
            { "td", "Chad" }, { "tf", "French Southern Territories" }, { "tg", "Togo" }, { "th", "Thailand" },
            { "tj", "Tajikistan" }, { "tk", "Tokelau" }, { "tl", "Timor-Leste" }, { "tm", "Turkmenistan" }, { "tn", "Tunisia" },
            { "to", "Tonga" }, { "tr", "Türkiye" }, { "tt", "Trinidad and Tobago" }, { "tv", "Tuvalu" }, { "tw", "Taiwan" },
            { "tz", "Tanzania" }, { "ua", "Ukraine" }, { "ug", "Uganda" }, { "um", "U.S. Outlying Islands" },
            { "us", "United States" }, { "uy", "Uruguay" }, { "uz", "Uzbekistan" }, { "va", "Vatican City" },
            { "vc", "Saint Vincent and the Grenadines" }, { "ve", "Venezuela" }, { "vg", "British Virgin Islands" },
            { "vi", "U.S. Virgin Islands" }, { "vn", "Vietnam" }, { "vu", "Vanuatu" }, { "wf", "Wallis and Futuna" },
            { "ws", "Samoa" }, { "ye", "Yemen" }, { "yt", "Mayotte" }, { "za", "South Africa" }, { "zm", "Zambia" },
            { "zw", "Zimbabwe" },
        };

        /// The countries as the picker lists them, by name: "Japan (JP)".
        public static List<KeyValuePair<string, string>> CountryChoices()
        {
            var list = new List<KeyValuePair<string, string>>();
            for (int i = 0; i < Countries.GetLength(0); i++)
                list.Add(new KeyValuePair<string, string>(Countries[i, 0], Countries[i, 1] + " (" + Countries[i, 0].ToUpperInvariant() + ")"));
            return list.OrderBy(c => c.Value, StringComparer.CurrentCulture).ToList();
        }

        public static bool KnownCountry(string code)
        {
            if (code == null) return false;
            for (int i = 0; i < Countries.GetLength(0); i++)
                if (Countries[i, 0] == code) return true;
            return false;
        }

        /// General.player_names with its first entry replaced (the others kept, two at least).
        public static string WithFirstName(string playerNames, string name)
        {
            var names = (playerNames ?? "").Split(',').ToList();
            names[0] = (name ?? "").Replace(",", "");
            while (names.Count < 2) names.Add("");
            return string.Join(",", names);
        }
    }

    partial class LoaderForm
    {
        /// FEAT-RT-154: the Game page's Player section (PlayerProfile).
        void AddPlayerSettings(TableLayoutPanel page)
        {
            var section = Section(page, "Player");

            // The name: saved as you type while it is a valid online ID, or empty (the default).
            var field = new Card(Dark.Field) { AutoSize = false, Size = new Size(240, 30), Radius = 3, Edge = Color.Empty, Padding = new Padding(10, 7, 10, 4), Margin = new Padding(0) };
            var name = new TextBox { Dock = DockStyle.Fill, BorderStyle = BorderStyle.None, Margin = new Padding(0), MaxLength = 16, Name = "PlayerName" };
            name.Text = ReadStringSetting("General", "player_names", "").Split(',')[0].Trim();
            field.Controls.Add(name);
            section.Controls.Add(new SettingRow("Player name", field));
            var nameHint = Hint("");
            bool edited = false; // a stored name (GT7's "Player 1", one from the ports window) is shown as it is until edited
            Action showNameHint = delegate
            {
                string text = name.Text.Trim();
                bool ok = !edited || text.Length == 0 || PlayerProfile.ValidName(text);
                nameHint.ForeColor = ok ? Dark.DimText : Dark.AccentText;
                nameHint.Text = !ok ? "Not saved: a name is 3 to 16 letters, digits, - or _."
                    : "The name " + info.Short + " gets as your PS4 user name. Leave it empty to set it back to default. " +
                      (target == GameKind.GTSport ? "GT Sport keeps the name a save was made with. " : "") +
                      "Online, your account's online ID is used instead.";
            };
            showNameHint();
            name.TextChanged += delegate
            {
                edited = true;
                showNameHint();
                string text = name.Text.Trim();
                if (text.Length != 0 && !PlayerProfile.ValidName(text)) return;
                try { WriteSetting("General", "player_names", PlayerProfile.WithFirstName(ReadStringSetting("General", "player_names", ""), text)); }
                catch (Exception e) { nameHint.ForeColor = Dark.AccentText; nameHint.Text = "Could not save the name: " + e.Message; }
            };
            section.Controls.Add(nameHint);

            // The country: player 1's np_country in user\users.json.
            var country = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 260, FlatStyle = FlatStyle.Flat, Name = "PlayerCountry", MaxDropDownItems = 20 };
            var choices = PlayerProfile.CountryChoices();
            choices.Insert(0, new KeyValuePair<string, string>("", "Default"));
            country.Items.AddRange(choices.Select(c => (object)c.Value).ToArray());
            string stored = OnlinePlay.PlayerCountry(root);
            int index = choices.FindIndex(c => c.Key == stored);
            country.SelectedIndex = index > 0 && stored != PlayerProfile.DefaultCountry ? index : 0;
            country.SelectedIndexChanged += delegate
            {
                string code = country.SelectedIndex > 0 ? choices[country.SelectedIndex].Key : PlayerProfile.DefaultCountry;
                try { OnlinePlay.SetPlayerCountry(root, code); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the country: " + e.Message); }
            };
            section.Controls.Add(new SettingRow("Country / region (flag)", country));
            section.Controls.Add(Hint("The country your flag shows, for both games in this folder. Offline, GT7 shows it from the next start; Default keeps GT7's globe offline (United States online)."));
        }
    }
}
