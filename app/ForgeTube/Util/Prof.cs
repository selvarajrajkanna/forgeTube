using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Runtime;
using System.Text;
using System.Threading;
using Tizen.NUI;

namespace ForgeTube.Util
{
    // Silent, zero-log-pollution in-memory profiler for ForgeTube's managed UI, GC, VSync, and screen lifecycles.
    // Collects lock-free/low-overhead 48-bucket half-step microsecond histograms and dumps one compact table into
    // BugReport.FullText() ("Attach the full log") without ever writing debug chatter into omega.log.
    public static class Prof
    {
        private const int Buckets = 48;
        private const int MaxVsyncSamples = 200;
        private const int VsyncDurationMs = 1200;
        private const int VsyncTimeoutMs = 2000;

        private static readonly Stopwatch Clock = Stopwatch.StartNew();
        private static readonly double TicksToUs = 1_000_000.0 / Stopwatch.Frequency;
        private static readonly double TicksToMs = 1000.0 / Stopwatch.Frequency;

        private sealed class Slot
        {
            public readonly string Name;
            public long Count;
            public long TotalUs;
            public long MinUs = long.MaxValue;
            public long MaxUs;
            public long Over20Ms;
            public readonly long[] Hist = new long[Buckets];

            public Slot(string name) { Name = name; }

            public void RecordUs(long us)
            {
                if (us < 0) us = 0;
                Count++;
                TotalUs += us;
                if (us < MinUs) MinUs = us;
                if (us > MaxUs) MaxUs = us;
                if (us >= 20000) Over20Ms++;
                Hist[BucketFor(us)]++;
            }

            public double PercentileMs(double pct)
            {
                if (Count == 0) return 0.0;
                double minMs = MinUs <= MaxUs ? MinUs / 1000.0 : 0.0;
                double maxMs = MaxUs / 1000.0;
                long target = Math.Max(1, (long)(Count * pct));
                long acc = 0;
                for (int b = 0; b < Buckets; b++)
                {
                    acc += Hist[b];
                    if (acc >= target) return Math.Clamp(BucketMidMs(b), minMs, maxMs);
                }
                return maxMs;
            }
        }

        private static readonly object Gate = new object();
        private static readonly Dictionary<string, Slot> Slots = new Dictionary<string, Slot>(64, StringComparer.Ordinal);
        private static readonly Dictionary<string, long> Counters = new Dictionary<string, long>(32, StringComparer.Ordinal);

        // Passive DALi UpdateThread VSync baseline (no Adaptor mutation; startup + first scroll burst).
        private sealed class VsyncSampler : FrameUpdateCallbackInterface
        {
            public VsyncSampler() : base(1u) { }

            public override bool OnUpdate(FrameUpdateCallbackInterface obj, float elapsedSeconds)
            {
                if (Volatile.Read(ref vsyncActive) == 0) return false;
                long now = Stopwatch.GetTimestamp();
                if (vsyncStartTicks == 0)
                {
                    vsyncStartTicks = now;
                    vsyncLastTicks = now;
                    return true;
                }
                double wallMs = (now - vsyncLastTicks) * TicksToMs;
                double daliMs = elapsedSeconds * 1000.0;
                vsyncLastTicks = now;
                int idx = vsyncCount;
                if (idx < MaxVsyncSamples)
                {
                    vsyncWall[idx] = wallMs;
                    vsyncDali[idx] = daliMs;
                    vsyncCount = idx + 1;
                }
                if ((now - vsyncStartTicks) * TicksToMs >= VsyncDurationMs || vsyncCount >= MaxVsyncSamples)
                {
                    Volatile.Write(ref vsyncActive, 0);
                    Volatile.Write(ref vsyncDone, 1);
                    return false;
                }
                return true;
            }
        }

        private static Window attachedWindow;
        private static bool vsyncRunning;
        private static string vsyncLabel;
        private static int vsyncActive, vsyncDone, vsyncCount;
        private static long vsyncStartTicks, vsyncLastTicks, vsyncWallStartMs;
        private static readonly double[] vsyncWall = new double[MaxVsyncSamples];
        private static readonly double[] vsyncDali = new double[MaxVsyncSamples];
        private static VsyncSampler activeSampler;
        private static Tizen.NUI.Timer vsyncTimer;
        private static readonly List<string> pendingVsync = new List<string>();
        private static string startupVsync = "-";
        private static string scrollVsync = "-";
        private static bool scrollVsyncQueued;
        private static int scrollBurstCount;
        private static long scrollBurstStartMs;

        private static int BucketFor(long us)
        {
            if (us < 50) return 0;
            long u = us / 25;
            int k = 0;
            for (long tmp = u; tmp > 1; tmp >>= 1) k++;
            int half = (int)((u >> (k - 1)) & 1L);
            int b = 2 * (k - 1) + 1 + half;
            return b < Buckets ? b : (Buckets - 1);
        }

