using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;
using ForgeTube.Util;

namespace ForgeTube.Data
{
    // Small JSON files in the app data folder: first page of each home row (instant start-up) and the
    // playback position of recently watched videos (resume + progress bars). Failures are non-fatal.
    public static class LocalStore
    {
        private const int MaxPositions = 300;
        private const int MaxRecentSearches = 10;
        private const long PeriodicFlushIntervalMs = 60_000;

        private static string dir;
        private static readonly object posLock = new object();
        private static Dictionary<string, object> positions;
        private static readonly object searchLock = new object();
        private static List<string> recentSearches;
        private static bool searchDirty;
        private static bool searchWriting;
        private static bool dirty;
        private static bool writing;
        private static long lastWriteTick;

        public static void Init(string dataDir)
        {
            dir = dataDir;
            Task.Run(() =>
            {
                var loaded = ReadJson("positions.json") as Dictionary<string, object> ?? new Dictionary<string, object>();
                bool needSave = false;
                lock (posLock)
                {
                    if (positions == null)
                    {
                        positions = loaded;
                    }
                    else
                    {
                        // Merge loaded history without overwriting newer entries saved before init completed.
                        foreach (var kv in loaded)
                        {
                            if (!positions.ContainsKey(kv.Key))
                            {
                                positions[kv.Key] = kv.Value;
                            }
                        }
                        TrimPositionsLocked();
                        dirty = true;
                        if (!writing)
                        {
                            writing = true;
                            needSave = true;
                        }
                    }
                }
                if (needSave)
                {
                    DrainWrites();
                }
                if (ReadJson("searches.json") is List<object> rawSearches)
                {
                    var list = new List<string>();
                    foreach (object o in rawSearches)
                    {
                        if (o is string s && !string.IsNullOrWhiteSpace(s))
                        {
                            list.Add(s);
                        }
                    }
                    bool needSearchSave = false;
                    lock (searchLock)
                    {
                        if (recentSearches == null)
                        {
                            recentSearches = list;
                        }
                        else
                        {
                            foreach (string s in list)
                            {
                                if (!recentSearches.Exists(existing => string.Equals(existing, s, StringComparison.OrdinalIgnoreCase)))
                                {
                                    recentSearches.Add(s);
                                }
                            }
                            if (recentSearches.Count > MaxRecentSearches)
                            {
                                recentSearches.RemoveRange(MaxRecentSearches, recentSearches.Count - MaxRecentSearches);
                            }
                            searchDirty = true;
                            if (!searchWriting)
                            {
                                searchWriting = true;
                                needSearchSave = true;
                            }
                        }
                    }
                    if (needSearchSave)
                    {
                        DrainSearchWrites();
                    }
                }
            });
        }

        // ---- recent searches ----

        public static List<string> GetRecentSearches()
        {
            lock (searchLock)
            {
                return recentSearches != null ? new List<string>(recentSearches) : new List<string>();
            }
        }

        public static void AddRecentSearch(string query)
        {
            string q = (query ?? "").Trim();
            if (q.Length == 0)
            {
                return;
            }
            bool startWriter = false;
            lock (searchLock)
            {
                recentSearches ??= new List<string>();
                recentSearches.RemoveAll(s => string.Equals(s, q, StringComparison.OrdinalIgnoreCase));
                recentSearches.Insert(0, q);
                if (recentSearches.Count > MaxRecentSearches)
                {
                    recentSearches.RemoveRange(MaxRecentSearches, recentSearches.Count - MaxRecentSearches);
                }
                searchDirty = true;
                if (!searchWriting && !string.IsNullOrEmpty(dir))
                {
                    searchWriting = true;
                    startWriter = true;
                }
            }
            if (startWriter)
            {
                Task.Run(DrainSearchWrites);
            }
        }

        // ---- playback positions ----

        // Fraction watched (0..1), or 0 when unknown.
        public static double Progress(string videoId)
        {
            object e;
            lock (posLock)
            {
                e = positions != null && positions.TryGetValue(videoId, out object v) ? v : null;
            }
            double dur = Json.Num(e, "dur");
            return dur > 0 ? Math.Min(1, Json.Num(e, "pos") / dur) : 0;
        }

        public static bool HasPosition(string videoId)
        {
            if (string.IsNullOrEmpty(videoId))
            {
                return false;
            }
            lock (posLock)
            {
                return positions != null && positions.ContainsKey(videoId);
            }
        }

        public static long ResumePosition(string videoId)
        {
            object e;
            lock (posLock)
            {
                e = positions != null && positions.TryGetValue(videoId, out object v) ? v : null;
            }
            return (long)Json.Num(e, "pos");
        }

        public static void SavePosition(string videoId, long posMs, long durMs, bool flush = true)
        {
            if (string.IsNullOrEmpty(videoId) || durMs <= 0)
            {
                return;
            }
            bool startWriter = false;
            long now = Environment.TickCount64;
            lock (posLock)
            {
                positions ??= new Dictionary<string, object>();
                // Nearly finished (or barely started) counts as "start from the beginning" next time,
                // but finished videos keep a full bar.
                positions[videoId] = new Dictionary<string, object>
                {
                    ["pos"] = (double)(posMs > durMs - 30000 ? durMs : posMs),
                    ["dur"] = (double)durMs,
                    ["at"] = (double)DateTimeOffset.UtcNow.ToUnixTimeSeconds(),
                };
                TrimPositionsLocked();
                dirty = true;
                bool due = flush || lastWriteTick == 0 || (now - lastWriteTick) >= PeriodicFlushIntervalMs;
                if (due && !writing)
                {
                    writing = true;
                    lastWriteTick = now;
                    startWriter = true;
                }
            }
            if (startWriter)
            {
                Task.Run(DrainWrites);
            }
        }

