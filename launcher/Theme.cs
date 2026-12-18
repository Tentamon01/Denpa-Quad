// Look and feel: bright sky, radio-wave rings, rainbow letters and chunky rounded buttons, in the spirit of the
// Denpa Men games. All drawing is done here with GDI+; no game art is stored in the launcher.
using System.Drawing.Drawing2D;
using System.Drawing.Text;
namespace DenpaLauncher;

public static class Theme
{
    // The six Denpa colours (as in the logos): red, orange, yellow, green, cyan, blue
    public static readonly Color[] Rainbow = { Color.FromArgb(240, 70, 60), Color.FromArgb(255, 150, 30), Color.FromArgb(250, 210, 40), Color.FromArgb(110, 200, 60), Color.FromArgb(40, 190, 220), Color.FromArgb(60, 120, 230) };
    public static readonly Color Ink = Color.FromArgb(52, 44, 70);            // dark purple-grey text
    public static readonly Color SkyTop = Color.FromArgb(120, 205, 250), SkyBottom = Color.FromArgb(232, 248, 255);
    public static readonly Color Card = Color.FromArgb(250, 255, 255, 255);
    public static readonly Color[] GameAccent = { Color.FromArgb(255, 140, 30), Color.FromArgb(90, 190, 60), Color.FromArgb(70, 140, 235), Color.FromArgb(235, 80, 150) };
    public static readonly Color[] BodyColors = { Color.FromArgb(60, 60, 66), Color.FromArgb(245, 245, 245), Color.FromArgb(230, 60, 50), Color.FromArgb(50, 100, 220), Color.FromArgb(100, 210, 235), Color.FromArgb(250, 150, 40), Color.FromArgb(80, 190, 70) };

    static readonly PrivateFontCollection none = new();
    public static FontFamily Display { get; } = Pick("Arial Rounded MT Bold", "Segoe UI Black", "Segoe UI");
    public static FontFamily Body { get; } = Pick("Segoe UI Semibold", "Segoe UI");
    static FontFamily Pick(params string[] names)
    {
        var installed = FontFamily.Families.Select(f => f.Name).ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var n in names) if (installed.Contains(n)) return new FontFamily(n);
        return FontFamily.GenericSansSerif;
    }

    public static GraphicsPath Round(RectangleF r, float rad)
    {
        var p = new GraphicsPath(); float d = Math.Min(rad * 2, Math.Min(r.Width, r.Height));
        if (d <= 0) { p.AddRectangle(r); return p; }
        p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90); p.AddArc(r.X, r.Bottom - d, d, d, 90, 90); p.CloseFigure();
        return p;
    }
    public static void Smooth(Graphics g) { g.SmoothingMode = SmoothingMode.AntiAlias; g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit; g.InterpolationMode = InterpolationMode.HighQualityBicubic; g.PixelOffsetMode = PixelOffsetMode.HighQuality; }

    public static void Shadowed(Graphics g, RectangleF r, float rad, Color fill, float lift = 4)
    {
        for (int k = 3; k >= 1; k--)
            using (var sp = Round(new RectangleF(r.X, r.Y + lift * k / 2f, r.Width, r.Height), rad + k)) using (var sb = new SolidBrush(Color.FromArgb(18, 30, 40, 80))) g.FillPath(sb, sp);
        using var p = Round(r, rad); using var b = new SolidBrush(fill); g.FillPath(b, p);
    }

    // Rainbow text: each letter in the next Denpa colour, with a dark outline (like the logos)
    public static void RainbowText(Graphics g, string text, Font font, PointF at, int start = 0)
    {
        float x = at.X; int k = start;
        using var fmt = StringFormat.GenericTypographic;
        foreach (char ch in text)
        {
            string s = ch.ToString();
            float w = ch == ' ' ? font.Size * 0.35f : g.MeasureString(s, font, PointF.Empty, fmt).Width;
            if (ch != ' ')
            {
                using var path = new GraphicsPath();
                path.AddString(s, font.FontFamily, (int)font.Style, g.DpiY * font.SizeInPoints / 72, new PointF(x, at.Y), fmt);
                using (var pen = new Pen(Ink, font.Size * 0.22f) { LineJoin = LineJoin.Round }) g.DrawPath(pen, path);
                using (var br = new LinearGradientBrush(path.GetBounds(), ControlPaint.Light(Rainbow[k % 6], 0.35f), Rainbow[k % 6], 90f)) g.FillPath(br, path);
                k++;
            }
            x += w + font.Size * 0.06f;
        }
    }
}

