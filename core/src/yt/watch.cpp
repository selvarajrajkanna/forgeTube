#include "yt/watch.h"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <random>
#include <utility>
#include <vector>

#include "net/http.h"
#include "util/log.h"
#include "util/no_destroy.h"
#include "util/remote_config.h"
#include "util/yjson.h"
#include "yt/auth.h"
#include "yt/js_solver.h"

namespace omega::yt {
namespace {

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string make_cpn() {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::random_device rd;
    std::mt19937 rng(rd());
    std::string out;
    for (int i = 0; i < 16; ++i) out += kAlphabet[rng() & 63];
    return out;
}

// "12.345". Not printf("%.3f"): that follows the process locale and gives "12,345" on a French TV.
std::string seconds_text(double s) {
    long long ms = s < 0 ? 0 : std::llround(s * 1000);
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld.%03lld", ms / 1000, ms % 1000);
    return buf;
}

// `base` with `fields` set (replacing any of the same name) and `fexp` dropped (the stats endpoint
// refuses experiments the client did not run).
std::string stats_url(const std::string& base, const Fields& fields) {
    size_t mark = base.find('?');
    std::string out = base.substr(0, mark), query;
    if (mark != std::string::npos) {
        for (size_t at = mark + 1; at <= base.size();) {
            size_t end = base.find('&', at);
            if (end == std::string::npos) end = base.size();
            std::string pair = base.substr(at, end - at);
            std::string key = pair.substr(0, pair.find('='));
            bool drop = key.empty() || key == "fexp";
            for (const auto& f : fields) drop = drop || key == f.first;
            if (!drop) query += (query.empty() ? "" : "&") + pair;
            at = end + 1;
        }
    }
    for (const auto& f : fields) query += (query.empty() ? "" : "&") + f.first + "=" + f.second;
    return query.empty() ? out : out + "?" + query;
}

// The tracking URLs point at s.youtube.com, which only reads cookies; YouTube's TV player sends the
// pings with its OAuth token to www.youtube.com, the host that reads the Authorization header.
std::string account_host(const std::string& url) {
    const std::string stats = "https://s.youtube.com/";
    return url.compare(0, stats.size(), stats) == 0 ? "https://www.youtube.com/" + url.substr(stats.size()) : url;
}

void add_client(Fields& f, const std::string& client_name, const std::string& version) {
    f.push_back({"c", client_name.empty() ? "TVHTML5" : client_name});
    f.push_back({"cver", version});
    f.push_back({"cplayer", "UNIPLAYER"});
    f.push_back({"cplatform", "TV"});
    f.push_back({"hl", "en_US"});
}

int ping(const std::string& url, const std::string& token, const std::string& user_agent) {
    net::Request req;
    req.url = account_host(url);
    req.headers = {{"User-Agent", user_agent.empty() ? cfg::str({"innertube", "browse", "userAgent"}) : user_agent},
                   {"Authorization", "Bearer " + token}};
    net::Response res = net::fetch(req);
    return res.error.empty() ? res.status : -1;
}

std::string ystr_at(yyjson_val* obj, const char* key) {
    if (!yyjson_is_obj(obj)) return {};
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) return {};
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

// Fetch the account's tracking URLs with a signed-in TVHTML5 /player call.
// Uses the TVHTML5 player client (5.x + playbackContext + signatureTimestamp) first — matching the
// signed-in /player call in innertube.cpp — then falls back to innertube.browse if needed.
bool tracking_urls_with(const cfg::ClientConfig& c, const std::string& video_id, const std::string& token, int sts,
                        TrackingUrls& out, std::string& playability_diag) {
    const std::string& cname = c.client_name;
    const std::string& cver = c.client_version;
    const std::string& ua = c.user_agent;
    if (cname.empty()) return false;
    yjson::MutDoc md;
    yyjson_mut_val* body = md.obj();
    md.set_root(body);
    yyjson_mut_val* client = md.copy_obj_from_json(c.context_json);
    md.put_str(client, "clientName", cname);
    md.put_str(client, "clientVersion", cver);
    md.put_str(client, "hl", cfg::language());
    md.put_str(client, "gl", cfg::region());
    yyjson_mut_val* ctx = md.obj();
    md.add_val(ctx, "client", client);
    md.add_val(body, "context", ctx);
    md.add_str(body, "videoId", video_id);
    md.add_bool(body, "contentCheckOk", true);
    md.add_bool(body, "racyCheckOk", true);
    yyjson_mut_val* cpc = md.obj();
    md.add_str(cpc, "html5Preference", "HTML5_PREF_WANTS");
    if (sts > 0) md.add_int(cpc, "signatureTimestamp", sts);
    yyjson_mut_val* caps = md.obj();
    md.add_bool(caps, "supportsAv1", true);
    md.add_bool(caps, "supportsVp9", true);
    md.add_bool(caps, "hdrCapable", true);
    yyjson_mut_val* pctx = md.obj();
    md.add_val(pctx, "contentPlaybackContext", cpc);
    md.add_val(pctx, "devicePlaybackCapabilities", caps);
    md.add_val(body, "playbackContext", pctx);

    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/player?prettyPrint=false";
    req.headers = {{"Content-Type", "application/json"},
                   {"User-Agent", ua},
                   {"X-YouTube-Client-Name", std::to_string(c.client_name_id > 0 ? c.client_name_id : 7)},
                   {"X-YouTube-Client-Version", cver},
                   {"Authorization", "Bearer " + token},
                   {"Origin", "https://www.youtube.com"}};
    req.body = md.dump();
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        playability_diag = "http " + std::to_string(res.status) + (res.error.empty() ? "" : " " + res.error);
        OLOG("history: tracking player (%s %s) %s", cname.c_str(), cver.c_str(), playability_diag.c_str());
        return false;
    }
    yjson::ReadDoc doc = yjson::ReadDoc::parse(res.body);
    if (!doc) {
        playability_diag = "invalid json";
        return false;
    }
    yyjson_val* root = doc.root();
    yyjson_val* pt = yyjson_is_obj(root) ? yyjson_obj_get(root, "playbackTracking") : nullptr;
    if (yyjson_is_obj(pt)) {
        out.playback = ystr_at(yyjson_obj_get(pt, "videostatsPlaybackUrl"), "baseUrl");
        out.watchtime = ystr_at(yyjson_obj_get(pt, "videostatsWatchtimeUrl"), "baseUrl");
    }
    if (out.playback.empty() && yyjson_is_obj(root)) {
        yyjson_val* ps = yyjson_obj_get(root, "playabilityStatus");
        std::string st = ystr_at(ps, "status");
        std::string rs = ystr_at(ps, "reason");
        playability_diag = st.empty() ? "no playbackTracking" : (st + (rs.empty() ? "" : ": " + rs));
    }
    if (!out.playback.empty()) {
        out.client_name = cname;
        out.client_version = cver;
        out.user_agent = ua;
        return true;
    }
    OLOG("history: tracking player (%s %s) %s", cname.c_str(), cver.c_str(), playability_diag.c_str());
    return false;
}

bool tracking_urls(const std::string& video_id, const std::string& token, TrackingUrls& out, std::string& diag) {
    int sts = shared_decipher().signature_timestamp();
    if (sts <= 0) {
        std::string err;
        if (shared_decipher().ensure(err)) sts = shared_decipher().signature_timestamp();
    }
    std::vector<cfg::ClientConfig> candidates;
    // Prefer the TVHTML5 player client (same client that succeeds signed-in in innertube.cpp).
    for (const auto& entry : cfg::player_clients(false)) {
        if (entry.client_name == "TVHTML5") {
            candidates.push_back(entry);
            break;
        }
    }
    if (candidates.empty()) {
        cfg::ClientConfig fb = cfg::client("playerFallback");
        if (!fb.client_name.empty()) candidates.push_back(std::move(fb));
    }
    cfg::ClientConfig br = cfg::client("browse");
    if (!br.client_name.empty()) candidates.push_back(std::move(br));

    for (const auto& c : candidates) {
        if (tracking_urls_with(c, video_id, token, sts, out, diag)) return true;
    }
    return false;
}

struct FinalPing {
    std::string url;
    std::string token;
    std::string user_agent;
    std::string video_id;
    int64_t span_start = 0;
    int64_t last = 0;
};

class FinalPingQueue {
public:
    static constexpr size_t kMaxPending = 4;

