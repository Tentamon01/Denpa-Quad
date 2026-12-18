// Denpa Men PC launcher: start each game, and design / keep / send Denpa Men to a game. Hand-written; no game data.
using System.Diagnostics;
namespace DenpaLauncher;

static class Program
{
    [STAThread]
    static void Main()
    {
        var args = Environment.GetCommandLineArgs();
        if (args.Length == 3 && args[1] == "--selftest")       // writes a known Denpa Man (Red, Cure: Poison) for checking
        { File.WriteAllText(args[2], new Denpa { Name = "Rosie", Color = 2, Antenna = 3 }.Serialize()); return; }
        ApplicationConfiguration.Initialize();
        if (args.Length == 4 && args[1] == "--shot")          // renders a tab to a PNG (for checking the layout)
        {
            var f = new MainForm(); f.Show(); f.SelectTab(int.Parse(args[3])); Application.DoEvents();
            using var bmp = new Bitmap(f.Width, f.Height); f.DrawToBitmap(bmp, new Rectangle(0, 0, f.Width, f.Height)); bmp.Save(args[2]); return;
        }
        Application.Run(new MainForm());
    }
}

record GameInfo(int Number, string Title, string Subtitle, string Rom, bool ImportSupported, bool Playable = false);

class MainForm : Form
{
    static readonly GameInfo[] Games =
    {
        new(1, "The Denpa Men", "They Came By Wave", "The Denpa Men.cxi", true, true),
        new(2, "The Denpa Men 2", "Beyond the Waves", "The Denpa Men 2 .cxi", false),
        new(3, "The Denpa Men 3", "The Rise of Digitoll", "The Denpa Men 3 .cxi", false),
        new(4, "Denpa Ningen no RPG FREE!", "Japanese, free-to-play", "z042 - Denpa Ningen no RPG FREE!.3ds", false),
    };
    readonly string root;                       // project folder (holds build\, extracted\, saves\ ...)
    readonly WaveBackground bg = new() { Dock = DockStyle.Fill };
    Panel gamesPage, denpaPage;
    readonly PillButton navGames = new() { Text = "Games" }, navDenpa = new() { Text = "Denpa Men" };

    public MainForm()
    {
        root = FindRoot();
        DenpaPreview.Root = root;
        Text = "Denpa Men PC";
        ClientSize = new Size(1000, 760);
        MinimumSize = new Size(1000, 760);
        StartPosition = FormStartPosition.CenterScreen;
        Font = new Font(Theme.Body, 9.5f);
        ForeColor = Theme.Ink;
        DoubleBuffered = true;
        bg.Bolts = BannerArt.BoltArt(root);
        bg.Paint += (_, e) =>
        {
            Theme.Smooth(e.Graphics);
            using var big = new Font(Theme.Display, 30f, FontStyle.Regular);
            Theme.RainbowText(e.Graphics, "Denpa Men PC", big, new PointF(26, 18));
            using var small = new Font(Theme.Body, 10f);
            using var b = new SolidBrush(Color.FromArgb(200, Theme.Ink));
            e.Graphics.DrawString("Catch the waves on your computer", small, b, 30, 72);
        };
        Controls.Add(bg);

        navGames.SetBounds(430, 34, 130, 46); navDenpa.SetBounds(570, 34, 150, 46);
        navGames.Click += (_, _) => SelectTab(0); navDenpa.Click += (_, _) => SelectTab(1);
        bg.Controls.Add(navGames); bg.Controls.Add(navDenpa);

        gamesPage = BuildGamesPage(); denpaPage = BuildDenpaPage();
        foreach (var p in new[] { gamesPage, denpaPage }) { p.SetBounds(16, 124, ClientSize.Width - 32, ClientSize.Height - 136); p.Anchor = AnchorStyles.Top | AnchorStyles.Bottom | AnchorStyles.Left | AnchorStyles.Right; bg.Controls.Add(p); }
        SelectTab(0);
    }

    void RefreshGames()
    {
        var old = gamesPage; var vis = old.Visible;
        gamesPage = BuildGamesPage();
        gamesPage.Bounds = old.Bounds; gamesPage.Anchor = old.Anchor; gamesPage.Visible = vis;
        old.Parent.Controls.Add(gamesPage); old.Parent.Controls.Remove(old); old.Dispose();
    }

