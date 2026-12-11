using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Reflection;
using System.Runtime;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Tizen.NUI;

namespace ForgeTube.Ui
{
    // Low-overhead UI, display, compositor VSync, and GC diagnostics logged into omega.log
    // so bug reports ("Attach the full log") show true TV VSync cadence and UI-thread hitches.
    public static class UiDiag
    {
        private const int ProbeDurationMs = 1200;
        private const int ProbeTimeoutMs = 2000;
        private const int MaxProbeSamples = 320;
        private const long SummaryIntervalMs = 30000;
        private const long SlowLogMinGapMs = 1000;

        private static readonly Stopwatch Clock = Stopwatch.StartNew();
        private static readonly double TicksToMs = 1000.0 / Stopwatch.Frequency;

        private static bool initialized;
        private static Window attachedWindow;

        // Key-handler telemetry
        private static int keyCount;
        private static int slowKey8Count;
        private static int slowKey16Count;
        private static double maxKeyMs;
        private static string maxKeyDesc = "-";
        private static long lastSlowKeyLogMs = -SlowLogMinGapMs;

        // Scroll burst detector (triggers one VSync probe during real scrolling)
        private static int scrollBurstCount;
        private static long scrollBurstStartMs;
        private static bool scrollProbeTriggered;

        // UiWork frame-pump telemetry
        private static int workTicks;
        private static int workUnits;
        private static int workOver12Count;
        private static int workGapOver35Count;
        private static double maxWorkMs;
        private static double maxWorkGapMs;
        private static long lastSlowWorkLogMs = -SlowLogMinGapMs;

        // Periodic summary + GC baseline
        private static long lastSummaryMs;
        private static int baseGc0, baseGc1, baseGc2;
        private static double baseGcPauseMs;
        private static double maxSpanMs;
        private static string maxSpanTag = "-";
        private static long lastSlowSpanLogMs = -500;
        private static string lastDefaultProbe = "-";
        private static string lastRr1Probe = "-";
        private static string lastScrollProbe = "-";

        // UpdateThread VSync probe state (arrays pre-allocated; UpdateThread writes only while probeActive == 1)
        private sealed class VsyncProbe : FrameUpdateCallbackInterface
        {
            public VsyncProbe() : base(1u) { }

            public override bool OnUpdate(FrameUpdateCallbackInterface obj, float elapsedSeconds)
            {
                if (Volatile.Read(ref probeActive) == 0)
                {
                    return false;
                }
                long now = Stopwatch.GetTimestamp();
                if (probeStartTicks == 0)
                {
                    probeStartTicks = now;
                    probeLastTicks = now;
                    return true;
                }
                double wallDt = (now - probeLastTicks) * TicksToMs;
                double daliDt = elapsedSeconds * 1000.0;
                probeLastTicks = now;
                int idx = probeCount;
                if (idx < MaxProbeSamples)
                {
                    probeWallDeltas[idx] = wallDt;
                    probeDaliDeltas[idx] = daliDt;
                    probeCount = idx + 1;
                }
                double totalMs = (now - probeStartTicks) * TicksToMs;
                if (totalMs >= ProbeDurationMs || probeCount >= MaxProbeSamples)
                {
                    Volatile.Write(ref probeActive, 0);
                    Volatile.Write(ref probeDone, 1);
                    return false;
                }
                return true;
            }
        }

        private static bool probeRunning;
        private static string probeLabel;
        private static int probeActive;
        private static int probeDone;
        private static long probeStartTicks;
        private static long probeLastTicks;
        private static long probeWallStartMs;
        private static int probeCount;
        private static readonly double[] probeWallDeltas = new double[MaxProbeSamples];
        private static readonly double[] probeDaliDeltas = new double[MaxProbeSamples];
        private static VsyncProbe activeProbe;
        private static Tizen.NUI.Timer probePollTimer;
        private static readonly List<string> pendingProbes = new List<string>();

        private static void Log(string msg)
        {
            if (BugReport.CoreLoaded)
            {
                NativeCore.Log(msg);
            }
        }

