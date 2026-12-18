// Game pictures for the launcher, taken at runtime from the player's own game files (the 3DS home-menu banner in
// extracted\<n>\exefs_banner): CBMD -> LZ11 -> CGFX -> the "COMMON1" ETC1A4 texture, which holds each game's logo.
// Nothing is shipped with the launcher; results are cached in denpa\art\.
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
namespace DenpaLauncher;

public static class BannerArt
{
    // Where each logo's pieces sit in its game's 512x256 COMMON1 texture, and where they go in the picture
    // (the textures also hold a "Demo" stamp and loose decorations, which are left out).
    record Part(Rectangle Src, Point At);
    static readonly Dictionary<int, (Size size, Part[] parts)> Layout = new()
    {
        [1] = (new Size(512, 158), new[] { new Part(new Rectangle(0, 96, 512, 158), new Point(0, 0)) }),
        [2] = (new Size(604, 166), new[] { new Part(new Rectangle(0, 134, 512, 120), new Point(0, 0)), new Part(new Rectangle(205, 32, 84, 100), new Point(516, 8)), new Part(new Rectangle(290, 8, 222, 36), new Point(290, 126)) }),
        [3] = (new Size(512, 166), new[] { new Part(new Rectangle(0, 86, 512, 166), new Point(0, 0)) }),
        [4] = (new Size(512, 184), new[] { new Part(new Rectangle(0, 10, 512, 84), new Point(0, 0)), new Part(new Rectangle(0, 110, 176, 90), new Point(168, 92)) }),
    };
    public static readonly Rectangle Bolts = new(0, 0, 224, 92);      // the lightning bolts in game 1's texture

    public static Bitmap Logo(string root, int game) => Cached(root, $"logo{game}.png", () =>
    {
        using var tex = Texture(root, game, "COMMON1"); if (tex == null) return null;
        var (size, parts) = Layout[game];
        var bmp = new Bitmap(size.Width, size.Height, PixelFormat.Format32bppArgb);
        using var g = Graphics.FromImage(bmp);
        foreach (var p in parts) g.DrawImage(tex, new Rectangle(p.At, p.Src.Size), p.Src, GraphicsUnit.Pixel);
        return bmp;
    });

    public static Bitmap BoltArt(string root) => Cached(root, "bolts.png", () =>
    {
        using var tex = Texture(root, 1, "COMMON1"); return tex?.Clone(Bolts, PixelFormat.Format32bppArgb);
    });

    static Bitmap Cached(string root, string name, Func<Bitmap> make)
    {
        string file = Path.Combine(root, "denpa", "art", name);
        try
        {
            if (File.Exists(file)) using (var f = new Bitmap(file)) return new Bitmap(f);
            var b = make(); if (b == null) return null;
            Directory.CreateDirectory(Path.GetDirectoryName(file)); b.Save(file, ImageFormat.Png); return b;
        }
        catch { return null; }
    }

    static Bitmap Texture(string root, int game, string wanted)
    {
        string path = Path.Combine(root, "extracted", game.ToString(), "exefs_banner");
        if (!File.Exists(path)) return null;
        byte[] d = File.ReadAllBytes(path);
        if (d.Length < 12 || d[0] != 'C' || d[1] != 'B' || d[2] != 'M' || d[3] != 'D') return null;
        return CgfxTexture(Lz11(d, BitConverter.ToInt32(d, 8)), wanted);
    }

    // Game 1's Denpa Man part atlases (face parts, antenna icons), from the extracted RomFS scan.
    public static Bitmap PartsAtlas(string root) => Cached(root, "parts.png", () => FileTexture(root, @"extracted\1\scan\F216F48B\00_178.cgfx", "parts"));
    public static Bitmap AntennaAtlas(string root) => Cached(root, "antennas.png", () => FileTexture(root, @"extracted\1\scan\7BC0E50D\49_2d424.cgfx", "antenna_01"));
    static Bitmap FileTexture(string root, string rel, string wanted)
    {
        string path = Path.Combine(root, rel);
        return File.Exists(path) ? CgfxTexture(File.ReadAllBytes(path), wanted) : null;
    }

    static Bitmap CgfxTexture(byte[] g, string wanted)
    {
        for (int i = IndexOf(g, "TXOB"u8, 0); i >= 0; i = IndexOf(g, "TXOB"u8, i + 4))
        {
            int no = i + 8 + BitConverter.ToInt32(g, i + 8), ne = Array.IndexOf(g, (byte)0, no);
            if (ne < 0 || System.Text.Encoding.ASCII.GetString(g, no, ne - no) != wanted) continue;
            int h = BitConverter.ToInt32(g, i + 0x14), w = BitConverter.ToInt32(g, i + 0x18), fmt = BitConverter.ToInt32(g, i + 0x30);
            int size = BitConverter.ToInt32(g, i + 0x40), off = i + 0x44 + BitConverter.ToInt32(g, i + 0x44);
            if ((fmt != 12 && fmt != 13) || off + size > g.Length) return null;
            return Etc1(g, off, w, h, fmt == 13);
        }
        return null;
    }

