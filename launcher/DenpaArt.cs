// Real Denpa Man faces, built the way game 1 builds them: each face part is a small mesh that samples one cell of
// the game's "parts" atlas into a 64x64 face texture. The meshes are the game's own layout (recorded from the
// running game and read from denpa\art\facemesh.txt; not part of the source); the atlas pictures
// themselves are read from the player's extracted game files at runtime.
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
namespace DenpaLauncher;

public static class DenpaArt
{
    static Bitmap parts, antennas;
    static bool loaded;
    public static bool Available(string root) { Load(root); return parts != null; }
    static void Load(string root)
    {
        if (loaded) return; loaded = true;
        parts = BannerArt.PartsAtlas(root); antennas = BannerArt.AntennaAtlas(root); LoadMesh(root);
    }

    // Per part: triangles as (x, y, u, v) with x, y in the 64x64 face texture (top-left origin), u, v relative to the
    // part's atlas cell. The layout is the game's own, so it is not stored in the source: it is read from
    // denpa\\art\\facemesh.txt (made locally from the player's game; see NOTES.md, "Denpa Man faces").
    static Dictionary<string, float[]> Mesh = new();
    static void LoadMesh(string root)
    {
        var file = Path.Combine(root, "denpa", "art", "facemesh.txt");
        if (!File.Exists(file)) return;
        foreach (var line in File.ReadAllLines(file))
        {
            var p = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (p.Length > 1) Mesh[p[0]] = p.Skip(1).Select(x => float.Parse(x, System.Globalization.CultureInfo.InvariantCulture)).ToArray();
        }
    }

    // Atlas cell (top-left) for each trait value; trait numbers are the designer's list positions.
    public static Point EyesCell(int e) => new(e < 16 ? 0 : 32, (e % 16) * 32);
    public static Point MouthCell(int m) => new(m < 16 ? 96 : 160, (m % 16) * 32);       // 64 wide
    public static Point NoseCell(int n) => new(224, n * 32);
    public static Point BrowCell(int b) => new(256, b * 32);
    public static Point CheekCell(int c) => new(288, c * 32);
    public static Point GlassesCell(int g) => new(g < 8 ? 320 : 352, (g % 8) * 32);
    public static Point HairCell(int faceHair)                                              // 64x64
    {
        if (faceHair < 9) return new(320, 448);
        int h = faceHair - 9;
        return h < 8 ? new(384, h * 64) : h < 16 ? new(448, (h - 8) * 64) : h < 20 ? new(256, 256 + (h - 16) * 64) : new(320, 256 + (h - 20) * 64);
    }
    // Antennas whose model shows an icon from the antenna atlas (64x64 cells); the others are drawn as a coloured tip.
    static readonly Dictionary<int, Point> AntennaIcon = new()
    {
        [1] = new(0, 128), [2] = new(0, 192), [5] = new(0, 256), [6] = new(0, 320), [7] = new(64, 0), [13] = new(0, 128),
        [17] = new(0, 384), [36] = new(0, 448), [38] = new(64, 256), [41] = new(64, 128), [42] = new(64, 448),
    };
    public static Bitmap AntennaIconFor(string root, int antenna)
    {
        Load(root);
        if (antennas == null || !AntennaIcon.TryGetValue(antenna, out var c)) return null;
        return antennas.Clone(new Rectangle(c, new Size(64, 64)), PixelFormat.Format32bppArgb);
    }

    static ImageAttributes Tint(Color c)
    {
        var a = new ImageAttributes();
        a.SetColorMatrix(new ColorMatrix(new[] { new[] { c.R / 255f, 0, 0, 0, 0 }, new[] { 0, c.G / 255f, 0, 0, 0 }, new[] { 0, 0, c.B / 255f, 0, 0 }, new float[] { 0, 0, 0, 1, 0 }, new float[] { 0, 0, 0, 0, 1 } }));
        return a;
    }

