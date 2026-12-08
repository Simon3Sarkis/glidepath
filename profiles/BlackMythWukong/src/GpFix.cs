// GpFix 0.4 - stutter fixes for Black Myth: Wukong (Glidepath).
//
// LightGC: during play the game calls BGW_GCMgr.ManualGC = a full blocking C# collection (GC.Collect) plus a full
// Unreal collection with full purge (EngineGC(bFullPurge = true)) - 100-400 ms frames when walking back into a
// streamed area (BGW_PreloadAssetMgr.OnBlockTillLevelStreaming) and from the memory manager's timer
// (BGW_MemoryMgr.TickGC), and when the menu's character view opens or closes (BGW_CharacterViewMgr.ToggleCharacterView,
// ~300 ms). From those callers GpFix keeps the cheap part (clearing unused pooled Niagara effects)
// and leaves the collections to the engine's and Mono's own schedules. When the game reports low memory
// (BGW_MemoryMgr.IsLowState_Normal, last seen value) the full collection runs as before. Loading screens and every
// other caller are untouched.
//
// KeepUIResources (0.2): when a UI page closes, the game's UI resource tracker hands the page's assets to
// BGW_PreloadAssetMgr.TryRecyclingCachedResourceObjForUI, which drops them from its cache - so the next visit loads
// them again synchronously on the game thread (the shrine menu: 40-70 ms every visit). GpFix skips that release, so
// a page's assets stay cached once loaded. With the game's low-memory flag set the release runs as before.
//
// SyncLoadLog (0.2): times the game's synchronous asset loads (BGWAssetManager.RequestSyncLoadObject,
// UGSE_LoadingUtilFuncLib.SyncLoadObject, UBGWAssetLoader.SyncLoadObject(s)) and logs each one of at least
// SyncLoadMinMs with its path, so what still loads during play can be named.
//
// Preload (0.3): every synchronous load of at least 1 ms on the game thread (the shrine's entry screen 12 ms, a
// transformation's assets 32 ms, menu pages 10-45 ms - each a hitch the first time it is needed) is remembered in
// preload.txt, kept across sessions. At the first game tick of each world GpFix asks the game's own asset manager
// (BGWAssetManager.RequestAsyncLoadObject, background loading) for the whole list, largest first, and keeps each
// loaded asset in memory (AddToRoot), so the game's later synchronous load finds it already there. Worlds and levels
// are never kept. If the game reports low memory, everything GpFix kept is let go and preloading stops.
//
// GcCallers (0.4): a full collection from a caller GpFix doesn't know ("other") is logged with the C# call stack
// that asked for it (run 57/58: 91-93 ms collections 50-70 s in, behind 129-134 ms frames - caller unknown).
//
// Settings: CSharpLoader/Mods/GpFix/gpfix.ini   LightGC = 1|0, KeepUIResources = 1|0, SyncLoadLog = 1|0, SyncLoadMinMs = 0.5,
//           Preload = 1|0, PreloadMinMs = 1
// Log:      CSharpLoader/Mods/GpFix/gpfix.txt
using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Threading;
using CSharpModBase;
using HarmonyLib;

namespace GpFix
{
    public class GpFixMod : ICSharpMod
    {
        public string Name { get { return "GpFix"; } }
        public string Version { get { return "0.3"; } }

        static Harmony s_h;
        static string s_dir, s_out;
        static readonly object s_lock = new object();
        static List<string> s_lines = new List<string>();
        static readonly double s_tickMs = 1000.0 / Stopwatch.Frequency;
        static DateTime s_procStart;
        static bool s_lightGC = true, s_keepUI = true, s_syncLog = true, s_preload = true;
        static double s_preloadMinMs = 1.0;
        static double s_syncMinMs = 0.5;
        static Thread s_writer; static volatile bool s_stop;

        // game members, found by name
        static FieldInfo s_cachedWorld, s_isLowNormal;
        static MethodInfo s_clearNiagara, s_uobjNotEqual;

        [ThreadStatic] static string t_caller;
        [ThreadStatic] static string t_stack;   // GcCallers: who asked for a full collection GpFix can't name
        [ThreadStatic] static int t_loadDepth;
        static volatile bool s_lastLow;   // the game's low-memory flag, as TickGC last saw it
        static volatile int s_gameTid;    // the thread TickGC runs on