    public void SelectTab(int i)
    {
        gamesPage.Visible = i == 0; denpaPage.Visible = i == 1;
        navGames.Base = i == 0 ? Theme.Rainbow[1] : Color.FromArgb(150, 170, 200);
        navDenpa.Base = i == 1 ? Theme.Rainbow[5] : Color.FromArgb(150, 170, 200);
        navGames.Invalidate(); navDenpa.Invalidate();
    }
    static string FindRoot()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (var d = dir; d != null; d = d.Parent)
            if (Directory.Exists(Path.Combine(d.FullName, "extracted")) || File.Exists(Path.Combine(d.FullName, "build.ps1"))) return d.FullName;
        return Directory.GetCurrentDirectory();
    }
    string P(params string[] parts) => Path.Combine(new[] { root }.Concat(parts).ToArray());

    // ------------------------------------------------------------------ game files (ROMs)
    // The player picks each game's file once; the choice is kept in denpa\roms.ini ("<n>=<path>").
    // With nothing chosen, a file with the default name in the project folder is used.
    string RomsIni => P("denpa", "roms.ini");
    string RomPath(GameInfo g)
    {
        if (File.Exists(RomsIni))
            foreach (var line in File.ReadAllLines(RomsIni))
            {
                var i = line.IndexOf('=');
                if (i > 0 && line[..i].Trim() == g.Number.ToString() && File.Exists(line[(i + 1)..].Trim())) return line[(i + 1)..].Trim();
            }
        var def = P(g.Rom);
        return File.Exists(def) ? def : null;
    }
    void SetRomPath(GameInfo g, string path)
    {
        Directory.CreateDirectory(P("denpa"));
        var lines = File.Exists(RomsIni) ? File.ReadAllLines(RomsIni).Where(l => !l.StartsWith(g.Number + "=")).ToList() : new List<string>();
        lines.Add($"{g.Number}={path}");
        File.WriteAllLines(RomsIni, lines);
    }
    void ChooseRom(GameInfo g)
    {
        using var dlg = new OpenFileDialog
        {
            Title = $"Choose your decrypted file for {g.Title}",
            Filter = "3DS game dumps (*.cxi;*.3ds;*.cci)|*.cxi;*.3ds;*.cci|All files (*.*)|*.*",
            FileName = g.Rom,
        };
        if (dlg.ShowDialog(this) != DialogResult.OK) return;
        SetRomPath(g, dlg.FileName);
        RefreshGames();
        if (!File.Exists(P("build", $"denpa{g.Number}.exe")) &&
            MessageBox.Show(this, "Extract and build this game now? It takes a few minutes the first time and opens a progress window.", "Set up " + g.Title, MessageBoxButtons.YesNo) == DialogResult.Yes)
            SetUpGame(g, dlg.FileName);
    }
    // Extracts the chosen file and builds the game in a visible window (needs Python and the Visual Studio C++ build tools).
    void SetUpGame(GameInfo g, string rom)
    {
        var problems = new List<string>();
        try { using var py = Process.Start(new ProcessStartInfo("python", "--version") { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true }); py.WaitForExit(); if (py.ExitCode != 0) problems.Add("Python 3.10 or newer"); }
        catch { problems.Add("Python 3.10 or newer (python.exe on the PATH)"); }
        var vsw = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "Microsoft Visual Studio", "Installer", "vswhere.exe");
        if (!File.Exists(vsw)) problems.Add("Visual Studio 2022 Build Tools with \"Desktop development with C++\"");
        if (problems.Count > 0)
        {
            MessageBox.Show(this, "Setting up a game needs:\n\n  - " + string.Join("\n  - ", problems) + "\n\nInstall these and try again. (The README lists everything.)", "Missing tools");
            return;
        }
        var cmd = $"-NoProfile -ExecutionPolicy Bypass -Command \"& '{P("setup.ps1")}' -Game {g.Number} -Rom '{rom.Replace("'", "''")}' -Build; if ($LASTEXITCODE -ne 0) {{ Write-Host 'Setup failed.' -ForegroundColor Red }} else {{ Write-Host 'Done. You can close this window.' -ForegroundColor Green }}; Read-Host 'Press Enter to close'\"";
        try
        {
            var p = Process.Start(new ProcessStartInfo("powershell.exe", cmd) { WorkingDirectory = root, UseShellExecute = true });
            p.EnableRaisingEvents = true;
            p.Exited += (_, _) => BeginInvoke(() => RefreshGames());
        }
        catch (Exception ex) { MessageBox.Show(this, ex.Message, "Could not start the setup"); }
    }
    static Panel Clear() => new() { BackColor = Color.Transparent };

    // ------------------------------------------------------------------ games
    Panel BuildGamesPage()
    {
        var page = Clear();
        var grid = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, RowCount = 2, BackColor = Color.Transparent };
        grid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50)); grid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50));
        grid.RowStyles.Add(new RowStyle(SizeType.Percent, 50)); grid.RowStyles.Add(new RowStyle(SizeType.Percent, 50));
        foreach (var g in Games) { var c = GameCard(g); c.Dock = DockStyle.Fill; c.Margin = new Padding(6); grid.Controls.Add(c); }
        page.Controls.Add(grid);
        return page;
    }

    Control GameCard(GameInfo g)
    {
        string exe = P("build", $"denpa{g.Number}.exe"), data = P("extracted", g.Number.ToString()), rom = RomPath(g);
        bool hasRom = rom != null, built = File.Exists(exe) && Directory.Exists(data);
        bool ready = g.Playable && hasRom && built;
        string status = !g.Playable ? "Not playable yet" : ready ? "Ready to play" : !hasRom ? "Choose your game file" : "Needs setup";
        Color accent = Theme.GameAccent[g.Number - 1];
        var card = new CardPanel { Accent = accent, Band = 10 };
        var logo = BannerArt.Logo(root, g.Number);
        var art = new Panel { BackColor = Color.Transparent, Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right };
        art.Paint += (_, e) =>
        {
            var gr = e.Graphics; Theme.Smooth(gr);
            if (logo != null)
            {
                float s = Math.Min(art.Width / (float)logo.Width, art.Height / (float)logo.Height);
                float w = logo.Width * s, h = logo.Height * s;
                gr.DrawImage(logo, (art.Width - w) / 2, (art.Height - h) / 2, w, h);
            }
            else
            {
                using var f = new Font(Theme.Display, 20f);
                Theme.RainbowText(gr, g.Title, f, new PointF(10, art.Height / 2f - 22), g.Number);
            }
        };
        var dot = new Panel { BackColor = Color.Transparent, Size = new Size(260, 26) };
        dot.Paint += (_, e) =>
        {
            var gr = e.Graphics; Theme.Smooth(gr);
            using (var b = new SolidBrush(ready ? Theme.Rainbow[3] : Color.FromArgb(235, 90, 80))) gr.FillEllipse(b, 2, 7, 12, 12);
            using var f = new Font(Theme.Body, 9.5f);
            using var tb = new SolidBrush(Theme.Ink);
            gr.DrawString($"Game {g.Number} · {status}", f, tb, 20, 3);
        };
        var play = new PillButton { Text = "PLAY", Base = accent, Enabled = ready, Size = new Size(140, 52) };
        play.Click += (_, _) =>
        {
            try { Process.Start(new ProcessStartInfo(exe) { WorkingDirectory = root, UseShellExecute = false, ArgumentList = { Path.Combine("extracted", g.Number.ToString()), rom } }); }
            catch (Exception ex) { MessageBox.Show(this, ex.Message, "Could not start the game"); }
        };
        PillButton Small(string text, Action a) { var b = new PillButton { Text = text, Small = true, Base = Color.FromArgb(120, 150, 200), Size = new Size(66, 34) }; b.Click += (_, _) => a(); return b; }
        var file = Small("ROM…", () => ChooseRom(g));
        var setup = new PillButton { Text = "Set up", Small = true, Base = Color.FromArgb(70, 170, 90), Size = new Size(78, 34), Visible = g.Playable && hasRom && !built };
        setup.Click += (_, _) => SetUpGame(g, rom);
        var saves = Small("Saves", () => OpenFolder(P("saves", g.Number.ToString())));
        var states = Small("States", () => OpenFolder(P("states", g.Number.ToString())));
        var cheats = Small("Cheats", () =>
        {
            var f = P("cheats", $"{g.Number}.txt");
            if (!File.Exists(f)) { Directory.CreateDirectory(P("cheats")); File.WriteAllText(f, "; Cheats in Gateway / Action Replay format:\r\n;   [Name]\r\n;   XXXXXXXX YYYYYYYY\r\n"); }
            Process.Start(new ProcessStartInfo("notepad.exe", $"\"{f}\""));
        });
        card.Controls.AddRange(new Control[] { art, dot, play, file, saves, states, cheats, setup });
        card.Resize += (_, _) =>
        {
            int w = card.Width, h = card.Height;
            art.SetBounds(22, 22, w - 44, h - 112);
            dot.Location = new Point(20, h - 86);
            play.Location = new Point(20, h - 64);
            cheats.Location = new Point(w - 22 - 66, h - 56); states.Location = new Point(cheats.Left - 72, h - 56); saves.Location = new Point(states.Left - 72, h - 56); file.Location = new Point(saves.Left - 72, h - 56);
            setup.Location = new Point(w - 22 - 78, h - 90);
            art.Invalidate();
        };
        return card;
    }

    static void OpenFolder(string dir) { Directory.CreateDirectory(dir); Process.Start(new ProcessStartInfo("explorer.exe", $"\"{dir}\"")); }

    // ------------------------------------------------------------------ Denpa Men editor + library
    readonly ListBox library = new() { IntegralHeight = false, BorderStyle = BorderStyle.None, DrawMode = DrawMode.OwnerDrawFixed, ItemHeight = 34 };
    readonly ComboBox gamePick = new() { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, Width = 230 };
    readonly TextBox nameBox = new() { MaxLength = 12, Width = 230, BorderStyle = BorderStyle.FixedSingle };
    readonly Dictionary<string, ComboBox> pick = new();
    readonly Label status = new() { AutoSize = false, Height = 40, ForeColor = Theme.Ink, BackColor = Color.Transparent };
    readonly DenpaPreview preview = new();
    readonly Label previewName = new() { TextAlign = ContentAlignment.MiddleCenter, BackColor = Color.Transparent };
    string currentFile;
    bool showing;

    Panel BuildDenpaPage()
    {
        var page = Clear();
        // library card
        var lib = new CardPanel { Accent = Theme.Rainbow[5], Band = 10 };
        var libTitle = new Label { Text = "My Denpa Men", Font = new Font(Theme.Display, 14f), BackColor = Color.Transparent, AutoSize = true, Location = new Point(20, 22) };
        library.DrawItem += DrawLibraryItem;
        PillButton Btn(string t, Color c, int w) => new() { Text = t, Small = true, Base = c, Size = new Size(w, 36) };
        var bNew = Btn("New", Theme.Rainbow[3], 66); var bRand = Btn("Random", Theme.Rainbow[1], 84); var bDel = Btn("Delete", Color.FromArgb(225, 85, 85), 72);
        lib.Controls.AddRange(new Control[] { libTitle, library, bNew, bRand, bDel });
        lib.Resize += (_, _) =>
        {
            library.SetBounds(20, 58, lib.Width - 40, lib.Height - 122);
            bNew.Location = new Point(20, lib.Height - 58); bRand.Location = new Point(92, lib.Height - 58); bDel.Location = new Point(182, lib.Height - 58);
        };

        // preview card
        var view = new CardPanel { Accent = Theme.Rainbow[0], Band = 10 };
        previewName.Font = new Font(Theme.Display, 16f);
        view.Controls.AddRange(new Control[] { preview, previewName });
        view.Resize += (_, _) => { preview.SetBounds(20, 30, view.Width - 40, view.Height - 110); previewName.SetBounds(10, view.Height - 76, view.Width - 20, 40); };

        // traits card
        var traits = new CardPanel { Accent = Theme.Rainbow[3], Band = 10 };
        var grid = new TableLayoutPanel { ColumnCount = 2, BackColor = Color.Transparent, AutoSize = true, Location = new Point(20, 24) };
        grid.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 100)); grid.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 240));
        void Row(string label, Control c) { grid.Controls.Add(new Label { Text = label, AutoSize = true, BackColor = Color.Transparent, Anchor = AnchorStyles.Left, Margin = new Padding(3, 5, 3, 1) }); c.Margin = new Padding(3, 1, 3, 1); grid.Controls.Add(c); }
        foreach (var g in Games) gamePick.Items.Add($"Game {g.Number}: {g.Title}");
        gamePick.SelectedIndex = 0;
        Row("For game", gamePick);
        Row("Name", nameBox);
        void Pick(string key, string label, string[] items)
        {
            var cb = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, Width = 230 }; cb.Items.AddRange(items); cb.SelectedIndex = 0;
            if (ThumbTraits.Contains(key) && DenpaArt.Available(root))
            {
                cb.DrawMode = DrawMode.OwnerDrawFixed; cb.ItemHeight = 24; cb.DropDownHeight = 420;
                cb.DrawItem += (_, e) => DrawTraitItem(cb, key, e);
            }
            cb.SelectedIndexChanged += (_, _) => UpdatePreview();
            pick[key] = cb; Row(label, cb);
        }
        Pick("color", "Body colour", Traits.Colors);
        Pick("antenna", "Antenna", Traits.Antennas);
        Pick("head", "Head", Traits.Heads);
        Pick("facehair", "Face / hair", Traits.FaceHair);
        Pick("haircolor", "Hair colour", Traits.HairColors);
        pick["haircolor"].SelectedIndexChanged += (_, _) => pick["facehair"].Invalidate();
        Pick("facecolor", "Skin tone", Traits.FaceColors);
        Pick("eyes", "Eyes", Traits.Numbered("Eyes", 32));
        Pick("eyebrows", "Eyebrows", Traits.Numbered("Eyebrows", 8));
        Pick("nose", "Nose", Traits.Numbered("Nose", 16));
        Pick("mouth", "Mouth", Traits.Numbered("Mouth", 32));
        Pick("cheeks", "Cheeks", Traits.Cheeks);
        Pick("glasses", "Glasses", Traits.Glasses);
        nameBox.TextChanged += (_, _) => UpdatePreview();
        var bSave = new PillButton { Text = "Save", Base = Theme.Rainbow[4], Size = new Size(120, 48) };
        var bSend = new PillButton { Text = "Send to game", Base = Theme.Rainbow[1], Size = new Size(190, 48) };
        traits.Controls.AddRange(new Control[] { grid, bSave, bSend, status });
        traits.Resize += (_, _) =>
        {
            bSave.Location = new Point(22, traits.Height - 112); bSend.Location = new Point(150, traits.Height - 112);
            status.SetBounds(22, traits.Height - 58, traits.Width - 44, 44);
        };
        var tip = new ToolTip();
        tip.SetToolTip(bSend, "Puts this Denpa Man in the game's inbox. In the game window: Denpa Men > Import from launcher, then save in the game.");

        page.Controls.AddRange(new Control[] { lib, view, traits });
        page.Resize += (_, _) =>
        {
            int h = page.Height, w = page.Width, lw = 270, tw = 380;
            lib.SetBounds(0, 0, lw, h); traits.SetBounds(w - tw, 0, tw, h); view.SetBounds(lw + 6, 0, w - lw - tw - 12, h);
        };

        bNew.Click += (_, _) => { currentFile = null; library.ClearSelected(); Show(new Denpa { Name = "Denpa", Game = GameNumber() }); };
        bRand.Click += (_, _) => { currentFile = null; library.ClearSelected(); Show(RandomDenpa()); };
        bDel.Click += (_, _) => DeleteSelected();
        bSave.Click += (_, _) => SaveCurrent();
        bSend.Click += (_, _) => SendCurrent();
        library.SelectedIndexChanged += (_, _) => { if (library.SelectedItem is LibItem li) { currentFile = li.File; Show(Denpa.Parse(File.ReadAllText(li.File))); } };
        RefreshLibrary();
        Show(new Denpa { Name = "Bill", Color = 3, Antenna = 2, Eyes = 22, Nose = 1, Mouth = 19, Eyebrows = 7, Glasses = 4, FaceColor = 5, FaceHair = 0, Head = 12 });   // looks like game 1's hero
        return page;
    }

    static readonly HashSet<string> ThumbTraits = new() { "antenna", "facehair", "eyes", "eyebrows", "nose", "mouth", "cheeks", "glasses" };
    readonly Dictionary<(string, int, int), Bitmap> thumbs = new();
    void DrawTraitItem(ComboBox cb, string key, DrawItemEventArgs e)
    {
        var g = e.Graphics; Theme.Smooth(g);
        bool sel = (e.State & DrawItemState.Selected) != 0 && (e.State & DrawItemState.ComboBoxEdit) == 0;
        using (var b = new SolidBrush(sel ? Color.FromArgb(205, 230, 255) : Color.White)) g.FillRectangle(b, e.Bounds);
        if (e.Index < 0) return;
        int hairIdx = key == "facehair" ? pick["haircolor"].SelectedIndex : 0;
        if (!thumbs.TryGetValue((key, e.Index, hairIdx), out var img))
            thumbs[(key, e.Index, hairIdx)] = img = DenpaArt.Thumb(root, key, e.Index, DenpaPreview.HairColor(hairIdx));
        int x = e.Bounds.X + 4;
        if (img != null)
        {
            float sc = Math.Min(44f / img.Width, (e.Bounds.Height - 2f) / img.Height);
            var r = new RectangleF(x + (44 - img.Width * sc) / 2, e.Bounds.Y + (e.Bounds.Height - img.Height * sc) / 2, img.Width * sc, img.Height * sc);
            using (var bg = new SolidBrush(Color.FromArgb(255, 236, 220))) g.FillRectangle(bg, x, e.Bounds.Y + 1, 44, e.Bounds.Height - 2);
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.HighQualityBicubic;
            g.DrawImage(img, r);
        }
        using var tb = new SolidBrush(Theme.Ink);
        using var sf = new StringFormat { LineAlignment = StringAlignment.Center };
        g.DrawString(cb.Items[e.Index].ToString(), cb.Font, tb, new RectangleF(x + 52, e.Bounds.Y, e.Bounds.Width - 56, e.Bounds.Height), sf);
    }

    void DrawLibraryItem(object sender, DrawItemEventArgs e)
    {
        var g = e.Graphics; Theme.Smooth(g);
        bool sel = (e.State & DrawItemState.Selected) != 0;
        using (var b = new SolidBrush(sel ? Color.FromArgb(220, 238, 255) : Color.White)) g.FillRectangle(b, e.Bounds);
        if (e.Index < 0 || library.Items[e.Index] is not LibItem li) return;
        var (ca, cb) = DenpaPreview.Body(li.Color);
        var r = new Rectangle(e.Bounds.X + 6, e.Bounds.Y + 6, 22, 22);
        using (var b = new SolidBrush(ca)) g.FillPie(b, r, 90, 180);
        using (var b = new SolidBrush(cb)) g.FillPie(b, r, 270, 180);
        using (var p = new Pen(Theme.Ink, 2)) g.DrawEllipse(p, r);
        using var f = new Font(Theme.Body, 10f); using var tb = new SolidBrush(Theme.Ink); using var gb = new SolidBrush(Color.FromArgb(130, 140, 160));
        g.DrawString(li.Name, f, tb, e.Bounds.X + 36, e.Bounds.Y + 7);
        using var sf = new StringFormat { Alignment = StringAlignment.Far };
        g.DrawString($"Game {li.Game}", Font, gb, new RectangleF(e.Bounds.X, e.Bounds.Y + 9, e.Bounds.Width - 6, 20), sf);
    }

    void UpdatePreview()
    {
        if (showing) return;
        preview.Model = Current(); preview.Invalidate();
        previewName.Text = preview.Model.Name; previewName.ForeColor = Theme.Ink;
    }

    record LibItem(string File, string Name, int Game, int Color) { public override string ToString() => Name; }
    int GameNumber() => gamePick.SelectedIndex + 1;
    string LibraryDir => P("denpa", "library");

    void RefreshLibrary(string select = null)
    {
        Directory.CreateDirectory(LibraryDir);
        library.BeginUpdate(); library.Items.Clear();
        foreach (var f in Directory.GetFiles(LibraryDir, "*.denpa").OrderBy(f => f))
        {
            var d = Denpa.Parse(File.ReadAllText(f));
            var item = new LibItem(f, d.Name, d.Game, d.Color);
            library.Items.Add(item);
            if (select != null && string.Equals(f, select, StringComparison.OrdinalIgnoreCase)) library.SelectedItem = item;
        }
        library.EndUpdate();
    }

    void Show(Denpa d)
    {
        showing = true;
        nameBox.Text = d.Name; gamePick.SelectedIndex = Math.Clamp(d.Game - 1, 0, Games.Length - 1);
        void S(string k, int v) { var cb = pick[k]; cb.SelectedIndex = Math.Clamp(v, 0, cb.Items.Count - 1); }
        S("color", d.Color); S("antenna", d.Antenna); S("head", d.Head); S("facehair", d.FaceHair); S("haircolor", d.HairColor);
        S("facecolor", d.FaceColor); S("eyes", d.Eyes); S("eyebrows", d.Eyebrows); S("nose", d.Nose); S("mouth", d.Mouth);
        S("cheeks", d.Cheeks); S("glasses", d.Glasses);
        status.Text = "";
        showing = false; UpdatePreview();
    }

    Denpa Current() => new()
    {
        Name = string.IsNullOrWhiteSpace(nameBox.Text) ? "Denpa" : nameBox.Text.Trim(), Game = GameNumber(),
        Color = pick["color"].SelectedIndex, Antenna = pick["antenna"].SelectedIndex, Head = pick["head"].SelectedIndex,
        FaceHair = pick["facehair"].SelectedIndex, HairColor = pick["haircolor"].SelectedIndex, FaceColor = pick["facecolor"].SelectedIndex,
        Eyes = pick["eyes"].SelectedIndex, Eyebrows = pick["eyebrows"].SelectedIndex, Nose = pick["nose"].SelectedIndex,
        Mouth = pick["mouth"].SelectedIndex, Cheeks = pick["cheeks"].SelectedIndex, Glasses = pick["glasses"].SelectedIndex,
    };

    static Denpa RandomDenpa()
    {
        var r = Random.Shared;
        string[] names = { "Aric", "Bea", "Cosmo", "Dot", "Echo", "Fizz", "Gale", "Hertz", "Ion", "Juno", "Kilo", "Lumen", "Mica", "Nova", "Ohm", "Pixel", "Quark", "Ray", "Sonic", "Tesla", "Uno", "Volt", "Watt", "Zeta" };
        return new Denpa
        {
            Name = names[r.Next(names.Length)], Color = r.Next(Traits.Colors.Length), Antenna = r.Next(Traits.Antennas.Length), Head = r.Next(24),
            FaceHair = r.Next(32), HairColor = r.Next(12), FaceColor = r.Next(6), Eyes = r.Next(32), Eyebrows = r.Next(8), Nose = r.Next(16),
            Mouth = r.Next(32), Cheeks = r.Next(8), Glasses = r.Next(4) == 0 ? r.Next(16) : 0,
        };
    }

    static string SafeFileName(string s) => string.Concat(s.Select(ch => Path.GetInvalidFileNameChars().Contains(ch) ? '_' : ch));

    void SaveCurrent()
    {
        var d = Current();
        Directory.CreateDirectory(LibraryDir);
        string file = currentFile;
        if (file == null)
        {
            string stem = SafeFileName(d.Name); file = Path.Combine(LibraryDir, stem + ".denpa");
            for (int i = 2; File.Exists(file); i++) file = Path.Combine(LibraryDir, $"{stem} {i}.denpa");
        }
        File.WriteAllText(file, d.Serialize());
        currentFile = file; RefreshLibrary(file);
        status.Text = $"Saved {d.Name}.";
    }

    void DeleteSelected()
    {
        if (library.SelectedItem is not LibItem li) return;
        if (MessageBox.Show(this, $"Delete {li.Name} from your Denpa Men? This cannot be undone.", "Delete", MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
        File.Delete(li.File); currentFile = null; RefreshLibrary(); status.Text = "Deleted.";
    }

    void SendCurrent()
    {
        var d = Current();
        var g = Games[d.Game - 1];
        if (!g.ImportSupported) { MessageBox.Show(this, $"Sending Denpa Men to game {g.Number} is not available yet. Only game 1 can import for now.", "Not available yet"); return; }
        string inbox = P("denpa", "inbox", g.Number.ToString());
        Directory.CreateDirectory(inbox);
        string file = Path.Combine(inbox, SafeFileName(d.Name) + "-" + DateTime.Now.ToString("yyyyMMddHHmmss") + ".denpa");
        File.WriteAllText(file, d.Serialize());
        int waiting = Directory.GetFiles(inbox, "*.denpa").Length;
        status.Text = $"{d.Name} is waiting in game {g.Number}'s inbox ({waiting} waiting). In the game: Denpa Men > Import from launcher.";
    }
}