    static int IndexOf(byte[] a, ReadOnlySpan<byte> pat, int from)
    {
        int k = a.AsSpan(from).IndexOf(pat); return k < 0 ? -1 : from + k;
    }

    static byte[] Lz11(byte[] d, int i)
    {
        int n = d[i + 1] | d[i + 2] << 8 | d[i + 3] << 16; i += 4;
        var o = new byte[n]; int p = 0;
        while (p < n)
        {
            int flags = d[i++];
            for (int b = 0; b < 8 && p < n; b++)
            {
                if ((flags & (0x80 >> b)) == 0) { o[p++] = d[i++]; continue; }
                int t = d[i] >> 4, len, disp;
                if (t == 0) { len = ((d[i] & 15) << 4 | d[i + 1] >> 4) + 0x11; disp = ((d[i + 1] & 15) << 8 | d[i + 2]) + 1; i += 3; }
                else if (t == 1) { len = ((d[i] & 15) << 12 | d[i + 1] << 4 | d[i + 2] >> 4) + 0x111; disp = ((d[i + 2] & 15) << 8 | d[i + 3]) + 1; i += 4; }
                else { len = t + 1; disp = ((d[i] & 15) << 8 | d[i + 1]) + 1; i += 2; }
                for (int k = 0; k < len && p < n; k++, p++) o[p] = o[p - disp];
            }
        }
        return o;
    }

    static readonly int[,] Mod = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
    static Bitmap Etc1(byte[] g, int off, int w, int h, bool alpha4)
    {
        var px = new int[w * h];
        int i = off;
        for (int ty = 0; ty < h; ty += 8)
            for (int tx = 0; tx < w; tx += 8)
                foreach (var (by, bx) in new[] { (0, 0), (0, 4), (4, 0), (4, 4) })
                {
                    ulong alpha = 0; if (alpha4) { alpha = BitConverter.ToUInt64(g, i); i += 8; }
                    ulong word = BitConverter.ToUInt64(g, i); i += 8;
                    uint hi = (uint)(word >> 32), lo = (uint)word;
                    bool diff = (hi >> 1 & 1) != 0, flip = (hi & 1) != 0;
                    var bas = new (int r, int g, int b)[2];
                    if (diff)
                    {
                        int r1 = (int)(hi >> 27 & 31), g1 = (int)(hi >> 19 & 31), b1 = (int)(hi >> 11 & 31);
                        int S(uint v) => v > 3 ? (int)v - 8 : (int)v;
                        int r2 = r1 + S(hi >> 24 & 7), g2 = g1 + S(hi >> 16 & 7), b2 = b1 + S(hi >> 8 & 7);
                        int E(int v) => (v << 3) | (v >> 2);
                        bas[0] = (E(r1), E(g1), E(b1)); bas[1] = (E(r2 & 31), E(g2 & 31), E(b2 & 31));
                    }
                    else
                    {
                        int E(uint v) => (int)v * 17;
                        bas[0] = (E(hi >> 28 & 15), E(hi >> 20 & 15), E(hi >> 12 & 15)); bas[1] = (E(hi >> 24 & 15), E(hi >> 16 & 15), E(hi >> 8 & 15));
                    }
                    int[] tab = { (int)(hi >> 5 & 7), (int)(hi >> 2 & 7) };
                    for (int x = 0; x < 4; x++)
                        for (int y = 0; y < 4; y++)
                        {
                            int sub = flip ? (y >= 2 ? 1 : 0) : (x >= 2 ? 1 : 0), k = x * 4 + y;
                            int m = Mod[tab[sub], lo >> k & 1]; if ((lo >> (k + 16) & 1) != 0) m = -m;
                            int a = alpha4 ? (int)(alpha >> (4 * k) & 15) * 17 : 255;
                            int C(int v) => Math.Clamp(v + m, 0, 255);
                            px[(ty + by + y) * w + tx + bx + x] = a << 24 | C(bas[sub].r) << 16 | C(bas[sub].g) << 8 | C(bas[sub].b);
                        }
                }
        var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb);
        var bd = bmp.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
        for (int y = 0; y < h; y++) Marshal.Copy(px, y * w, bd.Scan0 + y * bd.Stride, w);
        bmp.UnlockBits(bd);
        return bmp;
    }
}