        private static double BucketMidMs(int b)
        {
            if (b <= 0) return 0.025;
            if (b >= Buckets - 1) return (25.0 * (1L << (Buckets / 2))) / 1000.0;
            int k = (b + 1) / 2;
            int half = (b - 1) & 1;
            double baseUs = 25.0 * (1L << k);
            return (baseUs * (half != 0 ? 1.75 : 1.25)) / 1000.0;
        }

        public static long Now() => Stopwatch.GetTimestamp();

        public static void RecordTicks(string name, long startTicks)
        {
            long us = (long)((Stopwatch.GetTimestamp() - startTicks) * TicksToUs);
            RecordUs(name, us);
        }

        public static void RecordMs(string name, double ms)
        {
            RecordUs(name, (long)(ms * 1000.0));
        }

        public static void RecordUs(string name, long us)
        {
            lock (Gate)
            {
                if (!Slots.TryGetValue(name, out Slot s))
                {
                    s = new Slot(name);
                    Slots[name] = s;
                }
                s.RecordUs(us);
            }
        }

        public static void Count(string name, long delta = 1)
        {
            lock (Gate)
            {
                Counters.TryGetValue(name, out long cur);
                Counters[name] = cur + delta;
            }
        }

        public readonly struct ScopeToken : IDisposable
        {
            private readonly string name;
            private readonly long t0;
            public ScopeToken(string name)
            {
                this.name = name;
                t0 = Stopwatch.GetTimestamp();
            }
            public void Dispose() => RecordTicks(name, t0);
        }

        public static ScopeToken Scope(string name) => new ScopeToken(name);

        // Attach once after Window is ready to capture a clean startup VSync baseline and one scroll VSync sample.
        public static void AttachWindow(Window window)
        {
            if (attachedWindow != null || window == null) return;
            attachedWindow = window;
            QueueVsync("startup");
        }

        public static void OnNavigationKey(string key, string screenName)
        {
            if (scrollVsyncQueued || attachedWindow == null || screenName == "PlayerScreen") return;
            if (key != "Down" && key != "Up" && key != "Left" && key != "Right") return;
            long now = Clock.ElapsedMilliseconds;
            if (now - scrollBurstStartMs > 2500)
            {
                scrollBurstStartMs = now;
                scrollBurstCount = 1;
            }
            else if (++scrollBurstCount >= 5)
            {
                scrollVsyncQueued = true;
                QueueVsync("scroll");
            }
        }

        private static void QueueVsync(string label)
        {
            if (attachedWindow == null) return;
            pendingVsync.Add(label);
            if (!vsyncRunning) StartNextVsync();
        }

        private static void StartNextVsync()
        {
            if (vsyncRunning || pendingVsync.Count == 0 || attachedWindow == null) return;
            vsyncLabel = pendingVsync[0];
            pendingVsync.RemoveAt(0);
            try
            {
                vsyncRunning = true;
                vsyncCount = 0;
                vsyncStartTicks = 0;
                vsyncLastTicks = 0;
                vsyncWallStartMs = Clock.ElapsedMilliseconds;
                Volatile.Write(ref vsyncDone, 0);
                Volatile.Write(ref vsyncActive, 1);

                activeSampler = new VsyncSampler();
                attachedWindow.AddFrameUpdateCallback(activeSampler);
                attachedWindow.KeepRendering((VsyncDurationMs + 150) / 1000f);

                vsyncTimer = new Tizen.NUI.Timer(150);
                vsyncTimer.Tick += OnVsyncPoll;
                vsyncTimer.Start();
            }
            catch (Exception)
            {
                CleanupVsync();
            }
        }

        private static bool OnVsyncPoll(object sender, Tizen.NUI.Timer.TickEventArgs e)
        {
            if (!vsyncRunning) return false;
            if (Volatile.Read(ref vsyncDone) != 0 || Clock.ElapsedMilliseconds - vsyncWallStartMs >= VsyncTimeoutMs)
            {
                FinishVsync();
                return false;
            }
            return true;
        }

