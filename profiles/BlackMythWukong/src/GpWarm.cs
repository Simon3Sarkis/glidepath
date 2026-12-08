// GpWarm 0.5 - C# warm-up for Black Myth: Wukong (Glidepath).
// With B1CSharpLoader's JIT mode on, Mono compiles code the first time it runs - on the game thread, in the middle
// of play (the first transformation, first spells, first enemies...). Glidepath's [Mono] JitRecord writes every method
// Mono had to compile to glidepath_jit_record.txt. GpWarm reads that list at the title screen and has Mono compile
// each method ahead of time on a low-priority background thread (RuntimeMethodHandle.GetFunctionPointer = Mono's
// mono_compile_method; RuntimeHelpers.PrepareMethod is an empty stub in this Mono). Then it prepares the rest of the
// game's character-system methods (0.1's pass). It runs no game code: compiling a method does not call it.
// 0.3: finds types in every loaded assembly (also ones loaded after the index), matches parameters by name when two
// assemblies define a type of the same name (System.Memory / System.Buffers vs mscorlib), warms managed-to-native and
// delegate-invoke wrappers, and writes every method it could not match to warm_missed.txt.
// 0.4: reads compiler-made names ("X/<>c", "RepeatedField`1/<GetEnumerator>d__28<T>") and 'in' parameters (modreq), and
// leaves out what the game compiles at boot before the loader starts (record lines carry times since Glidepath 0.6.9).
// 0.5: keeps every method it compiled from the record in warm_keep.txt and warms those too. A method GpWarm warmed is
// no longer compiled by the game, so it left the record once older sessions were trimmed; the next launch did not warm
// it and the game compiled it mid-play again (Glidepath run 99, route +64 s: 479 methods, 32 ms on the game thread).
// Output: CSharpLoader/Mods/GpWarm/warm.txt, warm_missed.txt, warm_keep.txt
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Text;
using System.Threading;
using CSharpModBase;

namespace GpWarm
{
    public class GpWarmMod : ICSharpMod
    {
        public string Name { get { return "GpWarm"; } }
        public string Version { get { return "0.4"; } }
        static string s_out, s_win64;
        static volatile bool s_stop;
        static readonly BindingFlags ALL = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.DeclaredOnly;

        public void Init()
        {
            s_win64 = Path.GetDirectoryName(Process.GetCurrentProcess().MainModule.FileName);
            s_out = Path.Combine(s_win64, @"CSharpLoader\Mods\GpWarm\warm.txt");
            s_missed = Path.Combine(s_win64, @"CSharpLoader\Mods\GpWarm\warm_missed.txt");
            s_keep = Path.Combine(s_win64, @"CSharpLoader\Mods\GpWarm\warm_keep.txt");
            Thread t = new Thread(Run) { IsBackground = true, Name = "GpWarm", Priority = ThreadPriority.BelowNormal };
            t.Start();
        }

        public void DeInit() { s_stop = true; }

        static string s_missed;
        static string s_keep;
        static void W(string s) { try { File.AppendAllText(s_out, s + "\n"); } catch { } }

        // ---------------------------------------------------------------- type names (Mono's format)
        static Dictionary<string, Type> s_types = new Dictionary<string, Type>();
        static readonly Dictionary<string, Type> s_alias = new Dictionary<string, Type> {
            {"void", typeof(void)}, {"bool", typeof(bool)}, {"char", typeof(char)}, {"sbyte", typeof(sbyte)}, {"byte", typeof(byte)},
            {"int16", typeof(short)}, {"short", typeof(short)}, {"uint16", typeof(ushort)}, {"ushort", typeof(ushort)},
            {"int", typeof(int)}, {"uint", typeof(uint)}, {"long", typeof(long)}, {"ulong", typeof(ulong)},
            {"single", typeof(float)}, {"double", typeof(double)}, {"string", typeof(string)}, {"object", typeof(object)},
            {"intptr", typeof(IntPtr)}, {"uintptr", typeof(UIntPtr)}, {"decimal", typeof(decimal)}, {"typedbyref", typeof(TypedReference)} };

