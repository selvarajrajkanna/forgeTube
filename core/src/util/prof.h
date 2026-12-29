#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <unistd.h>
#endif

namespace omega::prof {

// Compact lock-free profiler with 48 half-step (sub-octave) microsecond histogram buckets per metric.
// Hot-path recording takes ~25 ns with zero heap allocations and zero mutexes.
struct alignas(64) Slot {
    static constexpr int kBuckets = 48;

    const char* name = nullptr;
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> total_us{0};
    std::atomic<uint64_t> min_us{UINT64_MAX};
    std::atomic<uint64_t> max_us{0};
    std::atomic<uint64_t> buckets[kBuckets]{};

    static int bucket_for(uint64_t us) {
        if (us < 50) return 0;
        const uint64_t u = us / 25;
        int k = 0;
        for (uint64_t tmp = u; tmp > 1; tmp >>= 1) ++k;
        const int half = static_cast<int>((u >> (k - 1)) & 1ULL);
        const int b = 2 * (k - 1) + 1 + half;
        return b < kBuckets ? b : (kBuckets - 1);
    }

    static double bucket_mid_ms(int b) {
        if (b <= 0) return 0.025;
        if (b >= kBuckets - 1) return (25.0 * static_cast<double>(1ULL << (kBuckets / 2))) / 1000.0;
        const int k = (b + 1) / 2;
        const int half = (b - 1) & 1;
        const double base_us = 25.0 * static_cast<double>(1ULL << k);
        return (base_us * (half ? 1.75 : 1.25)) / 1000.0;
    }

    void record_us(uint64_t us) {
        count.fetch_add(1, std::memory_order_relaxed);
        total_us.fetch_add(us, std::memory_order_relaxed);
        buckets[bucket_for(us)].fetch_add(1, std::memory_order_relaxed);
        uint64_t cur_min = min_us.load(std::memory_order_relaxed);
        while (us < cur_min && !min_us.compare_exchange_weak(cur_min, us, std::memory_order_relaxed)) {
        }
        uint64_t cur_max = max_us.load(std::memory_order_relaxed);
        while (us > cur_max && !max_us.compare_exchange_weak(cur_max, us, std::memory_order_relaxed)) {
        }
    }

    double percentile_ms(double pct) const {
        const uint64_t n = count.load(std::memory_order_relaxed);
        if (n == 0) return 0.0;
        const uint64_t raw_max = max_us.load(std::memory_order_relaxed);
        const uint64_t raw_min = min_us.load(std::memory_order_relaxed);
        const double max_ms = static_cast<double>(raw_max) / 1000.0;
        const double min_ms = raw_min <= raw_max ? static_cast<double>(raw_min) / 1000.0 : 0.0;
        const uint64_t target = std::max<uint64_t>(1, static_cast<uint64_t>(static_cast<double>(n) * pct));
        uint64_t acc = 0;
        for (int b = 0; b < kBuckets; ++b) {
            acc += buckets[b].load(std::memory_order_relaxed);
            if (acc >= target) return std::clamp(bucket_mid_ms(b), min_ms, max_ms);
        }
        return max_ms;
    }
};

struct alignas(64) Counter {
    const char* name = nullptr;
    std::atomic<int64_t> value{0};
};

class Registry {
public:
    static constexpr size_t kMaxSlots = 96;
    static constexpr size_t kMaxCounters = 48;

    static Registry& instance() {
        static Registry* r = new Registry();  // intentionally never destroyed (safe across detached threads)
        return *r;
    }

    Slot& get_slot(const char* name) {
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < slot_count_; ++i) {
            if (slots_[i].name == name || (slots_[i].name && strcmp(slots_[i].name, name) == 0)) {
                return slots_[i];
            }
        }
        if (slot_count_ < kMaxSlots) {
            Slot& s = slots_[slot_count_++];
            s.name = name;
            return s;
        }
        return overflow_slot_;
    }

