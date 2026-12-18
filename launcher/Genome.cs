// Denpa Man appearance/antenna "genome": the 20 bytes the games store per Denpa Man (bytes 6..25 of the classic
// Denpa Men QR record). Each trait is written with the representative values the game interprets as that choice.
namespace DenpaLauncher;

public static class Traits
{
    public static readonly string[] Colors = { "Black", "White", "Red", "Blue", "Cyan", "Orange", "Green", "Red/Blue", "Red/Cyan", "Red/Orange", "Red/Green", "Red/White", "Blue/Cyan", "Blue/Orange", "Blue/Green", "Blue/White", "Cyan/Orange", "Cyan/Green", "Cyan/White", "Orange/Green", "Orange/White", "Green/White" };
    public static readonly string[] Antennas = { "No antenna", "Recovery (single)", "Revival (single)", "Cure: Poison", "Cure: Burn", "Cure: Paralysis", "Cure: Frozen", "Attack: Fire", "Attack: Water", "Attack: Ice", "Attack: Earth", "Attack: Wind", "Attack: Light", "Recovery (all)", "Revival (all)", "Bonus: Always treasure", "Bonus: Double gold", "Buff: Invincible", "Debuff: Fatal", "Attack: Fire (all)", "Attack: Water (all)", "Attack: Ice (all)", "Attack: Earth (all)", "Attack: Wind (all)", "Attack: Light (all)", "Cure: Sleep", "Cure: Blind", "Buff: Excitement", "Buff: Attack (all)", "Buff: Defense (all)", "Buff: Speed (all)", "Buff: Evasion (all)", "Debuff: Attack (all)", "Debuff: Defense (all)", "Debuff: Speed (all)", "Buff: Attack", "Buff: Defense", "Buff: Speed", "Buff: Evasion", "Debuff: Poison", "Debuff: Sleep", "Debuff: Paralysis", "Debuff: Blind", "Debuff: Attack", "Debuff: Defense", "Debuff: Speed" };
    public static readonly string[] HairColors = { "Grey", "White", "Brown", "Tan", "Maroon", "Yellow", "Blue", "Green", "Purple", "Pink", "Orange", "Red" };
    public static readonly string[] FaceColors = { "Fair", "Rosy", "Light yellow", "Tan", "Bronze", "Brown" };
    public static readonly string[] Cheeks = { "None", "Small", "Spiral", "Freckles", "Large", "Round", "Whiskers 1", "Whiskers 2" };
    public static readonly string[] Glasses = { "None", "Green glasses", "Pink glasses", "Sunglasses", "Yellow glasses", "Orange glasses", "Hero mask 1", "Brown glasses", "Blue glasses", "Hero mask 2", "Normal glasses", "Hero mask 3", "Goggles", "Bug eyes", "Alien eyes", "Heart glasses" };
    public static string[] Numbered(string what, int n) => Enumerable.Range(1, n).Select(i => $"{what} {i}").ToArray();
    public static readonly string[] Heads = Enumerable.Range(0, 24).Select(i => i < 11 ? $"Head A{i + 1}" : i < 18 ? $"Head B{i - 10}" : $"Head C{i - 17}").ToArray();
    public static readonly string[] FaceHair = Enumerable.Range(0, 32).Select(i => i < 9 ? $"Face shape {i + 1}" : $"Hair style {i - 8}").ToArray();
}

public class Denpa
{
    public string Name = "Denpa";
    public int Game = 1;
    public int Color, Antenna, Head, FaceHair, HairColor, Eyes, Eyebrows, Nose, FaceColor, Mouth, Cheeks, Glasses;

    // QR record bit fields: byte, first bit, bit count (little-endian across bytes)
    static readonly (int b, int bit, int n) Antenna1 = (8, 0, 6), Antenna2 = (19, 6, 7), Color1 = (9, 3, 5), Color2 = (18, 0, 7),
        Head1 = (10, 0, 5), Head2 = (18, 7, 7), Face1 = (10, 5, 6), Face2 = (20, 5, 7), FaceCol1 = (11, 3, 2), FaceCol2 = (24, 0, 5),
        HairCol = (12, 0, 5), EyesF = (12, 5, 5), NoseF = (13, 3, 4), MouthF = (14, 0, 6), BrowsF = (14, 6, 3),
        Cheeks1 = (15, 3, 5), Cheeks2 = (22, 0, 7), Glasses1 = (16, 0, 5), Glasses2 = (23, 0, 6);

    static void Write(byte[] qr, (int b, int bit, int n) f, int value)
    {
        int bit = f.b * 8 + f.bit;
        for (int k = 0; k < f.n; k++, bit++)
        {
            int idx = bit >> 3, sh = bit & 7;
            if (((value >> k) & 1) != 0) qr[idx] |= (byte)(1 << sh); else qr[idx] &= (byte)~(1 << sh);
        }
    }