    void enqueue(FinalPing item) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!started_) {
            started_ = true;
            std::thread([this] { worker(); }).detach();
        }
        if (queue_.size() >= kMaxPending) queue_.pop_front();
        queue_.push_back(std::move(item));
        cv_.notify_one();
    }

private:
    void worker() {
        for (;;) {
            FinalPing job;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [&] { return !queue_.empty(); });
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            int status = ping(job.url, job.token, job.user_agent);
            bool sent = (status >= 200 && status < 300);
            OLOG("history: final watchtime %s %.0f-%.0f s -> %s (http %d)", job.video_id.c_str(),
                 job.span_start / 1000.0, job.last / 1000.0, sent ? "ok" : "failed", status);
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<FinalPing> queue_;
    bool started_ = false;
};

FinalPingQueue& final_ping_queue() {
    static omega::NoDestroy<FinalPingQueue> q;
    return *q;
}

}  // namespace

WatchReporter::WatchReporter(std::string video_id, int64_t length_ms, PositionFn position, TrackingUrls initial)
    : video_id_(std::move(video_id)),
      length_ms_(length_ms),
      position_(std::move(position)),
      initial_(std::move(initial)) {
    thread_ = std::thread([this] { run(); });
}

WatchReporter::~WatchReporter() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cancel_token_.abort();
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void WatchReporter::run() {
    net::CancelScope cancel_scope(&cancel_token_);
    std::string error;
    std::string token = shared_auth().access_token(error);
    if (token.empty() || stop_) return;  // signed out or stopped: nothing to report
    TrackingUrls tr = std::move(initial_);
    if (tr.playback.empty()) {
        std::string diag;
        if (!tracking_urls(video_id_, token, tr, diag)) {
            OLOG("history: no tracking URLs for %s (%s)", video_id_.c_str(),
                 diag.empty() ? "unknown" : diag.c_str());
            return;
        }
    }
    if (stop_) return;
    const std::string cpn = make_cpn();
    const std::string cname = tr.client_name.empty() ? cfg::str({"innertube", "browse", "clientName"}) : tr.client_name;
    const std::string version =
        tr.client_version.empty() ? cfg::str({"innertube", "browse", "clientVersion"}) : tr.client_version;
    const std::string ua = tr.user_agent.empty() ? cfg::str({"innertube", "browse", "userAgent"}) : tr.user_agent;
    // el=detailpage: without it YouTube files the view as a Short and it never shows in the history.
    Fields pf = {{"ver", "2"}, {"cpn", cpn}, {"cmt", "0"}, {"el", "detailpage"}};
    add_client(pf, cname, version);
    pf.insert(pf.end(), {{"rt", "0.000"}, {"fs", "0"}, {"muted", "0"}, {"volume", "100"}});
    int pb_status = ping(stats_url(tr.playback, pf), token, ua);
    bool ok = (pb_status >= 200 && pb_status < 300);
    OLOG("history: playback ping %s -> %s (http %d)", video_id_.c_str(), ok ? "ok" : "failed", pb_status);

    const auto started = std::chrono::steady_clock::now();
    int64_t span_start = -1, last = -1;
    int waited = 0;
    while (!stop_) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return stop_.load(); });
        }
        int64_t pos = position_();
        bool final_report = stop_;
        if (pos >= 0) {
            if (span_start < 0 || pos < last || pos - last > 5000) span_start = pos;  // start or seek
            last = pos;
        }
        if (++waited < 40 && !final_report) continue;  // every 20 s
        waited = 0;
        // Nothing new since the last report; the final one is still sent (it carries the resume point).
        if (span_start < 0 || (last <= span_start && !final_report)) continue;
        if (tr.watchtime.empty()) continue;
        token = shared_auth().access_token(error);
        if (token.empty()) return;
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        Fields wf = {{"ver", "2"},
                     {"cpn", cpn},
                     {"st", seconds_text(span_start / 1000.0)},
                     {"et", seconds_text(last / 1000.0)},
                     {"cmt", seconds_text(last / 1000.0)},
                     {"len", seconds_text(length_ms_ / 1000.0)},
                     {"el", "detailpage"},
                     {"state", final_report ? "paused" : "playing"}};
        // The last report of the playback (player closed): YouTube's players flag it, and it is the one
        // the account's resume point follows on other devices.
        if (final_report) wf.push_back({"final", "1"});
        add_client(wf, cname, version);
        wf.insert(wf.end(), {{"rt", seconds_text(elapsed)}, {"muted", "0"}, {"volume", "100"}});
        const std::string final_url = stats_url(tr.watchtime, wf);
        if (final_report) {
            final_ping_queue().enqueue({final_url, token, ua, video_id_, span_start, last});
            break;
        }
        int wt_status = ping(final_url, token, ua);
        if (wt_status < 200 || wt_status >= 300)
            OLOG("history: watchtime %s %.0f-%.0f s -> failed (http %d)", video_id_.c_str(), span_start / 1000.0,
                 last / 1000.0, wt_status);
        span_start = last;
    }
}

}  // namespace omega::yt