        public static void MarkWatched(string videoId)
        {
            SavePosition(videoId, 1000, 1000, flush: true);
        }

        public static void ClearPosition(string videoId)
        {
            if (string.IsNullOrEmpty(videoId))
            {
                return;
            }
            bool startWriter = false;
            lock (posLock)
            {
                if (positions != null && positions.Remove(videoId))
                {
                    dirty = true;
                    if (!writing)
                    {
                        writing = true;
                        lastWriteTick = Environment.TickCount64;
                        startWriter = true;
                    }
                }
            }
            if (startWriter)
            {
                Task.Run(DrainWrites);
            }
        }

        // Flushes any pending in-memory playback positions and searches to flash (app pause / exit).
        public static void Flush(bool sync = false)
        {
            bool startWriter = false;
            lock (posLock)
            {
                if (dirty && !writing)
                {
                    writing = true;
                    lastWriteTick = Environment.TickCount64;
                    startWriter = true;
                }
                else if (sync && writing)
                {
                    WaitBoundedLocked(posLock, () => writing, 2000);
                }
            }
            if (startWriter)
            {
                if (sync)
                {
                    DrainWrites();
                }
                else
                {
                    Task.Run(DrainWrites);
                }
            }

            bool startSearchWriter = false;
            lock (searchLock)
            {
                if (searchDirty && !searchWriting && !string.IsNullOrEmpty(dir))
                {
                    searchWriting = true;
                    startSearchWriter = true;
                }
                else if (sync && searchWriting)
                {
                    WaitBoundedLocked(searchLock, () => searchWriting, 2000);
                }
            }
            if (startSearchWriter)
            {
                if (sync)
                {
                    DrainSearchWrites();
                }
                else
                {
                    Task.Run(DrainSearchWrites);
                }
            }
        }

        private static void WaitBoundedLocked(object syncObj, Func<bool> busy, int timeoutMs)
        {
            long deadline = Environment.TickCount64 + timeoutMs;
            while (busy())
            {
                long rem = deadline - Environment.TickCount64;
                if (rem <= 0)
                {
                    break;
                }
                System.Threading.Monitor.Wait(syncObj, (int)rem);
            }
        }

        private static void TrimPositionsLocked()
        {
            while (positions.Count > MaxPositions)
            {
                string oldest = null;
                double oldestAt = double.MaxValue;
                foreach (var kv in positions)
                {
                    double at = Json.Num(kv.Value, "at");
                    if (at < oldestAt)
                    {
                        oldestAt = at;
                        oldest = kv.Key;
                    }
                }
                if (oldest == null)
                {
                    break;
                }
                positions.Remove(oldest);
            }
        }

        private static void DrainWrites()
        {
            try
            {
                for (;;)
                {
                    Dictionary<string, object> snapshot;
                    lock (posLock)
                    {
                        if (!dirty)
                        {
                            writing = false;
                            System.Threading.Monitor.PulseAll(posLock);
                            return;
                        }
                        dirty = false;
                        snapshot = new Dictionary<string, object>(positions);
                    }
                    WriteJson("positions.json", snapshot);
                }
            }
            finally
            {
                lock (posLock)
                {
                    if (writing)
                    {
                        writing = false;
                        System.Threading.Monitor.PulseAll(posLock);
                    }
                }
            }
        }

        private static void DrainSearchWrites()
        {
            try
            {
                for (;;)
                {
                    List<string> snapshot;
                    lock (searchLock)
                    {
                        if (!searchDirty || string.IsNullOrEmpty(dir))
                        {
                            searchWriting = false;
                            System.Threading.Monitor.PulseAll(searchLock);
                            return;
                        }
                        searchDirty = false;
                        snapshot = new List<string>(recentSearches);
                    }
                    WriteJson("searches.json", snapshot);
                }
            }
            finally
            {
                lock (searchLock)
                {
                    if (searchWriting)
                    {
                        searchWriting = false;
                        System.Threading.Monitor.PulseAll(searchLock);
                    }
                }
            }
        }

        private static object ReadJson(string name)
        {
            try
            {
                string path = Path.Combine(dir, name);
                return File.Exists(path) ? Json.Parse(File.ReadAllText(path)) : null;
            }
            catch (Exception)
            {
                return null;
            }
        }

        private static void WriteJson(string name, object value)
        {
            try
            {
                string json = Json.WriteCompact(value);
                string path = Path.Combine(dir, name);
                string tmp = path + ".tmp";
                File.WriteAllText(tmp, json);
                File.Move(tmp, path, overwrite: true);
            }
            catch (Exception e)
            {
                Tizen.Log.Error("forgetube", name + ": " + e.Message);
            }
        }
    }
}