        public static void Init(Window window, IntPtr ecoreWindow)
        {
            if (initialized)
            {
                return;
            }
            initialized = true;
            attachedWindow = window;
            lastSummaryMs = Clock.ElapsedMilliseconds;
            baseGc0 = GC.CollectionCount(0);
            baseGc1 = GC.CollectionCount(1);
            baseGc2 = GC.CollectionCount(2);
            baseGcPauseMs = SafeGcPauseMs();

            try
            {
                int w = window != null ? (int)window.WindowSize.Width : 0;
                int h = window != null ? (int)window.WindowSize.Height : 0;
                Log($"nui diag: window={w}x{h} ecore=0x{ecoreWindow.ToInt64():x} gcServer={GCSettings.IsServerGC} gcLatency={GCSettings.LatencyMode} cpuCount={Environment.ProcessorCount}");

                LogScreenFeatures();
                LogGraphicsEnv();
                LogNuiReflection(window);

                // Run the isolated Wayland/DRM/gfx-lib probe off the UI thread so startup never blocks.
                Task.Run(() =>
                {
                    try
                    {
                        NativeCore.UiProbe();
                    }
                    catch (Exception ex)
                    {
                        Log("nui diag: NativeCore.UiProbe failed: " + ex.Message);
                    }
                });

                // Measure true UpdateThread VSync cadence before and after SetRenderRefreshRate(1) + MaxFrameRate(120).
                if (window != null)
                {
                    QueueVsyncProbe("startup_default");
                    QueueVsyncProbe("startup_rr1");
                }
            }
            catch (Exception ex)
            {
                Log("nui diag: init error: " + ex.Message);
            }
        }

        private static void LogScreenFeatures()
        {
            string[] keys =
            {
                "http://tizen.org/feature/screen.width",
                "http://tizen.org/feature/screen.height",
                "http://tizen.org/feature/screen.dpi",
                "http://tizen.org/feature/screen.bpp",
                "http://tizen.org/feature/opengles.version.3_2",
                "http://tizen.org/feature/opengles.version.3_1",
                "http://tizen.org/feature/opengles.version.3_0",
            };
            var sb = new StringBuilder("nui diag: screen");
            foreach (string key in keys)
            {
                string shortName = key.Substring(key.LastIndexOf('/') + 1);
                sb.Append(' ').Append(shortName).Append('=').Append(SysInfo(key));
            }
            Log(sb.ToString());
        }

        private static string SysInfo(string key)
        {
            try
            {
                if (Tizen.System.Information.TryGetValue(key, out int iv)) return iv.ToString(CultureInfo.InvariantCulture);
                if (Tizen.System.Information.TryGetValue(key, out bool bv)) return bv ? "1" : "0";
                if (Tizen.System.Information.TryGetValue(key, out string sv) && !string.IsNullOrEmpty(sv)) return sv;
            }
            catch (Exception)
            {
            }
            return "?";
        }