        // sync-load totals (outermost calls only)
        static int s_loads, s_loadsGT; static double s_loadMs, s_loadMsGT;
        static int s_keptPages, s_keptPaths;

        // Preload
        static string s_preloadFile;
        static readonly Dictionary<string, double[]> s_seen = new Dictionary<string, double[]>();   // path -> { max ms, times }
        static volatile bool s_seenDirty;
        static readonly HashSet<string> s_requested = new HashSet<string>();
        static readonly List<object> s_kept = new List<object>();
        static object s_preloadWorld;
        static long s_preloadStart;
        static int s_plRequested, s_plKept, s_plAlready, s_plFailed, s_plSkipped;
        static MethodInfo s_mgrGet, s_mgrAsync, s_addToRoot, s_removeFromRoot, s_isRooted;
        static Type s_cbType; static object s_prioLow; static Delegate s_cb;

        public void Init()
        {
            try
            {
                s_dir = null;
                try { string loc = typeof(GpFixMod).Assembly.Location; if (!string.IsNullOrEmpty(loc)) s_dir = Path.GetDirectoryName(loc); } catch { }
                if (s_dir == null || !Directory.Exists(s_dir))
                    s_dir = Path.Combine(Path.GetDirectoryName(Process.GetCurrentProcess().MainModule.FileName), @"CSharpLoader\Mods\GpFix");
                s_out = Path.Combine(s_dir, "gpfix.txt");
                try { s_procStart = Process.GetCurrentProcess().StartTime; } catch { s_procStart = DateTime.Now; }
                ReadIni();
                File.WriteAllText(s_out, "=== GpFix " + Version + " " + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") +
                    " | LightGC = " + (s_lightGC ? 1 : 0) + ", KeepUIResources = " + (s_keepUI ? 1 : 0) +
                    ", SyncLoadLog = " + (s_syncLog ? 1 : 0) + " (>= " + s_syncMinMs.ToString(CultureInfo.InvariantCulture) + " ms)" +
                    ", Preload = " + (s_preload ? 1 : 0) + " (>= " + s_preloadMinMs.ToString(CultureInfo.InvariantCulture) + " ms)" +
                    " | times: ms since game start; GT = game thread\n");
                s_h = new Harmony("glidepath.gpfix");
                int ok = 0, bad = 0;

                Type gcMgr = AccessTools.TypeByName("b1.BGW_GCMgr");
                Type memMgr = AccessTools.TypeByName("b1.BGW_MemoryMgr");
                Type preload = AccessTools.TypeByName("b1.BGW.BGW_PreloadAssetMgr");
                Type niagara = AccessTools.TypeByName("b1.UGSE_NiagaraFuncLib");
                Type uobj = AccessTools.TypeByName("UnrealEngine.Runtime.UObject");
                MethodInfo manual = gcMgr == null ? null : AccessTools.Method(gcMgr, "ManualGC");
                MethodInfo tickGC = memMgr == null ? null : AccessTools.Method(memMgr, "TickGC");
                MethodInfo block = preload == null ? null : AccessTools.Method(preload, "OnBlockTillLevelStreaming");
                Type charView = AccessTools.TypeByName("b1.BGW.BGW_CharacterViewMgr");
                MethodInfo toggle = charView == null ? null : AccessTools.Method(charView, "ToggleCharacterView");
                s_cachedWorld = gcMgr == null ? null : AccessTools.Field(gcMgr, "CachedWorld");
                s_isLowNormal = memMgr == null ? null : AccessTools.Field(memMgr, "IsLowState_Normal");
                s_clearNiagara = niagara == null ? null : AccessTools.Method(niagara, "ClearUnusedPooledNiagara");
                s_uobjNotEqual = uobj == null ? null : uobj.GetMethod("op_Inequality", BindingFlags.Static | BindingFlags.Public, null, new Type[] { uobj, uobj }, null);

                // TickGC is always patched: it tells GpFix the game thread and the low-memory flag
                if (tickGC != null) { s_h.Patch(tickGC, prefix: M("PreTickGC"), finalizer: M("FinCaller")); ok++; }
                else { Add("BGW_MemoryMgr.TickGC not found - LightGC and KeepUIResources off"); bad++; s_lightGC = false; s_keepUI = false; }

                // ---- LightGC
                if (s_lightGC)
                {
                    if (manual == null || block == null || s_cachedWorld == null || s_isLowNormal == null || s_clearNiagara == null || s_uobjNotEqual == null)
                    {
                        Add("LightGC: game members not found - not applied (ManualGC " + (manual != null) +
                            ", OnBlockTillLevelStreaming " + (block != null) + ", CachedWorld " + (s_cachedWorld != null) + ", IsLowState_Normal " + (s_isLowNormal != null) +
                            ", ClearUnusedPooledNiagara " + (s_clearNiagara != null) + ", UObject != " + (s_uobjNotEqual != null) + ")");
                        bad++;
                    }
                    else
                    {
                        s_h.Patch(manual, prefix: M("PreManualGC"), finalizer: M("FinManualGC"));
                        s_h.Patch(block, prefix: M("PreBlock"), finalizer: M("FinCaller"));
                        ok += 2;
                        if (toggle != null) { s_h.Patch(toggle, prefix: M("PreCharView"), finalizer: M("FinCaller")); ok++; }
                        else { Add("LightGC: BGW_CharacterViewMgr.ToggleCharacterView not found - menu GC left as is"); bad++; }
                    }
                }

                // ---- KeepUIResources
                if (s_keepUI)
                {
                    MethodInfo recycleUI = preload == null ? null : AccessTools.Method(preload, "TryRecyclingCachedResourceObjForUI");
                    if (recycleUI == null) { Add("KeepUIResources: BGW_PreloadAssetMgr.TryRecyclingCachedResourceObjForUI not found - not applied"); bad++; }
                    else { s_h.Patch(recycleUI, prefix: M("PreRecycleUI")); ok++; }
                }

                // ---- SyncLoadLog
                if (s_syncLog)
                {
                    Type assetMgr = preload == null ? null : AccessTools.Inner(preload, "BGWAssetManager");
                    Type loadUtil = AccessTools.TypeByName("b1.UGSE_LoadingUtilFuncLib");
                    Type loader = AccessTools.TypeByName("b1.UBGWAssetLoader");
                    MethodInfo[] targets = {
                        assetMgr == null ? null : AccessTools.Method(assetMgr, "RequestSyncLoadObject"),
                        loadUtil == null ? null : AccessTools.Method(loadUtil, "SyncLoadObject"),
                        loader == null ? null : AccessTools.Method(loader, "SyncLoadObject"),
                        loader == null ? null : AccessTools.Method(loader, "SyncLoadObjects"),
                    };
                    string[] names = { "BGWAssetManager.RequestSyncLoadObject", "UGSE_LoadingUtilFuncLib.SyncLoadObject", "UBGWAssetLoader.SyncLoadObject", "UBGWAssetLoader.SyncLoadObjects" };
                    for (int i = 0; i < targets.Length; i++)
                    {
                        if (targets[i] == null) { Add("SyncLoadLog: " + names[i] + " not found"); bad++; continue; }
                        try { s_h.Patch(targets[i], prefix: M("PreLoad"), finalizer: M("FinLoad")); ok++; }
                        catch (Exception e) { Add("SyncLoadLog: " + names[i] + " not patched: " + e.GetType().Name + " " + e.Message); bad++; }
                    }
                }

                // ---- Preload (needs the sync-load hooks to learn the list)
                if (s_preload)
                {
                    Type assetMgr = preload == null ? null : AccessTools.Inner(preload, "BGWAssetManager");
                    s_cbType = AccessTools.TypeByName("b1.BGW.ObjectsLoadedCallBack");
                    Type prio = AccessTools.TypeByName("b1.BGW.EAssetPriority");
                    s_mgrGet = assetMgr == null || uobj == null ? null : AccessTools.Method(assetMgr, "Get", new Type[] { uobj });
                    s_mgrAsync = assetMgr == null || s_cbType == null || prio == null || uobj == null ? null :
                        AccessTools.Method(assetMgr, "RequestAsyncLoadObject", new Type[] { typeof(string), s_cbType, prio, typeof(bool), uobj, typeof(object) });
                    s_addToRoot = uobj == null ? null : AccessTools.Method(uobj, "AddToRoot");
                    s_removeFromRoot = uobj == null ? null : AccessTools.Method(uobj, "RemoveFromRoot");
                    s_isRooted = uobj == null ? null : AccessTools.PropertyGetter(uobj, "IsRooted");
                    try { if (prio != null) s_prioLow = Enum.Parse(prio, "Low"); } catch { }
                    try { if (s_cbType != null) s_cb = Delegate.CreateDelegate(s_cbType, typeof(GpFixMod).GetMethod("OnPreloaded", BindingFlags.Static | BindingFlags.NonPublic)); }
                    catch (Exception e) { Add("Preload: callback not made: " + e.GetType().Name + " " + e.Message); }
                    if (!s_syncLog || s_mgrGet == null || s_mgrAsync == null || s_addToRoot == null || s_removeFromRoot == null || s_isRooted == null ||
                        s_prioLow == null || s_cb == null || s_cachedWorld == null)
                    {
                        Add("Preload: not applied (SyncLoadLog " + s_syncLog + ", Get " + (s_mgrGet != null) + ", RequestAsyncLoadObject " + (s_mgrAsync != null) +
                            ", AddToRoot " + (s_addToRoot != null) + ", RemoveFromRoot " + (s_removeFromRoot != null) + ", IsRooted " + (s_isRooted != null) +
                            ", priority " + (s_prioLow != null) + ", callback " + (s_cb != null) + ", CachedWorld " + (s_cachedWorld != null) + ")");
                        s_preload = false; bad++;
                    }
                    s_preloadFile = Path.Combine(s_dir, "preload.txt");
                    LoadPreloadList();
                    Add("Preload: " + s_seen.Count + " assets in preload.txt" + (s_preload ? "" : " (recording only)"));
                }

                Add(string.Format("patched {0} methods, {1} problems", ok, bad));
                Log.Info("GpFix " + Version + ": patched " + ok + " methods, " + bad + " problems -> " + s_out);
                s_writer = new Thread(Writer) { IsBackground = true, Name = "GpFixWriter" };
                s_writer.Start();
            }
            catch (Exception e) { Log.Error(e); }
        }