    Counter& get_counter(const char* name) {
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < counter_count_; ++i) {
            if (counters_[i].name == name || (counters_[i].name && strcmp(counters_[i].name, name) == 0)) {
                return counters_[i];
            }
        }
        if (counter_count_ < kMaxCounters) {
            Counter& c = counters_[counter_count_++];
            c.name = name;
            return c;
        }
        return overflow_counter_;
    }

    std::string dump() {
        const auto now = std::chrono::steady_clock::now();
        const double uptime_s = std::chrono::duration<double>(now - start_).count();

        std::string out;
        out.reserve(4096);
        char line[256];
        snprintf(line, sizeof(line), "uptime=%.1fs\n", uptime_s);
        out += line;

        append_proc_stats(out, uptime_s);

        // Snapshot slots and sort by total_us descending so biggest bottlenecks are first.
        struct Row {
            const char* name;
            uint64_t count, total_us, min_us, max_us;
            double p50_ms, p95_ms;
        };
        std::vector<Row> rows;
        {
            std::lock_guard<std::mutex> lock(mu_);
            rows.reserve(slot_count_);
            for (size_t i = 0; i < slot_count_; ++i) {
                const Slot& s = slots_[i];
                const uint64_t n = s.count.load(std::memory_order_relaxed);
                if (n == 0) continue;
                rows.push_back({s.name, n, s.total_us.load(std::memory_order_relaxed),
                                s.min_us.load(std::memory_order_relaxed), s.max_us.load(std::memory_order_relaxed),
                                s.percentile_ms(0.50), s.percentile_ms(0.95)});
            }
        }
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.total_us > b.total_us; });

        if (!rows.empty()) {
            out += "metric                          count   total_ms   avg_ms   p50_ms   p95_ms   max_ms\n";
            for (const Row& r : rows) {
                const double tot_ms = static_cast<double>(r.total_us) / 1000.0;
                const double avg_ms = tot_ms / static_cast<double>(r.count);
                const double max_ms = static_cast<double>(r.max_us) / 1000.0;
                snprintf(line, sizeof(line), "%-30s %6llu %10.1f %8.2f %8.2f %8.2f %8.2f\n", r.name,
                         static_cast<unsigned long long>(r.count), tot_ms, avg_ms, r.p50_ms, r.p95_ms, max_ms);
                out += line;
            }
        }

        // Snapshot non-zero counters.
        std::vector<std::pair<const char*, int64_t>> ctrs;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (size_t i = 0; i < counter_count_; ++i) {
                int64_t v = counters_[i].value.load(std::memory_order_relaxed);
                if (v != 0) ctrs.emplace_back(counters_[i].name, v);
            }
        }
        if (!ctrs.empty()) {
            std::sort(ctrs.begin(), ctrs.end(),
                      [](const auto& a, const auto& b) { return strcmp(a.first, b.first) < 0; });
            out += "counters:";
            for (const auto& [k, v] : ctrs) {
                snprintf(line, sizeof(line), " %s=%lld", k, static_cast<long long>(v));
                out += line;
            }
            out += '\n';
        }
        return out;
    }

private:
    Registry() : start_(std::chrono::steady_clock::now()) {}

    static void append_proc_stats(std::string& out, double uptime_s) {
#ifdef __linux__
        char buf[256];
        if (FILE* f = fopen("/proc/self/status", "r")) {
            std::string rss, hwm, vmpeak, threads, vcs, nvcs;
            while (fgets(buf, sizeof(buf), f)) {
                auto take = [&](const char* prefix, std::string& dst) {
                    size_t plen = strlen(prefix);
                    if (strncmp(buf, prefix, plen) == 0) {
                        const char* p = buf + plen;
                        while (*p == ' ' || *p == '\t') ++p;
                        size_t len = strcspn(p, "\r\n");
                        dst.assign(p, len);
                    }
                };
                take("VmRSS:", rss);
                take("VmHWM:", hwm);
                take("VmPeak:", vmpeak);
                take("Threads:", threads);
                take("voluntary_ctxt_switches:", vcs);
                take("nonvoluntary_ctxt_switches:", nvcs);
            }
            fclose(f);
            out += "proc: rss=" + (rss.empty() ? "?" : rss) + " hwm=" + (hwm.empty() ? "?" : hwm) +
                   " vmpeak=" + (vmpeak.empty() ? "?" : vmpeak) + " threads=" + (threads.empty() ? "?" : threads) +
                   " csw=" + (vcs.empty() ? "?" : vcs) + "/" + (nvcs.empty() ? "?" : nvcs) + "\n";
        }

        // Process-wide CPU (including exited playback threads) from /proc/self/stat,
        // plus per-thread CPU for currently live threads from /proc/self/task/*/stat.
        const long hz = sysconf(_SC_CLK_TCK);
        if (hz > 0) {
            auto parse_stat_cpu_ms = [hz](const char* stat_buf, std::string* comm_out) -> double {
                const char* lp = strchr(stat_buf, '(');
                const char* rp = strrchr(stat_buf, ')');
                if (!lp || !rp || rp <= lp) return -1.0;
                if (comm_out) comm_out->assign(lp + 1, static_cast<size_t>(rp - lp - 1));
                // Fields after ") ": 3=state, 4..13=10 ints, 14=utime, 15=stime
                const char* p = rp + 2;
                int field = 3;
                unsigned long long utime = 0, stime = 0;
                while (*p && field <= 15) {
                    while (*p == ' ') ++p;
                    if (field == 14) utime = strtoull(p, nullptr, 10);
                    else if (field == 15) stime = strtoull(p, nullptr, 10);
                    while (*p && *p != ' ') ++p;
                    ++field;
                }
                return (static_cast<double>(utime + stime) * 1000.0) / static_cast<double>(hz);
            };

            double proc_cpu_ms = -1.0;
            if (FILE* pf = fopen("/proc/self/stat", "r")) {
                char stat_buf[512]{};
                size_t nread = fread(stat_buf, 1, sizeof(stat_buf) - 1, pf);
                fclose(pf);
                if (nread > 0) proc_cpu_ms = parse_stat_cpu_ms(stat_buf, nullptr);
            }

            struct ThreadCpu {
                std::string name;
                double total_ms = 0.0;
            };
            std::vector<ThreadCpu> threads;
            if (DIR* dir = opendir("/proc/self/task")) {
                while (dirent* ent = readdir(dir)) {
                    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
                    std::string path = std::string("/proc/self/task/") + ent->d_name + "/stat";
                    FILE* tf = fopen(path.c_str(), "r");
                    if (!tf) continue;
                    char stat_buf[512]{};
                    size_t nread = fread(stat_buf, 1, sizeof(stat_buf) - 1, tf);
                    fclose(tf);
                    if (nread == 0) continue;
                    std::string comm;
                    double tot = parse_stat_cpu_ms(stat_buf, &comm);
                    if (tot >= 1.0) threads.push_back({std::move(comm), tot});
                }
                closedir(dir);
            }
            std::sort(threads.begin(), threads.end(),
                      [](const ThreadCpu& a, const ThreadCpu& b) { return a.total_ms > b.total_ms; });
            if (!threads.empty() || proc_cpu_ms >= 0.0) {
                double live_ms = 0.0;
                for (const auto& t : threads) live_ms += t.total_ms;
                const double total_ms = proc_cpu_ms >= 0.0 ? proc_cpu_ms : live_ms;
                const double denom = std::max(1.0, uptime_s * 1000.0);
                snprintf(buf, sizeof(buf), "cpu_total=%.0fms (%.1f%% of 1 core) live_threads=%.0fms\n",
                         total_ms, (total_ms * 100.0) / denom, live_ms);
                out += buf;
                if (!threads.empty()) {
                    out += "threads_top:";
                    const size_t limit = std::min<size_t>(threads.size(), 14);
                    for (size_t i = 0; i < limit; ++i) {
                        const auto& t = threads[i];
                        snprintf(buf, sizeof(buf), " %s=%.0fms(%.1f%%)", t.name.c_str(), t.total_ms,
                                 (t.total_ms * 100.0) / denom);
                        out += buf;
                    }
                    out += '\n';
                }
            }
        }
#else
        (void)out;
        (void)uptime_s;
#endif
    }

    std::chrono::steady_clock::time_point start_;
    std::mutex mu_;
    Slot slots_[kMaxSlots]{};
    size_t slot_count_ = 0;
    Slot overflow_slot_{};
    Counter counters_[kMaxCounters]{};
    size_t counter_count_ = 0;
    Counter overflow_counter_{};
};