        static int s_indexedAsm;
        static Dictionary<string, bool> s_lookedUp = new Dictionary<string, bool>();
        static void IndexTypes()
        {
            Assembly[] all = AppDomain.CurrentDomain.GetAssemblies();
            for (int ai = s_indexedAsm; ai < all.Length; ++ai)
            {
                Assembly a = all[ai];
                Type[] ts;
                try { ts = a.GetTypes(); } catch (ReflectionTypeLoadException e) { ts = e.Types; } catch { continue; }
                foreach (Type t in ts)
                {
                    if (t == null) continue;
                    string n = t.FullName; if (n == null) continue;
                    n = n.Replace('+', '/');
                    if (!s_types.ContainsKey(n)) s_types[n] = t;
                }
            }
            s_indexedAsm = all.Length;
        }

        // a name the index lacks: index assemblies loaded since, then ask each assembly directly (GetTypes can leave a
        // type out when another type in that assembly fails to load)
        static Type FindType(string n)
        {
            Type t;
            if (s_types.TryGetValue(n, out t)) return t;
            if (s_lookedUp.ContainsKey(n)) return null;
            s_lookedUp[n] = true;
            if (AppDomain.CurrentDomain.GetAssemblies().Length != s_indexedAsm) { IndexTypes(); if (s_types.TryGetValue(n, out t)) return t; }
            string clr = n.Replace('/', '+');
            foreach (Assembly a in AppDomain.CurrentDomain.GetAssemblies())
            {
                try { t = a.GetType(clr, false); } catch { t = null; }
                if (t != null) { s_types[n] = t; return t; }
            }
            return null;
        }

        // split "a, b<c, d>, e" at depth-0 commas
        static List<string> SplitTop(string s)
        {
            var r = new List<string>(); int d = 0, st = 0;
            for (int i = 0; i < s.Length; ++i)
            {
                char c = s[i];
                if (c == '<' || c == '[' || c == '(') d++;
                else if (c == '>' || c == ']' || c == ')') d--;
                else if (c == ',' && d == 0) { r.Add(s.Substring(st, i - st).Trim()); st = i + 1; }
            }
            string last = s.Substring(st).Trim(); if (last.Length > 0) r.Add(last);
            return r;
        }

        static Type ParseType(string s)
        {
            s = s.Trim();
            // "T modreq(System.Runtime.InteropServices.InAttribute)&" (an 'in' parameter): reflection's type is plain T&
            while (true)
            {
                int m = s.IndexOf(" modreq("); if (m < 0) m = s.IndexOf(" modopt(");
                if (m < 0) break;
                int e = s.IndexOf(')', m); if (e < 0) break;
                s = s.Substring(0, m) + s.Substring(e + 1);
            }
            if (s.EndsWith("&")) { Type e = ParseType(s.Substring(0, s.Length - 1)); return e == null ? null : e.MakeByRefType(); }
            if (s.EndsWith("*")) { Type e = ParseType(s.Substring(0, s.Length - 1)); return e == null ? null : e.MakePointerType(); }
            if (s.EndsWith("]"))
            {
                int o = s.LastIndexOf('[');
                string inner = s.Substring(o + 1, s.Length - o - 2);
                bool allCommas = true; foreach (char c in inner) if (c != ',') { allCommas = false; break; }
                if (allCommas)
                {
                    Type e = ParseType(s.Substring(0, o)); if (e == null) return null;
                    return inner.Length == 0 ? e.MakeArrayType() : e.MakeArrayType(inner.Length + 1);
                }
            }
            Type t;
            if (s_alias.TryGetValue(s, out t)) return t;
            // Compiler-made names contain angle brackets too ("X/<>c", "RepeatedField`1/<GetEnumerator>d__28<T>"), so a
            // generic argument list is only taken at the end of the name, or right after "`N" when "/Nested" follows.
            // 1) "...Def<args>": the list that closes the name
            if (s.EndsWith(">"))
            {
                int lt = OpenOfTrailing(s);
                if (lt > 0)
                {
                    Type gd = FindType(s.Substring(0, lt));
                    if (gd != null && gd.IsGenericTypeDefinition)
                    {
                        Type[] targs = ParseArgs(s.Substring(lt + 1, s.Length - lt - 2));
                        if (targs != null && targs.Length == gd.GetGenericArguments().Length)
                            try { return gd.MakeGenericType(targs); } catch { }
                    }
                }
            }
            // 2) "Outer`N<args>/Nested": the nested definition carries the outer type's parameters
            for (int k = s.IndexOf('`'); k >= 0; k = s.IndexOf('`', k + 1))
            {
                int lt = k + 1; while (lt < s.Length && char.IsDigit(s[lt])) lt++;
                if (lt == k + 1 || lt >= s.Length || s[lt] != '<') continue;
                int d = 0, gt = -1;
                for (int i = lt; i < s.Length; ++i) { if (s[i] == '<') d++; else if (s[i] == '>') { if (--d == 0) { gt = i; break; } } }
                if (gt < 0 || gt + 1 >= s.Length || s[gt + 1] != '/') continue;
                string def = s.Substring(0, lt);
                Type nd = FindType(def + s.Substring(gt + 1)); if (nd == null) continue;
                if (!nd.IsGenericTypeDefinition) return nd;
                Type[] targs = ParseArgs(s.Substring(lt + 1, gt - lt - 1));
                if (targs != null && targs.Length == nd.GetGenericArguments().Length)
                    try { return nd.MakeGenericType(targs); } catch { }
            }
            return FindType(s);
        }