    public byte[] Genome()
    {
        var qr = new byte[32];
        // colour (attack antennas tie the element to the colour, as the games do)
        int c = Color;
        if (c <= 6)
        {
            int a = Antenna;
            if ((a >= 7 && a <= 12) || (a >= 19 && a <= 24))
            {
                int[][] remap = { new[] { 6, 1, 0, 2, 3, 4, 5 }, new[] { 6, 1, 2, 0, 3, 4, 5 }, new[] { 6, 1, 2, 3, 0, 4, 5 }, new[] { 6, 1, 2, 3, 4, 0, 5 }, new[] { 6, 1, 2, 3, 4, 5, 0 }, new[] { 6, 0, 1, 2, 3, 4, 5 } };
                c = remap[a > 12 ? a - 19 : a - 7][c];
            }
            Write(qr, Color1, c == 0 ? 0 : c - 1); Write(qr, Color2, c == 0 ? 0 : 40);
        }
        else { Write(qr, Color1, c - 7); Write(qr, Color2, 95); }
        // antenna
        if (Antenna >= 1 && Antenna <= 12) { Write(qr, Antenna1, Antenna - 1); Write(qr, Antenna2, 70); }
        else if (Antenna >= 13 && Antenna <= 24) { Write(qr, Antenna1, Antenna - 13); Write(qr, Antenna2, 90); }
        else if (Antenna >= 25) { Write(qr, Antenna1, Antenna - 25); Write(qr, Antenna2, 93); }
        // head
        if (Head <= 10) { Write(qr, Head1, Head); Write(qr, Head2, 0); }
        else if (Head <= 17) { Write(qr, Head1, Head - 11); Write(qr, Head2, 80); }
        else { Write(qr, Head1, Head - 18); Write(qr, Head2, 95); }
        if (FaceHair < 9) { Write(qr, Face1, FaceHair); Write(qr, Face2, 0); } else { Write(qr, Face1, FaceHair - 9); Write(qr, Face2, 90); }
        if (FaceColor < 2) { Write(qr, FaceCol1, FaceColor); Write(qr, FaceCol2, 12); } else { Write(qr, FaceCol1, FaceColor - 2); Write(qr, FaceCol2, 0); }
        Write(qr, HairCol, HairColor); Write(qr, EyesF, Eyes); Write(qr, NoseF, Nose); Write(qr, MouthF, Mouth); Write(qr, BrowsF, Eyebrows);
        if (Cheeks < 1) { Write(qr, Cheeks1, 0); Write(qr, Cheeks2, 0); } else { Write(qr, Cheeks1, Cheeks - 1); Write(qr, Cheeks2, 90); }
        if (Glasses < 1) { Write(qr, Glasses1, 0); Write(qr, Glasses2, 0); } else { Write(qr, Glasses1, Glasses - 1); Write(qr, Glasses2, 45); }
        return qr.Skip(6).Take(20).ToArray();
    }

    // Text file: name=, game=, level=, genome= (read by the game) plus the choices (read back by the launcher)
    public string Serialize()
    {
        var g = Convert.ToHexString(Genome()).ToLowerInvariant();
        return $"name={Name}\ngame={Game}\nlevel=1\ngenome={g}\n" +
               $"color={Color}\nantenna={Antenna}\nhead={Head}\nfacehair={FaceHair}\nhaircolor={HairColor}\neyes={Eyes}\neyebrows={Eyebrows}\n" +
               $"nose={Nose}\nfacecolor={FaceColor}\nmouth={Mouth}\ncheeks={Cheeks}\nglasses={Glasses}\n";
    }
    public static Denpa Parse(string text)
    {
        var d = new Denpa();
        foreach (var line in text.Split('\n'))
        {
            int eq = line.IndexOf('='); if (eq < 0) continue;
            string k = line[..eq].Trim(), v = line[(eq + 1)..].Trim();
            int.TryParse(v, out int n);
            switch (k)
            {
                case "name": d.Name = v; break; case "game": d.Game = n; break;
                case "color": d.Color = n; break; case "antenna": d.Antenna = n; break; case "head": d.Head = n; break;
                case "facehair": d.FaceHair = n; break; case "haircolor": d.HairColor = n; break; case "eyes": d.Eyes = n; break;
                case "eyebrows": d.Eyebrows = n; break; case "nose": d.Nose = n; break; case "facecolor": d.FaceColor = n; break;
                case "mouth": d.Mouth = n; break; case "cheeks": d.Cheeks = n; break; case "glasses": d.Glasses = n; break;
            }
        }
        return d;
    }
}