inline Slot& register_slot(const char* name) { return Registry::instance().get_slot(name); }
inline Counter& register_counter(const char* name) { return Registry::instance().get_counter(name); }

class Scope {
public:
    explicit Scope(Slot& slot) : slot_(slot), start_(std::chrono::steady_clock::now()) {}
    ~Scope() {
        const auto us =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start_).count();
        slot_.record_us(us > 0 ? static_cast<uint64_t>(us) : 0);
    }

private:
    Slot& slot_;
    std::chrono::steady_clock::time_point start_;
};

inline std::string dump() { return Registry::instance().dump(); }

}  // namespace omega::prof

#define OMEGA_PROF_CAT2(a, b) a##b
#define OMEGA_PROF_CAT(a, b) OMEGA_PROF_CAT2(a, b)

#define OMEGA_PROF(name_lit)                                                                                   \
    static ::omega::prof::Slot& OMEGA_PROF_CAT(omega_ps_, __LINE__) = ::omega::prof::register_slot(name_lit); \
    ::omega::prof::Scope OMEGA_PROF_CAT(omega_p_, __LINE__)(OMEGA_PROF_CAT(omega_ps_, __LINE__))

#define OMEGA_PROF_US(name_lit, us_val)                                                                        \
    do {                                                                                                       \
        static ::omega::prof::Slot& OMEGA_PROF_CAT(omega_ps_, __LINE__) =                                      \
            ::omega::prof::register_slot(name_lit);                                                            \
        const auto omega_pv_ = (us_val);                                                                       \
        OMEGA_PROF_CAT(omega_ps_, __LINE__).record_us(omega_pv_ > 0 ? static_cast<uint64_t>(omega_pv_) : 0);   \
    } while (0)

#define OMEGA_PROF_COUNT(name_lit, delta)                                                                      \
    do {                                                                                                       \
        static ::omega::prof::Counter& OMEGA_PROF_CAT(omega_pc_, __LINE__) =                                   \
            ::omega::prof::register_counter(name_lit);                                                         \
        OMEGA_PROF_CAT(omega_pc_, __LINE__).value.fetch_add(static_cast<int64_t>(delta),                       \
                                                            std::memory_order_relaxed);                        \
    } while (0)
