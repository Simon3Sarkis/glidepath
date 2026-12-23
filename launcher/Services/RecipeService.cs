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

    /// <summary>
    /// Counts a record file's entries by kind without reading it whole: the 16-byte header, then each record's 5-byte
    /// head, skipping its body (recordings reach hundreds of MB). Results are kept per file size + write time.
    /// </summary>
    static (byte[] Magic, ulong Exe, Dictionary<char, int> Kinds)? Scan(string path)
    {
        try
        {
            var fi = new FileInfo(path);
            if (!fi.Exists || fi.Length < 16) return null;
            string key = fi.FullName + "|" + fi.Length + "|" + fi.LastWriteTimeUtc.Ticks;
            lock (s_scans) if (s_scans.TryGetValue(key, out var hit)) return hit;
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete, 1 << 16);
            var head = new byte[16];
            fs.ReadExactly(head);
            var kinds = new Dictionary<char, int>();
            var rh = new byte[5];
            long len = fs.Length, q = 16;
            while (q + 5 <= len)
            {
                fs.Position = q;
                fs.ReadExactly(rh);
                int n = BitConverter.ToInt32(rh, 1);
                if (n < 0 || q + 5 + n > len) break;
                char k = (char)rh[0];
                kinds[k] = kinds.TryGetValue(k, out int c) ? c + 1 : 1;
                q += 5 + n;
            }
            var result = (head[..8], BitConverter.ToUInt64(head, 8), kinds);
            lock (s_scans) { if (s_scans.Count > 64) s_scans.Clear(); s_scans[key] = result; }
            return result;
        }
        catch { return null; }
    }
    static readonly Dictionary<string, (byte[] Magic, ulong Exe, Dictionary<char, int> Kinds)> s_scans = new();
    static int Count(Dictionary<char, int> k, char c) => k.TryGetValue(c, out int n) ? n : 0;

    /// <summary>What a recording (GPPSO001) or a recipe file (GPRCP001) holds; null when it's neither.</summary>
    public static Info? Read(string path)
    {
        var sc = Scan(path);
        if (sc == null) return null;
        var (magic, exe, k) = sc.Value;
        if (!magic.AsSpan().SequenceEqual(RecMagic) && !magic.AsSpan().SequenceEqual(RcpMagic)) return null;
        return new Info(exe, Count(k, 'P'), Count(k, 'S') + Count(k, 'H'), Count(k, 'R'));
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
        var sc = Scan(path);
        if (sc == null) return null;
        var (magic, exe, k) = sc.Value;
        bool rec = magic.AsSpan().SequenceEqual(RtRecMagic), rcp = magic.AsSpan().SequenceEqual(RtRcpMagic);
        if (!rec && !rcp) return null;
        return new RtInfo(exe, Count(k, 'O'), rec);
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
            if (kind != 'S' && !(kind == 'R' && HoldsShader(src, q + 13, n - 8))) outMs.Write(src, q, 5 + n);
            if (kind == 'O') objects++;
            q += 5 + n;
        }
        File.WriteAllBytes(recipePath, outMs.ToArray());
        return objects;
    }

    /// <summary>Does a recorded pipeline (its parts: type, length, data) use one of these layouts? Part 0 is the layout's hash.</summary>
    static bool UsesLayout(byte[] b, int at, int end, HashSet<ulong> layouts)
    {
        while (at + 8 <= end)
        {
            int type = BitConverter.ToInt32(b, at), len = BitConverter.ToInt32(b, at + 4);
            if (len < 0 || at + 8 + len > end) return false;
            if (type == 0) return len >= 8 && layouts.Contains(BitConverter.ToUInt64(b, at + 8));
            at += 8 + len;
        }
        return false;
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
        // layouts that hold a whole shader stay out (below), and with them the pipelines that use one: nothing could be built
        // from them alone
        var leftOut = new HashSet<ulong>();
        for (int i = 16; i + 5 <= src.Length;)
        {
            int n = BitConverter.ToInt32(src, i + 1);
            if (n < 0 || i + 5 + n > src.Length) break;
            if (src[i] == 'R' && n > 8 && HoldsShader(src, i + 13, n - 8)) leftOut.Add(BitConverter.ToUInt64(src, i + 5));
            i += 5 + n;
        }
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
            else if (kind == 'R' && HoldsShader(src, pay + 8, n - 8)) { }
            else
            {
                if (kind == 'R') nR++;
                if (kind == 'P')
                {
                    if (leftOut.Count > 0 && UsesLayout(src, pay + 4, pay + n, leftOut)) { q += 5 + n; continue; }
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

    /// <summary>
    /// A game (or the upscaler in it) may hand over a whole compiled shader as a pipeline's layout. A recipe never holds shader
    /// code, so only a layout by itself (part RTS0) is kept; the pipelines using another one just aren't built ahead.
    /// </summary>
    static bool HoldsShader(byte[] b, int off, int len)
    {
        if (len < 32 || Encoding.ASCII.GetString(b, off, 4) != "DXBC") return false;
        int parts = BitConverter.ToInt32(b, off + 28);
        for (int c = 0; c < parts; c++)
        {
            if (36L + c * 4L > len) return true;
            int at = BitConverter.ToInt32(b, off + 32 + c * 4);
            if (at < 0 || at + 8L > len || Encoding.ASCII.GetString(b, off + at, 4) is not ("RTS0" or "HASH")) return true;
        }
        return false;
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