        public void DeInit()
        {
            s_stop = true;
            try { if (s_h != null) s_h.UnpatchAll("glidepath.gpfix"); } catch { }
            Summary();
            SavePreloadList();
            Flush();
        }

        static HarmonyMethod M(string n) { return new HarmonyMethod(typeof(GpFixMod).GetMethod(n, BindingFlags.Static | BindingFlags.NonPublic)); }

        static void ReadIni()
        {
            string p = Path.Combine(s_dir, "gpfix.ini");
            if (!File.Exists(p)) return;
            foreach (string raw in File.ReadAllLines(p))
            {
                string l = raw.Trim();
                if (l.Length == 0 || l[0] == ';' || l[0] == '#' || l[0] == '[') continue;
                int e = l.IndexOf('='); if (e < 0) continue;
                string k = l.Substring(0, e).Trim(), v = l.Substring(e + 1).Trim();
                int sc = v.IndexOf(';'); if (sc >= 0) v = v.Substring(0, sc).Trim();
                if (k.Equals("LightGC", StringComparison.OrdinalIgnoreCase)) s_lightGC = v != "0";
                else if (k.Equals("KeepUIResources", StringComparison.OrdinalIgnoreCase)) s_keepUI = v != "0";
                else if (k.Equals("SyncLoadLog", StringComparison.OrdinalIgnoreCase)) s_syncLog = v != "0";
                else if (k.Equals("Preload", StringComparison.OrdinalIgnoreCase)) s_preload = v != "0";
                else if (k.Equals("PreloadMinMs", StringComparison.OrdinalIgnoreCase))
                { double d; if (double.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d) && d >= 0) s_preloadMinMs = d; }
                else if (k.Equals("SyncLoadMinMs", StringComparison.OrdinalIgnoreCase))
                { double d; if (double.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d) && d >= 0) s_syncMinMs = d; }
            }
        }

        static double At() { return (DateTime.Now - s_procStart).TotalMilliseconds; }

        // ---------------------------------------------------------------- callers: remember who is asking
        static void PreTickGC(object __instance, out string __state)
        {
            __state = t_caller;
            s_gameTid = Thread.CurrentThread.ManagedThreadId;
            bool low = false;
            try { low = (bool)s_isLowNormal.GetValue(__instance); } catch { }
            if (low != s_lastLow) Add(string.Format("{0,10:F1} game low-memory flag {1}", At(), low ? "SET" : "cleared"));
            if (low && s_kept.Count > 0) ReleaseKept("the game reports low memory");
            if (s_preload && !low) TryPreload();
            s_lastLow = low;
            t_caller = low ? "TickGC (low memory)" : "TickGC";
        }

        static void PreBlock(out string __state)
        {
            __state = t_caller;
            t_caller = s_lastLow ? "BlockTillLevelStreaming (low memory)" : "BlockTillLevelStreaming";
        }

        static void PreCharView(out string __state)
        {
            __state = t_caller;
            t_caller = s_lastLow ? "ToggleCharacterView (low memory)" : "ToggleCharacterView";
        }

        static Exception FinCaller(Exception __exception, string __state)
        {
            t_caller = __state;
            return __exception;
        }

        // ---------------------------------------------------------------- ManualGC
        static bool PreManualGC(out long __state)
        {
            __state = Stopwatch.GetTimestamp();
            string caller = t_caller;
            bool light = s_lightGC && (caller == "TickGC" || caller == "BlockTillLevelStreaming" || caller == "ToggleCharacterView");
            if (!light)   // the game's full collection; the finalizer logs it
            {
                t_stack = caller == null ? Stack() : null;
                return true;
            }
            try
            {
                // what ManualGC does before collecting: drop pooled Niagara effects unused for 10 s
                object w = s_cachedWorld.GetValue(null);
                if (w != null && (bool)s_uobjNotEqual.Invoke(null, new object[] { w, null }))
                    s_clearNiagara.Invoke(null, new object[] { w, 10f });
            }
            catch (Exception e) { Add("LightGC: Niagara clear failed: " + e.GetType().Name + " " + e.Message); }
            Line(__state, caller, "light (collections left to the engine)");
            return false;
        }

        static Exception FinManualGC(Exception __exception, long __state, bool __runOriginal)
        {
            if (__runOriginal)
            {
                string st = t_stack; t_stack = null;
                Line(__state, t_caller ?? "other", st != null ? "full (game's own) | asked by " + st : "full (game's own)");
            }
            return __exception;
        }

        // the managed frames above ManualGC, innermost first, without GpFix's and Harmony's own
        static string Stack()
        {
            try
            {
                StackFrame[] fr = new StackTrace(1, false).GetFrames();
                if (fr == null) return "(no frames)";
                var parts = new List<string>();
                for (int i = 0; i < fr.Length && parts.Count < 14; ++i)
                {
                    MethodBase m = fr[i].GetMethod();
                    if (m == null) continue;
                    Type t = m.DeclaringType;
                    string tn = t == null ? "?" : t.FullName ?? t.Name;
                    if (tn.StartsWith("GpFix", StringComparison.Ordinal) || tn.StartsWith("HarmonyLib", StringComparison.Ordinal)) continue;
                    if (m.Name.Contains("ManualGC") && parts.Count == 0) continue;   // the patched method itself
                    parts.Add(tn + "." + m.Name);
                }
                return parts.Count == 0 ? "(no managed caller - called from native code)" : string.Join(" <- ", parts.ToArray());
            }
            catch (Exception e) { return "(stack failed: " + e.GetType().Name + ")"; }
        }

        static void Line(long start, string caller, string what)
        {
            double ms = (Stopwatch.GetTimestamp() - start) * s_tickMs;
            long heap = 0; try { heap = GC.GetTotalMemory(false); } catch { }
            Add(string.Format("{0,10:F1} ManualGC from {1}: {2}, {3:F1} ms | C# heap {4:F0} MB", At(), caller, what, ms, heap / 1048576.0));
        }

        // ---------------------------------------------------------------- KeepUIResources
        static bool PreRecycleUI(object __0)
        {
            if (!s_keepUI || s_lastLow) return true;   // low memory: let the game release as before
            int n = 0; try { ICollection c = __0 as ICollection; if (c != null) n = c.Count; } catch { }
            s_keptPages++; s_keptPaths += n;
            Add(string.Format("{0,10:F1} UI page closed: kept its {1} assets cached (release skipped)", At(), n));
            return false;
        }

        // ---------------------------------------------------------------- SyncLoadLog
        static void PreLoad(out long __state)
        {
            __state = Stopwatch.GetTimestamp();
            t_loadDepth++;
        }

        static Exception FinLoad(Exception __exception, long __state, object[] __args, MethodBase __originalMethod)
        {
            int depth = --t_loadDepth;
            try
            {
                double ms = (Stopwatch.GetTimestamp() - __state) * s_tickMs;
                bool gt = Thread.CurrentThread.ManagedThreadId == s_gameTid;
                if (depth == 0 && gt && ms >= s_preloadMinMs && __args != null && __args.Length > 0)
                {
                    string path = __args[0] as string;
                    if (!string.IsNullOrEmpty(path))
                        lock (s_seen)
                        {
                            double[] e;
                            if (!s_seen.TryGetValue(path, out e)) { s_seen[path] = new double[] { ms, 1 }; s_seenDirty = true; }
                            else { e[1]++; if (ms > e[0]) e[0] = ms; s_seenDirty = true; }
                        }
                }
                if (depth == 0)
                {
                    Interlocked.Increment(ref s_loads);
                    lock (s_lock) { s_loadMs += ms; if (gt) { s_loadsGT++; s_loadMsGT += ms; } }
                }
                if (ms >= s_syncMinMs)
                    Add(string.Format("{0,10:F1} SyncLoad {1,7:F2} ms {2}{3} {4}.{5} {6}", At(), ms, gt ? "GT" : "--",
                        depth > 0 ? " (inside another load)" : "", __originalMethod.DeclaringType.Name, __originalMethod.Name, PathOf(__args)));
            }
            catch { }
            return __exception;
        }

        static string PathOf(object[] args)
        {
            if (args == null || args.Length == 0) return "";
            object a = args[0];
            if (a == null) return "(null)";
            IList list = a as IList;
            if (list != null)
            {
                string first = list.Count > 0 && list[0] != null ? list[0].ToString() : "";
                return "[" + list.Count + " paths] " + first + (list.Count > 1 ? " ..." : "");
            }
            return a.ToString();
        }

        // ---------------------------------------------------------------- Preload
        static void LoadPreloadList()
        {
            try
            {
                if (!File.Exists(s_preloadFile)) return;
                foreach (string raw in File.ReadAllLines(s_preloadFile))
                {
                    if (raw.Length == 0 || raw[0] == ';' || raw[0] == '#') continue;
                    string[] f = raw.Split('\t');
                    if (f.Length < 1 || f[0].Length == 0) continue;
                    double ms = 0, n = 0;
                    if (f.Length > 1) double.TryParse(f[1], NumberStyles.Float, CultureInfo.InvariantCulture, out ms);
                    if (f.Length > 2) double.TryParse(f[2], NumberStyles.Float, CultureInfo.InvariantCulture, out n);
                    s_seen[f[0]] = new double[] { ms, n };
                }
            }
            catch (Exception e) { Add("Preload: preload.txt not read: " + e.Message); }
        }

        static void SavePreloadList()
        {
            if (!s_seenDirty || s_preloadFile == null) return;
            try
            {
                List<KeyValuePair<string, double[]>> l;
                lock (s_seen) { l = new List<KeyValuePair<string, double[]>>(s_seen); s_seenDirty = false; }
                l.Sort((a, b) => b.Value[0].CompareTo(a.Value[0]));
                List<string> lines = new List<string>();
                lines.Add("; GpFix preload list: assets the game loaded synchronously (blocking the game thread) - path, longest ms, times seen. Delete a line to drop it.");
                foreach (var kv in l) lines.Add(kv.Key + "\t" + kv.Value[0].ToString("F2", CultureInfo.InvariantCulture) + "\t" + kv.Value[1].ToString("F0", CultureInfo.InvariantCulture));
                File.WriteAllLines(s_preloadFile, lines.ToArray());
            }
            catch (Exception e) { Add("Preload: preload.txt not written: " + e.Message); }
        }

        // game thread (TickGC): once per world, ask for every listed asset not asked for yet
        static void TryPreload()
        {
            try
            {
                object w = s_cachedWorld.GetValue(null);
                if (w == null || ReferenceEquals(w, s_preloadWorld) || !(bool)s_uobjNotEqual.Invoke(null, new object[] { w, null })) return;
                s_preloadWorld = w;
                List<KeyValuePair<string, double[]>> l;
                lock (s_seen) l = new List<KeyValuePair<string, double[]>>(s_seen);
                l.Sort((a, b) => b.Value[0].CompareTo(a.Value[0]));
                object mgr = s_mgrGet.Invoke(null, new object[] { w });
                if (mgr == null) { Add(string.Format("{0,10:F1} Preload: no asset manager for this world yet", At())); s_preloadWorld = null; return; }
                int n = 0;
                if (s_preloadStart == 0) s_preloadStart = Stopwatch.GetTimestamp();
                foreach (var kv in l)
                {
                    if (s_requested.Contains(kv.Key)) continue;
                    s_requested.Add(kv.Key);
                    s_mgrAsync.Invoke(mgr, new object[] { kv.Key, s_cb, s_prioLow, true, null, kv.Key });
                    n++;
                }
                s_plRequested += n;
                Add(string.Format("{0,10:F1} Preload: new world - asked for {1} assets in the background ({2} asked before)", At(), n, s_requested.Count - n));
            }
            catch (Exception e) { Add("Preload: request failed: " + e.GetType().Name + " " + (e.InnerException != null ? e.InnerException.Message : e.Message)); s_preload = false; }
        }

        // the game's callback (game thread): keep what loaded
        static void OnPreloaded(object paths, object objs, object user)
        {
            try
            {
                IList ol = objs as IList;
                object o = ol != null && ol.Count > 0 ? ol[0] : null;
                if (o == null) { s_plFailed++; return; }
                string tn = o.GetType().Name;
                if (tn == "UWorld" || tn == "ULevel") { s_plSkipped++; return; }
                if ((bool)s_isRooted.Invoke(o, null)) { s_plAlready++; return; }
                s_addToRoot.Invoke(o, null);
                s_kept.Add(o);
                s_plKept++;
                if (s_plKept + s_plAlready + s_plFailed + s_plSkipped == s_plRequested)
                    Add(string.Format("{0,10:F1} Preload: done - {1} kept in memory, {2} already kept by the game, {3} not loaded, {4} skipped (worlds/levels), {5:F1} s",
                        At(), s_plKept, s_plAlready, s_plFailed, s_plSkipped, (Stopwatch.GetTimestamp() - s_preloadStart) * s_tickMs / 1000));
            }
            catch (Exception e) { s_plFailed++; Add("Preload: keep failed: " + e.GetType().Name + " " + e.Message); }
        }

        static void ReleaseKept(string why)
        {
            int n = 0;
            foreach (object o in s_kept) { try { s_removeFromRoot.Invoke(o, null); n++; } catch { } }
            s_kept.Clear();
            s_preload = false;
            Add(string.Format("{0,10:F1} Preload: let go of {1} kept assets ({2}); preloading off for this session", At(), n, why));
        }

        static void Summary()
        {
            Add(string.Format("{0,10:F1} summary: sync loads {1} ({2:F0} ms), on the game thread {3} ({4:F0} ms) | UI pages kept {5} ({6} assets)",
                At(), s_loads, s_loadMs, s_loadsGT, s_loadMsGT, s_keptPages, s_keptPaths) +
                string.Format(" | preload: asked {0}, kept {1}, already {2}, failed {3}, list {4}", s_plRequested, s_plKept, s_plAlready, s_plFailed, s_seen.Count));
        }

        // ---------------------------------------------------------------- log
        static void Add(string s) { lock (s_lock) s_lines.Add(s); }

        static void Writer()
        {
            int n = 0;
            while (!s_stop) { Thread.Sleep(2000); if (++n % 30 == 0) { Summary(); SavePreloadList(); } Flush(); }
        }

        static void Flush()
        {
            List<string> l;
            lock (s_lock) { if (s_lines.Count == 0) return; l = s_lines; s_lines = new List<string>(); }
            try { File.AppendAllText(s_out, string.Join("\n", l.ToArray()) + "\n"); } catch { }
        }
    }
}