// Sky with slowly pulsing radio-wave rings (the whole window background)
public class WaveBackground : Panel
{
    readonly System.Windows.Forms.Timer timer = new() { Interval = 50 };
    float phase;
    public Bitmap Bolts;
    public WaveBackground()
    {
        DoubleBuffered = true; ResizeRedraw = true;
        timer.Tick += (_, _) => { phase = (phase + 0.004f) % 1f; Invalidate(new Rectangle(0, 0, Width, 110)); };
        timer.Start();
    }
    protected override void OnPaintBackground(PaintEventArgs e)
    {
        var g = e.Graphics; Theme.Smooth(g);
        using (var b = new LinearGradientBrush(ClientRectangle, Theme.SkyTop, Theme.SkyBottom, 90f)) g.FillRectangle(b, ClientRectangle);
        // rings from an antenna in the top-right corner
        var c = new PointF(Width - 70, 58);
        for (int i = 0; i < 9; i++)
        {
            float t = (i / 9f + phase) % 1f, r = 20 + t * Math.Max(Width, Height) * 0.9f;
            int a = (int)(70 * (1 - t));
            using var pen = new Pen(Color.FromArgb(a, 255, 255, 255), 6 - t * 4);
            g.DrawEllipse(pen, c.X - r, c.Y - r, r * 2, r * 2);
        }
        // little antenna: stick + ball
        using (var pen = new Pen(Theme.Ink, 4) { StartCap = LineCap.Round }) g.DrawLine(pen, c.X, c.Y + 26, c.X, c.Y + 4);
        using (var b = new SolidBrush(Theme.Rainbow[0])) g.FillEllipse(b, c.X - 8, c.Y - 10, 16, 16);
        using (var pen = new Pen(Theme.Ink, 2.5f)) g.DrawEllipse(pen, c.X - 8, c.Y - 10, 16, 16);
        // rainbow wave line along the bottom of the header (as on the Denpa Men 3 logo)
        for (int k = 0; k < 6; k++)
        {
            var pts = new List<PointF>();
            for (int x = -10; x <= Width + 10; x += 8) pts.Add(new PointF(x, 100 + k * 3.2f + (float)Math.Sin(x / 46.0 + phase * Math.PI * 2) * 5));
            using var pen = new Pen(Color.FromArgb(200, Theme.Rainbow[k]), 3.4f);
            g.DrawCurve(pen, pts.ToArray());
        }
        if (Bolts != null) g.DrawImage(Bolts, new Rectangle(Width - 230, 30, 112, 46));
    }
    protected override void Dispose(bool disposing) { if (disposing) timer.Dispose(); base.Dispose(disposing); }
}

// Chunky rounded button with a glossy gradient and a "press" offset
public class PillButton : Control
{
    public Color Base = Theme.Rainbow[3];
    public bool Small;
    bool hover, down;
    public PillButton()
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.SupportsTransparentBackColor | ControlStyles.ResizeRedraw, true);
        BackColor = Color.Transparent; Cursor = Cursors.Hand; ForeColor = Color.White;
    }
    protected override void OnMouseEnter(EventArgs e) { hover = true; Invalidate(); base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { hover = down = false; Invalidate(); base.OnMouseLeave(e); }
    protected override void OnMouseDown(MouseEventArgs e) { down = true; Invalidate(); base.OnMouseDown(e); }
    protected override void OnMouseUp(MouseEventArgs e) { down = false; Invalidate(); base.OnMouseUp(e); }
    protected override void OnEnabledChanged(EventArgs e) { Cursor = Enabled ? Cursors.Hand : Cursors.Default; Invalidate(); base.OnEnabledChanged(e); }
    protected override void OnTextChanged(EventArgs e) { Invalidate(); base.OnTextChanged(e); }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics; Theme.Smooth(g);
        Color c = Enabled ? Base : Color.FromArgb(190, 196, 206);
        if (hover && Enabled) c = ControlPaint.Light(c, 0.25f);
        float lip = Small ? 3 : 5, press = down ? lip - 1 : 0, rad = Height / 2f;
        var body = new RectangleF(1, 1 + press, Width - 2, Height - 2 - lip);
        using (var p = Theme.Round(new RectangleF(1, 1 + lip, Width - 2, Height - 2 - lip), rad)) using (var b = new SolidBrush(ControlPaint.Dark(c, 0.15f))) g.FillPath(b, p);
        using (var p = Theme.Round(body, rad))
        {
            using (var b = new LinearGradientBrush(body, ControlPaint.Light(c, 0.45f), c, 90f)) g.FillPath(b, p);
            using (var pen = new Pen(Color.FromArgb(120, 255, 255, 255), 2)) g.DrawPath(pen, p);
        }
        using var f = new Font(Theme.Display, Small ? 9.5f : 13f, FontStyle.Regular);
        var tr = new RectangleF(body.X, body.Y + 1, body.Width, body.Height);
        using var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center };
        using (var sb = new SolidBrush(Color.FromArgb(70, 0, 0, 0))) g.DrawString(Text, f, sb, new RectangleF(tr.X, tr.Y + 1.5f, tr.Width, tr.Height), sf);
        using (var b = new SolidBrush(Enabled ? ForeColor : Color.FromArgb(245, 245, 250))) g.DrawString(Text, f, b, tr, sf);
    }
}