        // index of the '<' that matches the final '>', or -1
        static int OpenOfTrailing(string s)
        {
            int d = 0;
            for (int i = s.Length - 1; i >= 0; --i) { if (s[i] == '>') d++; else if (s[i] == '<') { if (--d == 0) return i; } }
            return -1;
        }

        static Type[] ParseArgs(string list)
        {
            List<string> args = SplitTop(list);
            var r = new Type[args.Count];
            for (int i = 0; i < args.Count; ++i) { r[i] = ParseType(args[i]); if (r[i] == null) return null; }
            return r;
        }

        static bool SameParams(ParameterInfo[] ps, Type[] want)
        {
            if (ps.Length != want.Length) return false;
            for (int i = 0; i < ps.Length; ++i) if (ps[i].ParameterType != want[i]) return false;
            return true;
        }
        // same names, possibly different assemblies (System.ReadOnlySpan`1 is in both mscorlib and System.Memory)
        static bool SameParamNames(ParameterInfo[] ps, Type[] want)
        {
            if (ps.Length != want.Length) return false;
            for (int i = 0; i < ps.Length; ++i) if (ps[i].ParameterType.ToString() != want[i].ToString()) return false;
            return true;
        }

        // "ret Class:Method<gargs> (params)"  ->  MethodBase
        static MethodBase Resolve(string line, out string why)
        {
            why = null;
            int d = 0, sp = -1;
            for (int i = 0; i < line.Length; ++i) { char c = line[i]; if (c == '<') d++; else if (c == '>') d--; else if (c == ' ' && d == 0) { sp = i; break; } }
            if (sp < 0) { why = "format"; return null; }
            string rest = line.Substring(sp + 1);
            int po = rest.LastIndexOf(" (");
            if (po < 0 || !rest.EndsWith(")")) { why = "format"; return null; }
            string head = rest.Substring(0, po), pars = rest.Substring(po + 2, rest.Length - po - 3);
            int colon = -1; d = 0;
            for (int i = 0; i < head.Length; ++i) { char c = head[i]; if (c == '<') d++; else if (c == '>') d--; else if (c == ':' && d == 0) colon = i; }
            if (colon < 0) { why = "format"; return null; }
            string cls = head.Substring(0, colon), mname = head.Substring(colon + 1);
            Type t = ParseType(cls);
            if (t == null) { why = "type"; return null; }
            List<string> plist = SplitTop(pars);
            var ptypes = new Type[plist.Count];
            for (int i = 0; i < plist.Count; ++i) { ptypes[i] = ParseType(plist[i]); if (ptypes[i] == null) { why = "param type"; return null; } }
            if (mname == ".cctor") { ConstructorInfo ci = t.TypeInitializer; if (ci == null) why = "no cctor"; return ci; }
            if (mname == ".ctor")
            {
                ConstructorInfo[] cs = t.GetConstructors(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                foreach (ConstructorInfo c in cs) if (SameParams(c.GetParameters(), ptypes)) return c;
                foreach (ConstructorInfo c in cs) if (SameParamNames(c.GetParameters(), ptypes)) return c;
                why = "ctor"; return null;
            }
            Type[] margs = null;
            int lt = mname.EndsWith(">") ? OpenOfTrailing(mname) : -1;
            if (lt > 0)
            {
                List<string> ga = SplitTop(mname.Substring(lt + 1, mname.Length - lt - 2));
                margs = new Type[ga.Count];
                for (int i = 0; i < ga.Count; ++i) { margs[i] = ParseType(ga[i]); if (margs[i] == null) { why = "method type arg"; return null; } }
                mname = mname.Substring(0, lt);
            }
            for (int pass = 0; pass < 2; ++pass)
                foreach (MethodInfo m in t.GetMethods(ALL))
                {
                    if (m.Name != mname) continue;
                    MethodInfo mm = m;
                    if (margs != null)
                    {
                        if (!m.IsGenericMethodDefinition || m.GetGenericArguments().Length != margs.Length) continue;
                        try { mm = m.MakeGenericMethod(margs); } catch { continue; }
                    }
                    else if (m.IsGenericMethodDefinition) continue;
                    if (pass == 0 ? SameParams(mm.GetParameters(), ptypes) : SameParamNames(mm.GetParameters(), ptypes)) return mm;
                }
            why = "method"; return null;
        }

        const string M2N = "(wrapper managed-to-native) ", DLG = "(wrapper delegate-invoke) ";

        // "(wrapper delegate-invoke) ret DelegateType:invoke_... (params)" -> DelegateType.Invoke
        static MethodBase DelegateInvoke(string line, out string why)
        {
            why = null;
            int d = 0, sp = -1;
            for (int i = 0; i < line.Length; ++i) { char c = line[i]; if (c == '<') d++; else if (c == '>') d--; else if (c == ' ' && d == 0) { sp = i; break; } }
            if (sp < 0) { why = "format"; return null; }
            string rest = line.Substring(sp + 1);
            int po = rest.LastIndexOf(" (");
            if (po < 0) { why = "format"; return null; }
            string head = rest.Substring(0, po);
            int colon = -1; d = 0;
            for (int i = 0; i < head.Length; ++i) { char c = head[i]; if (c == '<') d++; else if (c == '>') d--; else if (c == ':' && d == 0) colon = i; }
            if (colon < 0) { why = "format"; return null; }
            Type t = ParseType(head.Substring(0, colon));
            if (t == null || !typeof(Delegate).IsAssignableFrom(t)) { why = "not a delegate"; return null; }
            MethodInfo inv = t.GetMethod("Invoke", BindingFlags.Instance | BindingFlags.Public);
            if (inv == null) why = "no Invoke";
            return inv;
        }

        // Which recorded names to warm, in first-seen order. The record (Glidepath [Mono] JitRecord) has sessions of
        // "ms, thread, nesting, name[, at ms]". In a session with times, the C# loader's start is the line for
        // CSharpManager.Program:Main: anything compiled before it the game compiles at boot, before GpWarm can run, so it
        // is left out - unless some session also compiled it later. Lines from the loader's thread (its own code, Harmony)
        // and from GpWarm's thread (what it compiled last time) add nothing new and are left out too.
        static List<string> PickNames(string[] raw, out int bootSkipped)
        {
            var order = new List<string>();
            var state = new Dictionary<string, int>();   // 1 = boot only so far, 2 = warm it
            var inv = System.Globalization.CultureInfo.InvariantCulture;
            int start = 0;
            while (start < raw.Length)
            {
                int end = start + 1;
                while (end < raw.Length && !(raw[end].Length > 0 && raw[end][0] == '=')) end++;
                double loaderAt = double.MaxValue; string loaderTid = null, warmTid = null;
                for (int i = start; i < end; ++i)
                {
                    string l = raw[i];
                    bool isLoader = l.IndexOf("CSharpManager.Program:Main", StringComparison.Ordinal) >= 0;
                    if (!isLoader && l.IndexOf("GpWarm.GpWarmMod:Run", StringComparison.Ordinal) < 0) continue;
                    string[] f = l.Split('\t'); if (f.Length < 4) continue;
                    if (isLoader)
                    {
                        loaderTid = f[1];
                        double at; if (f.Length >= 5 && double.TryParse(f[4], System.Globalization.NumberStyles.Float, inv, out at)) loaderAt = at;
                    }
                    else warmTid = f[1];
                }
                for (int i = start; i < end; ++i)
                {
                    string l = raw[i];
                    if (l.Length == 0 || l[0] == '=') continue;
                    string[] f = l.Split('\t'); if (f.Length < 4) continue;
                    if (f[1] == loaderTid || f[1] == warmTid) continue;
                    bool boot = false;
                    double at;
                    if (f.Length >= 5 && double.TryParse(f[4], System.Globalization.NumberStyles.Float, inv, out at)) boot = at < loaderAt;
                    int st;
                    if (!state.TryGetValue(f[3], out st)) { order.Add(f[3]); state[f[3]] = boot ? 1 : 2; }
                    else if (st == 1 && !boot) state[f[3]] = 2;
                }
                start = end;
            }
            var r = new List<string>(order.Count); bootSkipped = 0;
            foreach (string n in order) { if (state[n] == 2) r.Add(n); else bootSkipped++; }
            return r;
        }

        // ---------------------------------------------------------------- the warm-up
        static void Run()
        {
            try
            {
                File.WriteAllText(s_out, "=== GpWarm 0.5 " + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + "\n");
                double tickMs = 1000.0 / Stopwatch.Frequency;
                Stopwatch all = Stopwatch.StartNew();
                IndexTypes();
                W(string.Format("types indexed: {0} ({1:F0} ms)", s_types.Count, all.Elapsed.TotalMilliseconds));

                // 1) the recorded list
                string rec = Path.Combine(s_win64, "glidepath_jit_record.txt");
                var seen = new HashSet<string>();
                int lines = 0, wrappers = 0, ok = 0, failed = 0, wrapOk = 0, bootSkipped = 0;
                var missed = new StringBuilder();
                var whyCount = new Dictionary<string, int>();
                var whyEx = new Dictionary<string, string>();
                var slow = new List<KeyValuePair<double, string>>();
                double listMs = 0;
                bool haveKeep = File.Exists(s_keep);
                var kept = new List<string>();
                if (File.Exists(rec) || haveKeep)
                {
                    Stopwatch sw = Stopwatch.StartNew();
                    List<string> names = File.Exists(rec) ? PickNames(File.ReadAllLines(rec), out bootSkipped) : new List<string>();
                    int fromKeep = 0;
                    if (haveKeep)
                    {
                        var inList = new HashSet<string>(names);
                        foreach (string k in File.ReadAllLines(s_keep))
                            if (k.Length > 0 && inList.Add(k)) { names.Add(k); fromKeep++; }
                    }
                    W(string.Format("warm_keep.txt: {0} methods no longer in the record added back", fromKeep));
                    foreach (string name in names)
                    {
                        if (s_stop) break;
                        if (!seen.Add(name)) continue;
                        lines++;
                        string why = null;
                        MethodBase mb = null;
                        if (name.StartsWith("(wrapper"))
                        {
                            // managed-to-native: compiling the P/Invoke or internal-call method builds its wrapper.
                            // delegate-invoke: compiling the delegate type's Invoke builds it. Others: skip.
                            bool m2n = name.StartsWith(M2N), dlg = name.StartsWith(DLG);
                            if (!m2n && !dlg) { wrappers++; continue; }
                            string inner = name.Substring(m2n ? M2N.Length : DLG.Length);
                            if (inner.Contains(" object:")) { wrappers++; continue; }   // Mono's own icall / native-pointer wrappers
                            if (m2n) { try { mb = Resolve(inner, out why); } catch (Exception e) { why = "exception " + e.GetType().Name; } }
                            else
                            {
                                try { mb = DelegateInvoke(inner, out why); } catch (Exception e) { why = "exception " + e.GetType().Name; }
                                if (mb == null && why == "not a delegate") { wrappers++; continue; }
                            }
                            if (mb != null) wrapOk++;
                            else why = "wrapper " + why;
                        }
                        else
                            try { mb = Resolve(name, out why); } catch (Exception e) { why = "exception " + e.GetType().Name; }
                        if (mb == null)
                        {
                            failed++;
                            int c; whyCount.TryGetValue(why ?? "?", out c); whyCount[why ?? "?"] = c + 1;
                            if (!whyEx.ContainsKey(why ?? "?")) whyEx[why ?? "?"] = name;
                            missed.Append(why ?? "?").Append('\t').Append(name).Append('\n');
                            continue;
                        }
                        long a0 = Stopwatch.GetTimestamp();
                        try { mb.MethodHandle.GetFunctionPointer(); ok++; kept.Add(name); }
                        catch (Exception e)
                        {
                            failed++; string k = "compile " + e.GetType().Name;
                            int c; whyCount.TryGetValue(k, out c); whyCount[k] = c + 1;
                            if (!whyEx.ContainsKey(k)) whyEx[k] = name;
                            missed.Append(k).Append('\t').Append(name).Append('\n');
                            continue;
                        }
                        double ms = (Stopwatch.GetTimestamp() - a0) * tickMs;
                        if (ms >= 5) slow.Add(new KeyValuePair<double, string>(ms, name));
                        if ((ok & 31) == 0) Thread.Sleep(1);   // stay out of the game's way
                    }
                    listMs = sw.Elapsed.TotalMilliseconds;
                    W(string.Format("recorded list: {0} methods | compiled {1} (of them wrappers {2}), not found {3}, wrappers skipped {4} | {5:F0} ms", lines, ok, wrapOk, failed, wrappers, listMs));
                    W(string.Format("  left out: {0} the game compiles at boot, before the C# loader starts (it will again)", bootSkipped));
                    try { File.WriteAllText(s_missed, missed.ToString()); } catch { }
                    if (!s_stop) try { File.WriteAllLines(s_keep, kept.ToArray()); } catch { }
                    foreach (var kv in whyCount) W(string.Format("  not done ({0}): {1}  e.g. {2}", kv.Key, kv.Value, whyEx[kv.Key]));
                    slow.Sort((x, y) => y.Key.CompareTo(x.Key));
                    W("  slowest to compile (>= 5 ms):");
                    for (int i = 0; i < slow.Count && i < 25; ++i) W(string.Format("    {0,8:F1} {1}", slow[i].Key, slow[i].Value));
                }
                else W("no glidepath_jit_record.txt - set [Mono] JitRecord = 1 in glidepath.ini and play once");

                // 2) the character-system methods (0.1's pass)
                Stopwatch s2 = Stopwatch.StartNew();
                string[] prefixes = { "BUS_", "BUC_", "BGW_", "BGU", "BPS_" };
                Assembly asm = null;
                foreach (Assembly a in AppDomain.CurrentDomain.GetAssemblies()) if (a.GetName().Name == "BtlSvr.Main") asm = a;
                int done2 = 0;
                if (asm != null)
                {
                    Type[] ts; try { ts = asm.GetTypes(); } catch (ReflectionTypeLoadException e) { ts = e.Types; }
                    int n = 0;
                    foreach (Type t in ts)
                    {
                        if (s_stop) break;
                        if (t == null || t.Namespace != "b1" || t.ContainsGenericParameters) continue;
                        bool hit = false; foreach (string p in prefixes) if (t.Name.StartsWith(p)) { hit = true; break; }
                        if (!hit) continue;
                        var l = new List<MethodBase>();
                        try { l.AddRange(t.GetMethods(ALL)); l.AddRange(t.GetConstructors(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic)); } catch { continue; }
                        foreach (MethodBase m in l)
                        {
                            if (m.IsAbstract || m.ContainsGenericParameters) continue;
                            if ((m.MethodImplementationFlags & (MethodImplAttributes.InternalCall | MethodImplAttributes.Runtime)) != 0 || (m.Attributes & MethodAttributes.PinvokeImpl) != 0) continue;
                            try { m.MethodHandle.GetFunctionPointer(); done2++; } catch { }
                        }
                        if ((++n & 63) == 0) Thread.Sleep(1);
                    }
                }
                W(string.Format("character-system pass: {0} methods | {1:F0} ms", done2, s2.Elapsed.TotalMilliseconds));
                W(string.Format("total {0:F0} ms", all.Elapsed.TotalMilliseconds));
                Log.Info(string.Format("GpWarm: compiled {0} recorded methods ({1} not found) + {2} others in {3:F0} ms", ok, failed, done2, all.Elapsed.TotalMilliseconds));
            }
            catch (Exception e) { W("error: " + e); }
        }
    }
}