        private static void FinishVsync()
        {
            string label = vsyncLabel;
            Volatile.Write(ref vsyncActive, 0);
            if (activeSampler != null)
            {
                try { attachedWindow?.RemoveFrameUpdateCallback(activeSampler); } catch (Exception) { }
            }
            int n = vsyncCount;
            string res;
            if (n >= 2)
            {
                double[] wall = new double[n];
                double[] dali = new double[n];
                Array.Copy(vsyncWall, wall, n);
                Array.Copy(vsyncDali, dali, n);
                double sum = 0;
                int over20 = 0;
                for (int i = 0; i < n; i++)
                {
                    sum += wall[i];
                    if (wall[i] > 20.0) over20++;
                }
                Array.Sort(wall);
                Array.Sort(dali);
                double p50 = wall[n / 2];
                // Adaptive frame budget: 60 Hz (~16.7 ms) -> 20 ms, 50 Hz (~20.0 ms, e.g. PAL regions) -> 25 ms,
                // otherwise 1.25x median so a healthy 50 Hz panel does not falsely flag normal frames as drops.
                double budgetMs = p50 <= 18.0 ? 20.0 : (p50 <= 22.0 ? 25.0 : p50 * 1.25);
                int drops = 0;
                for (int i = 0; i < n; i++)
                {
                    if (wall[i] > budgetMs) drops++;
                }
                double hz = sum > 0 ? (n * 1000.0 / sum) : 0.0;
                res = string.Format(
                    CultureInfo.InvariantCulture,
                    "frames={0} hz={1:F1} wall={2:F1}/{3:F1}/{4:F1}/{5:F1}ms dali_p50={6:F1}ms budget={7:F1}ms drop={8} drop20={9}",
                    n, hz, wall[0], p50, wall[Math.Min(n - 1, (int)(n * 0.95))], wall[n - 1], dali[n / 2], budgetMs, drops, over20);
            }
            else
            {
                res = $"frames={n}";
            }
            if (label == "startup") startupVsync = res;
            else scrollVsync = res;

            CleanupVsync();
            StartNextVsync();
        }

        private static void CleanupVsync()
        {
            vsyncRunning = false;
            Volatile.Write(ref vsyncActive, 0);
            if (vsyncTimer != null)
            {
                try { vsyncTimer.Stop(); vsyncTimer.Dispose(); } catch (Exception) { }
                vsyncTimer = null;
            }
            if (activeSampler != null)
            {
                try { attachedWindow?.RemoveFrameUpdateCallback(activeSampler); } catch (Exception) { }
                try { activeSampler.Dispose(); } catch (Exception) { }
                activeSampler = null;
            }
        }

        public static string DumpManaged()
        {
            var sb = new StringBuilder(2048);
            double uptimeS = Clock.ElapsedMilliseconds / 1000.0;
            int g0 = GC.CollectionCount(0), g1 = GC.CollectionCount(1), g2 = GC.CollectionCount(2);
            double heapMb = GC.GetTotalMemory(false) / (1024.0 * 1024.0);
            double pauseMs = 0.0;
            try { pauseMs = GC.GetTotalPauseDuration().TotalMilliseconds; } catch (Exception) { }
            double wsMb = 0.0, cpuMs = 0.0;
            try
            {
                using Process p = Process.GetCurrentProcess();
                wsMb = p.WorkingSet64 / (1024.0 * 1024.0);
                cpuMs = p.TotalProcessorTime.TotalMilliseconds;
            }
            catch (Exception) { }
            GCMemoryInfo gci = GC.GetGCMemoryInfo();

            sb.AppendFormat(CultureInfo.InvariantCulture,
                "uptime={0:F1}s gc={1}/{2}/{3} gcPause={4:F1}ms pausePct={5:F2}% heap={6:F1}MB committed={7:F1}MB ws={8:F1}MB procCpu={9:F0}ms gcMode={10}/{11}\n",
                uptimeS, g0, g1, g2, pauseMs, gci.PauseTimePercentage, heapMb,
                gci.TotalCommittedBytes / (1024.0 * 1024.0), wsMb, cpuMs,
                GCSettings.IsServerGC ? "Server" : "Workstation", GCSettings.LatencyMode);
            sb.AppendLine($"vsync: startup=[{startupVsync}] scroll=[{scrollVsync}]");

            List<Slot> rows;
            List<KeyValuePair<string, long>> ctrs;
            lock (Gate)
            {
                rows = new List<Slot>(Slots.Values);
                ctrs = new List<KeyValuePair<string, long>>(Counters);
            }
            rows.Sort((a, b) => b.TotalUs.CompareTo(a.TotalUs));
            if (rows.Count > 0)
            {
                sb.AppendLine("metric                          count   total_ms   avg_ms   p50_ms   p95_ms   max_ms   >20ms");
                foreach (Slot s in rows)
                {
                    if (s.Count == 0) continue;
                    double tot = s.TotalUs / 1000.0;
                    double avg = tot / s.Count;
                    double max = s.MaxUs / 1000.0;
                    sb.AppendFormat(CultureInfo.InvariantCulture,
                        "{0,-30} {1,6} {2,10:F1} {3,8:F2} {4,8:F2} {5,8:F2} {6,8:F2} {7,7}\n",
                        s.Name, s.Count, tot, avg, s.PercentileMs(0.50), s.PercentileMs(0.95), max, s.Over20Ms);
                }
            }
            if (ctrs.Count > 0)
            {
                ctrs.Sort((a, b) => string.CompareOrdinal(a.Key, b.Key));
                sb.Append("counters:");
                foreach (var kv in ctrs)
                {
                    sb.Append(' ').Append(kv.Key).Append('=').Append(kv.Value);
                }
                sb.Append('\n');
            }
            return sb.ToString();
        }
    }
}