// White rounded card with a coloured top band
public class CardPanel : Panel
{
    public Color Accent = Theme.Rainbow[1];
    public int Band = 8;
    public CardPanel() { DoubleBuffered = true; ResizeRedraw = true; BackColor = Color.Transparent; }
    protected override void OnPaintBackground(PaintEventArgs e)
    {
        base.OnPaintBackground(e);
        var g = e.Graphics; Theme.Smooth(g);
        var r = new RectangleF(4, 2, Width - 8, Height - 10);
        Theme.Shadowed(g, r, 18, Theme.Card);
        if (Band > 0)
        {
            using var clip = Theme.Round(r, 18); g.SetClip(clip);
            using (var b = new SolidBrush(Accent)) g.FillRectangle(b, r.X, r.Y, r.Width, Band);
            g.ResetClip();
        }
    }
}

// A cute drawn Denpa Man in the chosen colours (a sketch, not game art)
public class DenpaPreview : Control
{
    public Denpa Model = new();
    public static string Root;                   // project folder, for the game's part atlases
    public static Color HairColor(int i) => Hair[Math.Clamp(i, 0, Hair.Length - 1)];
    public DenpaPreview() { SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.SupportsTransparentBackColor | ControlStyles.ResizeRedraw, true); BackColor = Color.Transparent; }
    public static (Color a, Color b) Body(int color)
    {
        if (color <= 6) return (Theme.BodyColors[color], Theme.BodyColors[color]);
        int[][] pairs = { new[] { 2, 3 }, new[] { 2, 4 }, new[] { 2, 5 }, new[] { 2, 6 }, new[] { 2, 1 }, new[] { 3, 4 }, new[] { 3, 5 }, new[] { 3, 6 }, new[] { 3, 1 }, new[] { 4, 5 }, new[] { 4, 6 }, new[] { 4, 1 }, new[] { 5, 6 }, new[] { 5, 1 }, new[] { 6, 1 } };
        var p = pairs[color - 7]; return (Theme.BodyColors[p[0]], Theme.BodyColors[p[1]]);
    }
    // hair and skin colours as the game shows them (sampled from in-game pictures)
    static readonly Color[] Hair = { Color.FromArgb(56, 52, 52), Color.FromArgb(225, 222, 205), Color.FromArgb(150, 78, 28), Color.FromArgb(200, 150, 78), Color.FromArgb(176, 52, 28), Color.FromArgb(228, 200, 30), Color.FromArgb(10, 150, 205), Color.FromArgb(55, 175, 10), Color.FromArgb(172, 125, 222), Color.FromArgb(226, 150, 175), Color.FromArgb(226, 102, 8), Color.FromArgb(200, 52, 52) };
    static readonly Color[] Skin = { Color.FromArgb(248, 216, 200), Color.FromArgb(255, 192, 168), Color.FromArgb(255, 216, 128), Color.FromArgb(232, 144, 80), Color.FromArgb(208, 104, 72), Color.FromArgb(144, 64, 40) };   // from game renders
    // Hood outline: heads 1-11 are round, 12-18 end in a teardrop tip, 19-24 carry a knob on top (as in game 1).
    static GraphicsPath HoodPath(RectangleF r, int head)
    {
        var p = new GraphicsPath { FillMode = FillMode.Winding };
        p.AddPath(Theme.Round(r, 46), false);
        if (head >= 11 && head <= 17)
        {
            var tip = new GraphicsPath();
            tip.AddBezier(r.X + 58, r.Y + 6, r.X + 78, r.Y - 4, r.X + 96, r.Y - 22, r.X + 112, r.Y - 26);
            tip.AddBezier(r.X + 112, r.Y - 26, r.X + 108, r.Y - 4, r.X + 106, r.Y + 22, r.X + 100, r.Y + 34);
            tip.CloseFigure(); p.AddPath(tip, false);
        }
        else if (head >= 18)
        {
            p.AddEllipse(r.X + r.Width / 2 - 12, r.Y - 14, 24, 22);
            p.AddRectangle(new RectangleF(r.X + r.Width / 2 - 7, r.Y - 2, 14, 10));
        }
        return p;
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics; Theme.Smooth(g);
        float s = Math.Min(Width / 160f, Height / 260f), ox = (Width - 160 * s) / 2, oy = (Height - 260 * s) / 2 + 30 * s;
        g.TranslateTransform(ox, oy); g.ScaleTransform(s, s);
        var (ca, cb) = Body(Model.Color);
        using var ink = new Pen(Theme.Ink, 3.5f) { LineJoin = LineJoin.Round };
        // shadow
        using (var b = new SolidBrush(Color.FromArgb(40, 0, 0, 0))) g.FillEllipse(b, 40, 214, 80, 12);
        // legs + body (one-piece suit, split for two-tone)
        using (var body = new GraphicsPath())
        {
            body.AddPath(Theme.Round(new RectangleF(50, 128, 60, 70), 22), false);
            body.AddPath(Theme.Round(new RectangleF(54, 180, 22, 38), 10), false);
            body.AddPath(Theme.Round(new RectangleF(84, 180, 22, 38), 10), false);
            body.AddPath(Theme.Round(new RectangleF(32, 134, 20, 48), 10), false);
            body.AddPath(Theme.Round(new RectangleF(108, 134, 20, 48), 10), false);
            body.FillMode = FillMode.Winding;
            using (var thick = new Pen(Theme.Ink, 7f) { LineJoin = LineJoin.Round }) g.DrawPath(thick, body);   // outline only on the outside
            using (var b = new SolidBrush(ca)) g.FillPath(b, body);
            if (cb != ca) { g.SetClip(new RectangleF(80, 0, 80, 230)); using (var b = new SolidBrush(cb)) g.FillPath(b, body); g.ResetClip(); }
        }
        // head: suit hood with face window
        var head = new RectangleF(26, 30, 108, 104);
        using (var hp = HoodPath(head, Model.Head))
        {
            using (var thick = new Pen(Theme.Ink, 7f) { LineJoin = LineJoin.Round }) g.DrawPath(thick, hp);
            using (var b = new SolidBrush(ca)) g.FillPath(b, hp);
            if (cb != ca) { g.SetClip(new RectangleF(80, -40, 80, 270)); using (var b = new SolidBrush(cb)) g.FillPath(b, hp); g.ResetClip(); }
        }
        var face = new RectangleF(36, 46, 88, 78);
        using (var b = new SolidBrush(Skin[Math.Clamp(Model.FaceColor, 0, 5)])) g.FillEllipse(b, face);
        // the real face, built from the game's part atlas (falls back to nothing if the game files are missing)
        using (var tex = Root == null ? null : DenpaArt.Face(Root, Model, HairColor(Model.HairColor)))
            if (tex != null)
            {
                var st = g.Save();
                using (var clip = new GraphicsPath()) { clip.AddEllipse(face); g.SetClip(clip); }
                g.InterpolationMode = InterpolationMode.HighQualityBicubic;
                g.DrawImage(tex, new RectangleF(face.X - 2, face.Y - 4, face.Width + 4, face.Width + 4));
                g.Restore(st);
            }
        g.DrawEllipse(ink, face);
        // antenna: stick plus the antenna's icon from the game (or a coloured tip for antennas without one)
        if (Model.Antenna > 0)
        {
            using (var pen = new Pen(Theme.Ink, 4) { StartCap = LineCap.Round }) g.DrawLine(pen, 80, 32, 80, 10);
            using var icon = Root == null ? null : DenpaArt.AntennaIconFor(Root, Model.Antenna);
            if (icon != null) g.DrawImage(icon, new RectangleF(58, -26, 44, 44));
            else
            {
                Color tip = Model.Antenna is >= 7 and <= 12 or >= 19 and <= 24 ? Theme.Rainbow[(Model.Antenna - 7) % 6] : Theme.Rainbow[1];
                using (var b = new SolidBrush(tip)) g.FillEllipse(b, 70, -6, 20, 20);
                g.DrawEllipse(ink, 70, -6, 20, 20);
            }
        }
    }
}