        private static void LogGraphicsEnv()
        {
            string[] prefixes = { "DALI_", "ECORE_", "WAYLAND_", "EGL_", "EVAS_", "TIZEN_", "DOTNET_" };
            var items = new List<string>();
            try
            {
                foreach (DictionaryEntry entry in Environment.GetEnvironmentVariables())
                {
                    string k = entry.Key as string;
                    if (string.IsNullOrEmpty(k)) continue;
                    bool match = false;
                    for (int i = 0; i < prefixes.Length; i++)
                    {
                        if (k.StartsWith(prefixes[i], StringComparison.OrdinalIgnoreCase))
                        {
                            match = true;
                            break;
                        }
                    }
                    if (!match) continue;
                    if (k.IndexOf("TOKEN", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        k.IndexOf("KEY", StringComparison.OrdinalIgnoreCase) >= 0 ||
                        k.IndexOf("SECRET", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        continue;
                    }
                    string v = (entry.Value as string) ?? "";
                    if (v.Length > 64) v = v.Substring(0, 64) + "...";
                    items.Add(k + "=" + v);
                }
            }
            catch (Exception)
            {
            }
            items.Sort(StringComparer.Ordinal);
            Log("nui diag: env=" + (items.Count > 0 ? string.Join(" ", items) : "none"));
        }

        private static void LogNuiReflection(Window window)
        {
            const BindingFlags Flags = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;
            if (window != null)
            {
                LogTypeSurface("Window", window.GetType(), window, Flags);
            }
            try
            {
                Assembly nuiAsm = typeof(Window).Assembly;
                Type adaptorType = nuiAsm.GetType("Tizen.NUI.Adaptor");
                if (adaptorType != null)
                {
                    object adaptor = null;
                    try
                    {
                        PropertyInfo instProp = adaptorType.GetProperty("Instance", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
                        if (instProp != null) adaptor = instProp.GetValue(null);
                    }
                    catch (Exception)
                    {
                    }
                    LogTypeSurface("Adaptor", adaptorType, adaptor, Flags);
                }
            }
            catch (Exception ex)
            {
                Log("nui diag: Adaptor reflect error: " + ex.Message);
            }
        }

        private static void LogTypeSurface(string tag, Type type, object instance, BindingFlags flags)
        {
            var values = new List<string>();
            var apis = new List<string>();
            try
            {
                foreach (PropertyInfo p in type.GetProperties(flags))
                {
                    if (!IsInterestingMember(p.Name)) continue;
                    apis.Add(p.Name + ":" + p.PropertyType.Name);
                    if (p.GetIndexParameters().Length == 0 && p.CanRead)
                    {
                        MethodInfo gm = p.GetGetMethod(true);
                        if (gm != null && (gm.IsStatic || instance != null))
                        {
                            try
                            {
                                object val = gm.Invoke(gm.IsStatic ? null : instance, null);
                                values.Add(p.Name + "=" + FormatVal(val));
                            }
                            catch (Exception)
                            {
                            }
                        }
                    }
                }
                foreach (MethodInfo m in type.GetMethods(flags))
                {
                    if (m.IsSpecialName || !IsInterestingMember(m.Name)) continue;
                    ParameterInfo[] ps = m.GetParameters();
                    var sig = new StringBuilder(m.Name).Append('(');
                    for (int i = 0; i < ps.Length; i++)
                    {
                        if (i > 0) sig.Append(',');
                        sig.Append(ps[i].ParameterType.Name);
                    }
                    sig.Append(')');
                    apis.Add(sig.ToString());
                    if (ps.Length == 0 && m.ReturnType != typeof(void) &&
                        (m.Name.StartsWith("Get", StringComparison.Ordinal) || m.Name.StartsWith("Is", StringComparison.Ordinal)) &&
                        (m.IsStatic || instance != null))
                    {
                        try
                        {
                            object val = m.Invoke(m.IsStatic ? null : instance, null);
                            values.Add(m.Name + "=" + FormatVal(val));
                        }
                        catch (Exception)
                        {
                        }
                    }
                }
            }
            catch (Exception ex)
            {
                Log($"nui diag: {tag} reflect failed: {ex.Message}");
            }
            if (values.Count > 0)
            {
                Log($"nui diag: {tag} values: " + string.Join(" ", values));
            }
            if (apis.Count > 0)
            {
                apis.Sort(StringComparer.Ordinal);
                int limit = Math.Min(apis.Count, 28);
                Log($"nui diag: {tag} apis({apis.Count}): " + string.Join(" ", apis.GetRange(0, limit)));
            }
        }

        private static bool IsInterestingMember(string name)
        {
            return name.IndexOf("Refresh", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Frame", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Rate", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Render", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Vsync", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Interval", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Dpi", StringComparison.OrdinalIgnoreCase) >= 0 ||
                   name.IndexOf("Screen", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        private static string FormatVal(object v)
        {
            if (v == null) return "null";
            if (v is Size s) return $"{(int)s.Width}x{(int)s.Height}";
            if (v is Vector2 v2) return $"{v2.X:0.##}x{v2.Y:0.##}";
            Type t = v.GetType();
            PropertyInfo pw = t.GetProperty("Width");
            PropertyInfo ph = t.GetProperty("Height");
            if (pw != null && ph != null)
            {
                try { return $"{pw.GetValue(v)}x{ph.GetValue(v)}"; } catch (Exception) { }
            }
            string str = v.ToString() ?? "null";
            str = str.Replace('\n', ' ').Replace('\r', ' ').Replace('\'', '_');
            return str.Length > 48 ? str.Substring(0, 48) + "..." : str;
        }

        // ---- True DALi UpdateThread VSync probe (FrameUpdateCallbackInterface) ----

        private static void ApplyFullRefreshRate()
        {
            try
            {
                const BindingFlags Flags = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;
                Type adaptorType = typeof(Window).Assembly.GetType("Tizen.NUI.Adaptor");
                if (adaptorType == null)
                {
                    Log("nui vsync: Adaptor type not found");
                    return;
                }
                PropertyInfo instProp = adaptorType.GetProperty("Instance", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
                object adaptor = instProp != null ? instProp.GetValue(null) : null;
                if (adaptor == null)
                {
                    Log("nui vsync: Adaptor.Instance is null");
                    return;
                }
                MethodInfo setRr = adaptorType.GetMethod("SetRenderRefreshRate", Flags, null, new[] { typeof(uint) }, null);
                MethodInfo setMax = adaptorType.GetMethod("SetMaximumRenderFrameRate", Flags, null, new[] { typeof(float) }, null);
                setRr?.Invoke(adaptor, new object[] { 1u });
                setMax?.Invoke(adaptor, new object[] { 120f });
                Log($"nui vsync: applied SetRenderRefreshRate(1)={setRr != null} SetMaximumRenderFrameRate(120)={setMax != null}");
            }
            catch (Exception ex)
            {
                Log("nui vsync: ApplyFullRefreshRate error: " + ex.Message);
            }
        }

        private static void QueueVsyncProbe(string label)
        {
            if (attachedWindow == null) return;
            pendingProbes.Add(label);
            if (!probeRunning)
            {
                StartNextVsyncProbe();
            }
        }

        private static void StartNextVsyncProbe()
        {
            if (probeRunning || pendingProbes.Count == 0 || attachedWindow == null)
            {
                return;
            }
            probeLabel = pendingProbes[0];
            pendingProbes.RemoveAt(0);

            if (probeLabel == "startup_rr1")
            {
                ApplyFullRefreshRate();
            }

            try
            {
                probeRunning = true;
                probeCount = 0;
                probeStartTicks = 0;
                probeLastTicks = 0;
                probeWallStartMs = Clock.ElapsedMilliseconds;
                Volatile.Write(ref probeDone, 0);
                Volatile.Write(ref probeActive, 1);

                activeProbe = new VsyncProbe();
                attachedWindow.AddFrameUpdateCallback(activeProbe);
                attachedWindow.KeepRendering((ProbeDurationMs + 150) / 1000f);

                probePollTimer = new Tizen.NUI.Timer(120);
                probePollTimer.Tick += OnProbePollTick;
                probePollTimer.Start();
            }
            catch (Exception ex)
            {
                Log($"nui vsync probe ({probeLabel}) start failed: {ex.Message}");
                CleanupProbe();
                StartNextVsyncProbe();
            }
        }

        private static bool OnProbePollTick(object sender, Tizen.NUI.Timer.TickEventArgs e)
        {
            if (!probeRunning)
            {
                return false;
            }
            if (Volatile.Read(ref probeDone) != 0 || Clock.ElapsedMilliseconds - probeWallStartMs >= ProbeTimeoutMs)
            {
                FinishVsyncProbe();
                return false;
            }
            return true;
        }

        private static void FinishVsyncProbe()
        {
            string label = probeLabel;
            Volatile.Write(ref probeActive, 0);
            long elapsedMs = Clock.ElapsedMilliseconds - probeWallStartMs;

            // Remove callback before reading arrays so UpdateThread cannot race on them.
            if (activeProbe != null)
            {
                try { attachedWindow?.RemoveFrameUpdateCallback(activeProbe); } catch (Exception) { }
            }

            int n = probeCount;
            string result;
            if (n >= 2)
            {
                double[] wall = new double[n];
                double[] dali = new double[n];
                Array.Copy(probeWallDeltas, wall, n);
                Array.Copy(probeDaliDeltas, dali, n);
                double wallSum = 0;
                int over10 = 0, over20 = 0;
                for (int i = 0; i < n; i++)
                {
                    double d = wall[i];
                    wallSum += d;
                    if (d > 10.0) over10++;
                    if (d > 20.0) over20++;
                }
                Array.Sort(wall);
                Array.Sort(dali);
                double hz = wallSum > 0 ? (n * 1000.0 / wallSum) : 0.0;
                result = string.Format(
                    CultureInfo.InvariantCulture,
                    "frames={0} hz={1:F1} wall_ms={2:F1}/{3:F1}/{4:F1}/{5:F1} dali_ms={6:F1}/{7:F1}/{8:F1}/{9:F1} over10ms={10} over20ms={11} dur={12}ms",
                    n, hz,
                    wall[0], wall[n / 2], wall[Math.Min(n - 1, (int)(n * 0.95))], wall[n - 1],
                    dali[0], dali[n / 2], dali[Math.Min(n - 1, (int)(n * 0.95))], dali[n - 1],
                    over10, over20, elapsedMs);
            }
            else
            {
                result = string.Format(CultureInfo.InvariantCulture, "frames={0} dur={1}ms", n, elapsedMs);
            }

            Log($"nui vsync probe ({label}): {result}");
            if (label == "startup_default") lastDefaultProbe = result;
            else if (label == "startup_rr1") lastRr1Probe = result;
            else lastScrollProbe = result;

            CleanupProbe();
            StartNextVsyncProbe();
        }

        private static void CleanupProbe()
        {
            probeRunning = false;
            Volatile.Write(ref probeActive, 0);
            if (probePollTimer != null)
            {
                try { probePollTimer.Stop(); probePollTimer.Dispose(); } catch (Exception) { }
                probePollTimer = null;
            }
            if (activeProbe != null)
            {
                try { attachedWindow?.RemoveFrameUpdateCallback(activeProbe); } catch (Exception) { }
                try { activeProbe.Dispose(); } catch (Exception) { }
                activeProbe = null;
            }
        }

        // ---- Continuous UI-thread, scroll, and GC telemetry ----

        public static void RecordKey(string key, string screen, double elapsedMs, int dGc0, int dGc1, int dGc2)
        {
            keyCount++;
            if (elapsedMs >= 8.0) slowKey8Count++;
            if (elapsedMs >= 16.0) slowKey16Count++;
            if (elapsedMs > maxKeyMs)
            {
                maxKeyMs = elapsedMs;
                maxKeyDesc = $"{screen}:{key}";
            }

            long now = Clock.ElapsedMilliseconds;
            if (elapsedMs >= 16.0 && now - lastSlowKeyLogMs >= SlowLogMinGapMs)
            {
                lastSlowKeyLogMs = now;
                Log(string.Format(CultureInfo.InvariantCulture,
                    "nui slow key: screen={0} key={1} ms={2:F1} gc=+{3}/+{4}/+{5}",
                    screen, key, elapsedMs, dGc0, dGc1, dGc2));
            }

            // Trigger one live VSync probe during the first real browsing scroll burst.
            if (!scrollProbeTriggered && attachedWindow != null && screen != "PlayerScreen" &&
                (key == "Down" || key == "Up" || key == "Left" || key == "Right"))
            {
                if (now - scrollBurstStartMs > 2500)
                {
                    scrollBurstStartMs = now;
                    scrollBurstCount = 1;
                }
                else if (++scrollBurstCount >= 5)
                {
                    scrollProbeTriggered = true;
                    QueueVsyncProbe("scroll");
                }
            }

            MaybePeriodicSummary(now);
        }

        public static void RecordUiWork(double tickGapMs, double workMs, int units, bool moving)
        {
            workTicks++;
            workUnits += units;
            if (workMs > maxWorkMs) maxWorkMs = workMs;
            if (tickGapMs > maxWorkGapMs) maxWorkGapMs = tickGapMs;
            if (workMs > 12.0) workOver12Count++;
            if (tickGapMs > 35.0) workGapOver35Count++;

            long now = Clock.ElapsedMilliseconds;
            if ((workMs >= 20.0 || tickGapMs >= 80.0) && now - lastSlowWorkLogMs >= SlowLogMinGapMs)
            {
                lastSlowWorkLogMs = now;
                Log(string.Format(CultureInfo.InvariantCulture,
                    "nui slow tick: work={0:F1}ms gap={1:F1}ms units={2} moving={3}",
                    workMs, tickGapMs, units, moving ? 1 : 0));
            }

            MaybePeriodicSummary(now);
        }

        public static void RecordSpan(string tag, double elapsedMs)
        {
            if (elapsedMs > maxSpanMs)
            {
                maxSpanMs = elapsedMs;
                maxSpanTag = tag;
            }
            long now = Clock.ElapsedMilliseconds;
            if (elapsedMs >= 12.0 && now - lastSlowSpanLogMs >= 500)
            {
                lastSlowSpanLogMs = now;
                Log(string.Format(CultureInfo.InvariantCulture,
                    "nui span: {0} ms={1:F1}", tag, elapsedMs));
            }
        }

        public static void RecordNav(string op, string screen, double elapsedMs, int dGc0, int dGc1, int dGc2)
        {
            Log(string.Format(CultureInfo.InvariantCulture,
                "nui nav: op={0} screen={1} ms={2:F1} gc=+{3}/+{4}/+{5}",
                op, screen, elapsedMs, dGc0, dGc1, dGc2));
        }

        private static void MaybePeriodicSummary(long nowMs)
        {
            if (nowMs - lastSummaryMs >= SummaryIntervalMs && (keyCount > 0 || workTicks > 0))
            {
                FlushSummary("periodic");
            }
        }

        public static void FlushSummary(string reason)
        {
            if (!BugReport.CoreLoaded)
            {
                return;
            }
            try
            {
                long now = Clock.ElapsedMilliseconds;
                int g0 = GC.CollectionCount(0), g1 = GC.CollectionCount(1), g2 = GC.CollectionCount(2);
                double pauseMs = SafeGcPauseMs();
                double heapMb = GC.GetTotalMemory(false) / (1024.0 * 1024.0);
                double wsMb = 0.0;
                try { wsMb = Process.GetCurrentProcess().WorkingSet64 / (1024.0 * 1024.0); } catch (Exception) { }

                Log(string.Format(CultureInfo.InvariantCulture,
                    "nui summary ({0}): keys={1} slow8={2} slow16={3} maxKey={4:F1}ms({5}) maxSpan={6:F1}ms({7}) workTicks={8} units={9} workOver12={10} gapOver35={11} maxWork={12:F1}ms maxGap={13:F1}ms gc=+{14}/+{15}/+{16} gcPause=+{17:F1}ms heap={18:F1}MB ws={19:F1}MB",
                    reason, keyCount, slowKey8Count, slowKey16Count, maxKeyMs, maxKeyDesc, maxSpanMs, maxSpanTag,
                    workTicks, workUnits, workOver12Count, workGapOver35Count, maxWorkMs, maxWorkGapMs,
                    g0 - baseGc0, g1 - baseGc1, g2 - baseGc2, pauseMs - baseGcPauseMs, heapMb, wsMb));
                if (reason == "report")
                {
                    Log($"nui probes: default=[{lastDefaultProbe}] rr1=[{lastRr1Probe}] scroll=[{lastScrollProbe}]");
                }

                // Reset rolling window counters so each summary reflects recent activity.
                lastSummaryMs = now;
                keyCount = slowKey8Count = slowKey16Count = 0;
                maxKeyMs = 0;
                maxKeyDesc = "-";
                maxSpanMs = 0;
                maxSpanTag = "-";
                workTicks = workUnits = workOver12Count = workGapOver35Count = 0;
                maxWorkMs = maxWorkGapMs = 0;
                baseGc0 = g0;
                baseGc1 = g1;
                baseGc2 = g2;
                baseGcPauseMs = pauseMs;
            }
            catch (Exception)
            {
            }
        }

        private static double SafeGcPauseMs()
        {
            try
            {
                return GC.GetTotalPauseDuration().TotalMilliseconds;
            }
            catch (Exception)
            {
                return 0.0;
            }
        }
    }
}
