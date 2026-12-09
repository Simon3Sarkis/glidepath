using System.IO;
using System.Text;

namespace GlidepathManager.Services;

/// <summary>
/// Shader recipes (0.6.2): glidepath_recipes.bin made from the player's own recording
/// (glidepath_pipelines.bin). The same as tools/make_recipes.py: every pipeline and root signature
/// is kept, each shader's code is replaced by its hash and a CRC-32 ('H'), and for compute pipelines
/// a constant-buffers -> root signature table ('L') is added when that holds for the whole recording.
/// No shader code is in the result, so it can be shared.
/// </summary>
public static class RecipeService
{
    public record Info(ulong ExeSize, int Pipelines, int Shaders, int RootSignatures);

    static readonly byte[] RecMagic = Encoding.ASCII.GetBytes("GPPSO001");
    static readonly byte[] RcpMagic = Encoding.ASCII.GetBytes("GPRCP001");

    static byte[] ReadShared(string path)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        var b = new byte[fs.Length];
        fs.ReadExactly(b);
        return b;
    }

    /// <summary>What a recording (GPPSO001) or a recipe file (GPRCP001) holds; null when it's neither.</summary>
    public static Info? Read(string path)
    {
        byte[] b;
        try { b = ReadShared(path); } catch { return null; }
        if (b.Length < 16) return null;
        bool rec = b.AsSpan(0, 8).SequenceEqual(RecMagic), rcp = b.AsSpan(0, 8).SequenceEqual(RcpMagic);
        if (!rec && !rcp) return null;
        int p = 0, s = 0, r = 0;
        for (int q = 16; q + 5 <= b.Length;)
        {
            char kind = (char)b[q];
            int n = BitConverter.ToInt32(b, q + 1);
            if (n < 0 || q + 5 + n > b.Length) break;
            if (kind == 'P') p++; else if (kind == 'S' || kind == 'H') s++; else if (kind == 'R') r++;
            q += 5 + n;
        }
        return new Info(BitConverter.ToUInt64(b, 8), p, s, r);
    }

    public static ulong ExeSize(string exePath) { try { return (ulong)new FileInfo(exePath).Length; } catch { return 0; } }

    // ---- Ray tracing (0.7.4): a recording (GPRTSO01) holds the state objects with their shader libraries; a
    // recipe (GPRTRC01) keeps only the descriptions and root signatures - the DLL finds each library's code
    // in the game's own memory by its digest.
    static readonly byte[] RtRecMagic = Encoding.ASCII.GetBytes("GPRTSO01");
    static readonly byte[] RtRcpMagic = Encoding.ASCII.GetBytes("GPRTRC01");
    public record RtInfo(ulong ExeSize, int Objects, bool Recording);

    /// <summary>What a ray tracing recording or recipe holds; null when it's neither.</summary>
    public static RtInfo? ReadRt(string path)
    {
        byte[] b;
        try { b = ReadShared(path); } catch { return null; }
        if (b.Length < 16) return null;
        bool rec = b.AsSpan(0, 8).SequenceEqual(RtRecMagic), rcp = b.AsSpan(0, 8).SequenceEqual(RtRcpMagic);
        if (!rec && !rcp) return null;
        int o = 0;
        for (int q = 16; q + 5 <= b.Length;)
        {
            int n = BitConverter.ToInt32(b, q + 1);
            if (n < 0 || q + 5 + n > b.Length) break;
            if (b[q] == (byte)'O') o++;
            q += 5 + n;
        }
        return new RtInfo(BitConverter.ToUInt64(b, 8), o, rec);
    }

    /// <summary>Makes a ray tracing recipe from a recording: every shader library is left out. Returns the state objects kept.</summary>
    public static int MakeRt(string recording, string recipePath)
    {
        byte[] src = ReadShared(recording);
        if (src.Length < 16 || !src.AsSpan(0, 8).SequenceEqual(RtRecMagic)) throw new InvalidDataException("Not a Glidepath ray tracing recording.");
        using var outMs = new MemoryStream();
        outMs.Write(RtRcpMagic);
        outMs.Write(src, 8, 8);   // the game's exe size carries over
        int objects = 0;
        for (int q = 16; q + 5 <= src.Length;)
        {
            char kind = (char)src[q];
            int n = BitConverter.ToInt32(src, q + 1);
            if (n < 0 || q + 5 + n > src.Length || (kind != 'S' && kind != 'R' && kind != 'O')) break;
            if (kind != 'S') outMs.Write(src, q, 5 + n);
            if (kind == 'O') objects++;
            q += 5 + n;
        }
        File.WriteAllBytes(recipePath, outMs.ToArray());
        return objects;
    }

    /// <summary>Makes a recipe file from a recording. Returns a line saying what's in it.</summary>
    public static string Make(string recording, string recipePath)
    {
        byte[] src = ReadShared(recording);
        if (src.Length < 16 || !src.AsSpan(0, 8).SequenceEqual(RecMagic)) throw new InvalidDataException("Not a Glidepath shader recording.");
        using var outMs = new MemoryStream();
        var w = new BinaryWriter(outMs);
        w.Write(RcpMagic);
        w.Write(src, 8, 8);   // the game's exe size carries over
        var shaders = new Dictionary<string, (int off, int len)>();
        var compute = new List<(string cs, byte[]? rs, string shape)>();
        int nP = 0, nR = 0, nS = 0; long shaderBytes = 0;
        int q = 16;
        while (q + 5 <= src.Length)
        {
            char kind = (char)src[q];
            int n = BitConverter.ToInt32(src, q + 1);
            if (n < 0 || q + 5 + n > src.Length || (kind != 'S' && kind != 'R' && kind != 'P')) break;
            int pay = q + 5;
            if (kind == 'S')
            {
                nS++; shaderBytes += n;
                string dg = Convert.ToHexString(src, pay, 16);
                shaders[dg] = (pay + 16, n - 16);
                w.Write((byte)'H'); w.Write(20);
                w.Write(src, pay, 16);
                w.Write(Crc32(src, pay + 16, n - 16));
            }
            else
            {
                if (kind == 'R') nR++;
                if (kind == 'P')
                {
                    nP++;
                    int k = pay + 4, end = pay + n;
                    string? cs = null; byte[]? rs = null;
                    var shape = new StringBuilder();
                    while (k + 8 <= end)
                    {
                        int ty = BitConverter.ToInt32(src, k), ln = BitConverter.ToInt32(src, k + 4);
                        int d = k + 8;
                        if (ln < 0 || d + ln > end) break;
                        if (ty == 6 && ln >= 20 && BitConverter.ToUInt32(src, d + 16) != 0) cs = Convert.ToHexString(src, d, 16);
                        else if (ty == 0) rs = src.AsSpan(d, ln).ToArray();
                        shape.Append(ty).Append(':').Append(ty is 0 or 6 ? "-" : Convert.ToHexString(src, d, ln)).Append(';');
                        k = d + ln;
                    }
                    if (cs != null) compute.Add((cs, rs, shape.ToString()));
                }
                w.Write(src, q, 5 + n);
            }
            q += 5 + n;
        }

        // the layout table: constant buffers -> root signature, if it is a rule in this game
        var table = new SortedDictionary<int, HashSet<string>>();
        var rsBytes = new Dictionary<string, byte[]>();
        var shapes = new HashSet<string>();
        foreach (var (cs, rs, shape) in compute)
        {
            shapes.Add(shape);
            if (rs == null || !shaders.TryGetValue(cs, out var code)) continue;
            var (stage, cbs) = StageAndCbs(src, code.off, code.len);
            if (stage != 5) continue;
            string rk = Convert.ToHexString(rs);
            rsBytes[rk] = rs;
            if (!table.TryGetValue(cbs, out var set)) table[cbs] = set = new HashSet<string>();
            set.Add(rk);
        }
        string oneShape = "18:01000000;0:-;6:-;";
        bool rule = table.Count > 0 && table.Values.All(v => v.Count == 1) && shapes.Count == 1 && shapes.Contains(oneShape);
        if (rule)
            foreach (var (cbs, v) in table)
            {
                byte[] rs = rsBytes[v.First()];
                w.Write((byte)'L'); w.Write(4 + rs.Length); w.Write(cbs); w.Write(rs);
            }
        w.Flush();
        string tmp = recipePath + ".tmp";
        File.WriteAllBytes(tmp, outMs.ToArray());
        File.Move(tmp, recipePath, true);
        return $"{nP:N0} pipelines and {nR:N0} root signatures; {nS:N0} shaders ({shaderBytes / 1048576.0:F0} MB of code) left out" +
               (compute.Count > 0 ? rule ? "; effect shaders nobody recorded can be built too" : "" : "") +
               $" · {outMs.Length / 1048576.0:F1} MB";
    }

    /// <summary>A DXBC shader's stage (5 = compute) and its highest constant buffer register + 1.</summary>
    static (int stage, int cbs) StageAndCbs(byte[] b, int off, int len)
    {
        try
        {
            if (len < 32) return (-1, 0);
            int nchunks = BitConverter.ToInt32(b, off + 28);
            for (int c = 0; c < nchunks; c++)
            {
                int co = off + BitConverter.ToInt32(b, off + 32 + c * 4);
                string cc = Encoding.ASCII.GetString(b, co, 4);
                if (cc != "SHEX" && cc != "SHDR") continue;
                int d = co + 8;
                int ntok = BitConverter.ToInt32(b, d + 4);
                uint T(int i) => BitConverter.ToUInt32(b, d + i * 4);
                int top = 0, j0 = 2;
                while (j0 < ntok)
                {
                    uint t = T(j0); uint op = t & 0x7FF;
                    int ln = op == 0x35 ? (int)T(j0 + 1) : (int)((t >> 24) & 0x7F);
                    if (ln == 0) break;
                    if (op == 0x59)
                    {
                        int j = j0 + 1;
                        if ((t & 0x80000000) != 0) { while ((T(j) & 0x80000000) != 0) j++; j++; }
                        uint operand = T(j); j++;
                        if ((operand & 0x80000000) != 0) { while ((T(j) & 0x80000000) != 0) j++; j++; }
                        if (T(j) < 64) top = Math.Max(top, (int)T(j) + 1);
                    }
                    j0 += ln;
                }
                return ((int)(T(0) >> 16), top);
            }
        }
        catch { }
        return (-1, 0);
    }

    static uint[]? _crcTable;
    static uint Crc32(byte[] b, int off, int len)
    {
        var table = _crcTable ??= Enumerable.Range(0, 256).Select(i =>
        {
            uint c = (uint)i;
            for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            return c;
        }).ToArray();
        uint crc = 0xFFFFFFFFu;
        for (int i = off; i < off + len; i++) crc = table[(crc ^ b[i]) & 0xFF] ^ (crc >> 8);
        return crc ^ 0xFFFFFFFFu;
    }
}