    // Draws one part's mesh with the given atlas cell into g (already set up in face-texture coordinates).
    static void DrawPart(Graphics g, Bitmap atlas, float[] m, Point cell, ImageAttributes attr = null)
    {
        for (int t = 0; t + 12 <= m.Length; t += 12)
        {
            var d = new PointF[3]; var s = new PointF[3];
            for (int k = 0; k < 3; k++) { d[k] = new PointF(m[t + k * 4], m[t + k * 4 + 1]); s[k] = new PointF(cell.X + m[t + k * 4 + 2], cell.Y + m[t + k * 4 + 3]); }
            // affine map atlas -> face texture from the three vertex pairs
            float det = (s[1].X - s[0].X) * (s[2].Y - s[0].Y) - (s[2].X - s[0].X) * (s[1].Y - s[0].Y);
            if (Math.Abs(det) < 1e-4f) continue;
            float ix = 1 / det;
            float a = ((d[1].X - d[0].X) * (s[2].Y - s[0].Y) - (d[2].X - d[0].X) * (s[1].Y - s[0].Y)) * ix;
            float c = ((d[2].X - d[0].X) * (s[1].X - s[0].X) - (d[1].X - d[0].X) * (s[2].X - s[0].X)) * ix;
            float b = ((d[1].Y - d[0].Y) * (s[2].Y - s[0].Y) - (d[2].Y - d[0].Y) * (s[1].Y - s[0].Y)) * ix;
            float dd = ((d[2].Y - d[0].Y) * (s[1].X - s[0].X) - (d[1].Y - d[0].Y) * (s[2].X - s[0].X)) * ix;
            float tx = d[0].X - a * s[0].X - c * s[0].Y, ty = d[0].Y - b * s[0].X - dd * s[0].Y;
            var state = g.Save();
            using (var clip = new GraphicsPath()) { clip.AddPolygon(Grow(d, 0.35f)); g.SetClip(clip, CombineMode.Intersect); }
            using (var mx = new Matrix(a, b, c, dd, tx, ty)) g.MultiplyTransform(mx);
            float minx = Math.Min(s[0].X, Math.Min(s[1].X, s[2].X)) - 1, miny = Math.Min(s[0].Y, Math.Min(s[1].Y, s[2].Y)) - 1;
            float maxx = Math.Max(s[0].X, Math.Max(s[1].X, s[2].X)) + 1, maxy = Math.Max(s[0].Y, Math.Max(s[1].Y, s[2].Y)) + 1;
            var src = Rectangle.FromLTRB((int)minx, (int)miny, (int)Math.Ceiling(maxx), (int)Math.Ceiling(maxy));
            if (attr != null) g.DrawImage(atlas, src, src.X, src.Y, src.Width, src.Height, GraphicsUnit.Pixel, attr);
            else g.DrawImage(atlas, src, src, GraphicsUnit.Pixel);
            g.Restore(state);
        }
    }
    static PointF[] Grow(PointF[] p, float by)
    {
        float cx = (p[0].X + p[1].X + p[2].X) / 3, cy = (p[0].Y + p[1].Y + p[2].Y) / 3;
        return p.Select(q => { float dx = q.X - cx, dy = q.Y - cy, l = MathF.Max(0.001f, MathF.Sqrt(dx * dx + dy * dy)); return new PointF(q.X + dx / l * by, q.Y + dy / l * by); }).ToArray();
    }

    // The 64x64 face texture for a Denpa Man (transparent where the skin shows), at the given scale.
    public static Bitmap Face(string root, Denpa d, Color hair, int scale = 4)
    {
        Load(root);
        if (parts == null || Mesh.Count < 7) return null;
        var bmp = new Bitmap(64 * scale, 64 * scale, PixelFormat.Format32bppArgb);
        using var g = Graphics.FromImage(bmp);
        g.SmoothingMode = SmoothingMode.AntiAlias; g.InterpolationMode = InterpolationMode.Bilinear; g.PixelOffsetMode = PixelOffsetMode.Half;
        g.ScaleTransform(scale, scale);
        // game order: cheeks, mouth, eyebrows, nose, eyes, hair, glasses
        DrawPart(g, parts, Mesh["cheek"], CheekCell(d.Cheeks));
        DrawPart(g, parts, Mesh["mouth"], MouthCell(d.Mouth));
        DrawPart(g, parts, Mesh["brow"], BrowCell(d.Eyebrows));
        DrawPart(g, parts, Mesh["nose"], NoseCell(d.Nose));
        DrawPart(g, parts, Mesh["eyes"], EyesCell(d.Eyes));
        using (var t = Tint(hair)) DrawPart(g, parts, Mesh["hair"], HairCell(d.FaceHair), t);
        DrawPart(g, parts, Mesh["glasses"], GlassesCell(d.Glasses));
        return bmp;
    }

    // Small picture of one trait value for the drop-down lists.
    public static Bitmap Thumb(string root, string trait, int value, Color hair)
    {
        Load(root);
        Rectangle r; Bitmap src = parts; ImageAttributes attr = null;
        switch (trait)
        {
            case "eyes": r = new(EyesCell(value), new(32, 32)); break;
            case "mouth": r = new(MouthCell(value), new(64, 32)); break;
            case "nose": r = new(NoseCell(value), new(32, 32)); break;
            case "eyebrows": r = new(BrowCell(value), new(32, 32)); break;
            case "cheeks": r = new(CheekCell(value), new(32, 32)); break;
            case "glasses": r = new(GlassesCell(value), new(32, 32)); break;
            case "facehair": r = new(HairCell(value), new(64, 64)); attr = Tint(hair); break;
            case "antenna": { var ic = AntennaIconFor(root, value); return ic; }
            default: return null;
        }
        if (src == null) return null;
        var b = new Bitmap(r.Width, r.Height, PixelFormat.Format32bppArgb);
        using (var g = Graphics.FromImage(b))
        {
            if (attr != null) g.DrawImage(src, new Rectangle(0, 0, r.Width, r.Height), r.X, r.Y, r.Width, r.Height, GraphicsUnit.Pixel, attr);
            else g.DrawImage(src, new Rectangle(0, 0, r.Width, r.Height), r, GraphicsUnit.Pixel);
        }
        attr?.Dispose();
        return b;
    }
}
