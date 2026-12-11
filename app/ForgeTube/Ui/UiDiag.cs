using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Reflection;
using System.Runtime;
using System.Text;
using System.Threading.Tasks;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    // Low-overhead UI, display, compositor refresh-rate, and GC diagnostics logged into omega.log
    // so bug reports ("Attach the full log") show real TV refresh rate, frame cadence, and UI hitches.
    public static class UiDiag
    {
        private const int ProbeDurationMs = 1200;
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

        // Scroll burst detector (triggers one render-cadence probe during real scrolling)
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
        private static string lastIdleProbe = "-";
        private static string lastScrollProbe = "-";

        // Live DALi render-callback probe state (UI thread only)
        private static bool probeRunning;
        private static string probeLabel;
        private static string probeMethodName;
        private static MethodInfo probeRegisterMethod;
        private static Delegate probeCallbackDelegate;
        private static View probeView;
        private static Animation probeAnim;
        private static int probeNextId = 1;
        private static long probeStartTicks;
        private static long probeLastTicks;
        private static readonly List<double> probeDeltas = new List<double>(MaxProbeSamples);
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

                // Measure live render/presentation cadence right after startup settles.
                if (window != null)
                {
                    QueueRenderProbes(window, "startup");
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
                    // Skip anything that looks like a credential or session token.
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
                // Keep log line readable even if DALi exposes many overloads.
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

        // ---- Live DALi frame-callback cadence probe (startup + first scroll burst) ----

        private static void QueueRenderProbes(Window window, string phase)
        {
            if (window == null) return;
            MethodInfo presented = FindFrameCallbackMethod(window.GetType(), "AddFramePresentedCallback");
            MethodInfo rendered = FindFrameCallbackMethod(window.GetType(), "AddFrameRenderedCallback");
            if (presented == null && rendered == null)
            {
                Log($"nui render probe ({phase}): no AddFrameRenderedCallback/AddFramePresentedCallback(Delegate, int) on Window");
                return;
            }
            if (presented != null) pendingProbes.Add(phase + ":AddFramePresentedCallback");
            if (rendered != null) pendingProbes.Add(phase + ":AddFrameRenderedCallback");
            if (!probeRunning)
            {
                StartNextRenderProbe();
            }
        }

        private static MethodInfo FindFrameCallbackMethod(Type windowType, string name)
        {
            const BindingFlags Flags = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic;
            foreach (MethodInfo m in windowType.GetMethods(Flags))
            {
                if (m.Name != name) continue;
                ParameterInfo[] ps = m.GetParameters();
                if (ps.Length == 2 && typeof(Delegate).IsAssignableFrom(ps[0].ParameterType) && ps[1].ParameterType == typeof(int))
                {
                    MethodInfo invoke = ps[0].ParameterType.GetMethod("Invoke");
                    ParameterInfo[] cbPs = invoke != null ? invoke.GetParameters() : null;
                    if (cbPs != null && cbPs.Length == 1 && cbPs[0].ParameterType == typeof(int) && invoke.ReturnType == typeof(void))
                    {
                        return m;
                    }
                }
            }
            return null;
        }

        private static void StartNextRenderProbe()
        {
            if (probeRunning || pendingProbes.Count == 0 || attachedWindow == null)
            {
                return;
            }
            string item = pendingProbes[0];
            pendingProbes.RemoveAt(0);
            int sep = item.IndexOf(':');
            probeLabel = sep > 0 ? item.Substring(0, sep) : "probe";
            probeMethodName = sep > 0 ? item.Substring(sep + 1) : item;

            probeRegisterMethod = FindFrameCallbackMethod(attachedWindow.GetType(), probeMethodName);
            if (probeRegisterMethod == null)
            {
                StartNextRenderProbe();
                return;
            }

            try
            {
                Type cbType = probeRegisterMethod.GetParameters()[0].ParameterType;
                MethodInfo handler = typeof(UiDiag).GetMethod(nameof(OnProbeFrameCallback), BindingFlags.Static | BindingFlags.NonPublic);
                probeCallbackDelegate = Delegate.CreateDelegate(cbType, handler);

                probeRunning = true;
                probeDeltas.Clear();
                probeStartTicks = Stopwatch.GetTimestamp();
                probeLastTicks = 0;

                // Tiny 1x1 near-invisible pixel moving across X=0..240 over 1.2s forces a genuine 1x1 dirty rect
                // every VSync so DALI_DISABLE_PARTIAL_UPDATE=0 renders and presents every frame.
                probeView = new View
                {
                    Size = new Size(1, 1),
                    Position = new Position(0, 0),
                    BackgroundColor = new Color(1f, 1f, 1f, 0.05f),
                    Opacity = 0.05f,
                };
                attachedWindow.Add(probeView);

                ArmProbeCallback();

                probeAnim = new Animation(ProbeDurationMs);
                probeAnim.AnimateTo(probeView, "PositionX", 240f);
                probeAnim.Finished += (s, e) => UiGuard.Run("UiDiag.probeEnd", FinishRenderProbe);
                probeAnim.Play();
            }
            catch (Exception ex)
            {
                Log($"nui render probe ({probeLabel}/{probeMethodName}) start failed: {ex.Message}");
                CleanupProbe();
                StartNextRenderProbe();
            }
        }

        private static void ArmProbeCallback()
        {
            if (!probeRunning || attachedWindow == null || probeRegisterMethod == null || probeCallbackDelegate == null)
            {
                return;
            }
            int id = probeNextId++;
            probeRegisterMethod.Invoke(attachedWindow, new object[] { probeCallbackDelegate, id });
        }

        private static void OnProbeFrameCallback(int frameId)
        {
            if (!probeRunning)
            {
                return;
            }
            long now = Stopwatch.GetTimestamp();
            if (probeLastTicks != 0 && probeDeltas.Count < MaxProbeSamples)
            {
                probeDeltas.Add((now - probeLastTicks) * TicksToMs);
            }
            probeLastTicks = now;
            try
            {
                ArmProbeCallback();
            }
            catch (Exception)
            {
            }
        }

        private static void FinishRenderProbe()
        {
            string label = probeLabel;
            string method = probeMethodName;
            double totalMs = (Stopwatch.GetTimestamp() - probeStartTicks) * TicksToMs;
            int n = probeDeltas.Count;
            string result;
            if (n >= 2)
            {
                probeDeltas.Sort();
                double min = probeDeltas[0];
                double p50 = probeDeltas[n / 2];
                double p95 = probeDeltas[Math.Min(n - 1, (int)(n * 0.95))];
                double max = probeDeltas[n - 1];
                double sum = 0;
                int over10 = 0, over20 = 0;
                for (int i = 0; i < n; i++)
                {
                    double d = probeDeltas[i];
                    sum += d;
                    if (d > 10.0) over10++;
                    if (d > 20.0) over20++;
                }
                double hz = sum > 0 ? (n * 1000.0 / sum) : 0.0;
                result = string.Format(
                    CultureInfo.InvariantCulture,
                    "frames={0} hz={1:0.0} dt_ms={2:0.0}/{3:0.0}/{4:0.0}/{5:0.0} over10ms={6} over20ms={7} dur={8:0}ms",
                    n, hz, min, p50, p95, max, over10, over20, totalMs);
            }
            else
            {
                result = string.Format(CultureInfo.InvariantCulture, "frames={0} dur={1:0}ms", n, totalMs);
            }
            Log($"nui render probe ({label}/{method}): {result}");
            if (label == "startup") lastIdleProbe = method + ":" + result;
            else lastScrollProbe = method + ":" + result;

            CleanupProbe();
            StartNextRenderProbe();
        }

        private static void CleanupProbe()
        {
            probeRunning = false;
            if (probeAnim != null)
            {
                try { probeAnim.Stop(); probeAnim.Dispose(); } catch (Exception) { }
                probeAnim = null;
            }
            if (probeView != null)
            {
                try { attachedWindow?.Remove(probeView); probeView.Dispose(); } catch (Exception) { }
                probeView = null;
            }
            probeRegisterMethod = null;
            probeCallbackDelegate = null;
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
                    "nui slow key: screen={0} key={1} ms={2:0.0} gc=+{3}/+{4}/+{5}",
                    screen, key, elapsedMs, dGc0, dGc1, dGc2));
            }

            // Trigger one live render-cadence probe during the first real browsing scroll burst.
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
                    QueueRenderProbes(attachedWindow, "scroll");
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
                    "nui slow tick: work={0:0.0}ms gap={1:0.0}ms units={2} moving={3}",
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
                    "nui span: {0} ms={1:0.0}", tag, elapsedMs));
            }
        }

        public static void RecordNav(string op, string screen, double elapsedMs, int dGc0, int dGc1, int dGc2)
        {
            Log(string.Format(CultureInfo.InvariantCulture,
                "nui nav: op={0} screen={1} ms={2:0.0} gc=+{3}/+{4}/+{5}",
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
                    "nui summary ({0}): keys={1} slow8={2} slow16={3} maxKey={4:0.0}ms({5}) maxSpan={6:0.0}ms({7}) workTicks={8} units={9} workOver12={10} gapOver35={11} maxWork={12:0.0}ms maxGap={13:0.0}ms gc=+{14}/+{15}/+{16} gcPause=+{17:0.0}ms heap={18:0.0}MB ws={19:0.0}MB",
                    reason, keyCount, slowKey8Count, slowKey16Count, maxKeyMs, maxKeyDesc, maxSpanMs, maxSpanTag,
                    workTicks, workUnits, workOver12Count, workGapOver35Count, maxWorkMs, maxWorkGapMs,
                    g0 - baseGc0, g1 - baseGc1, g2 - baseGc2, pauseMs - baseGcPauseMs, heapMb, wsMb));
                if (reason == "report")
                {
                    Log($"nui probes: startup=[{lastIdleProbe}] scroll=[{lastScrollProbe}]");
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
