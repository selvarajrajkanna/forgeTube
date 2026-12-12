#include "yt/innertube.h"

#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "util/log.h"
#include "util/no_destroy.h"
#include "util/prof.h"
#include "util/remote_config.h"
#include "util/yjson.h"
#include "yt/auth.h"
#include "yt/js_solver.h"

namespace omega::yt {
namespace {

// Single-flight short-lived in-memory cache for /youtubei/v1/next watch-page responses so concurrent
// Client::related(), Client::details(), and Client::comments() on the same video share one ~1.5 MB
// network round-trip without copying the response body.
struct WatchNextEntry {
    std::string key;
    std::chrono::steady_clock::time_point expires_at{};
    std::shared_ptr<const net::Response> response;
    bool in_flight = false;
    bool ready = false;
};

struct WatchNextCache {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<WatchNextEntry> entries;
};

WatchNextCache& watch_next_cache() {
    static omega::NoDestroy<WatchNextCache> c;
    return *c;
}

template <typename FetchFn>
std::shared_ptr<const net::Response> fetch_watch_next_cached(const std::string& key, FetchFn&& fetcher) {
    net::CancelToken* caller_ct = net::CancelScope::current();
    WatchNextCache& c = watch_next_cache();
    {
        std::unique_lock<std::mutex> lock(c.mu);
        for (;;) {
            if (caller_ct && caller_ct->is_aborted()) {
                auto aborted = std::make_shared<net::Response>();
                aborted->error = "cancelled";
                return aborted;
            }
            const auto now = std::chrono::steady_clock::now();
            // Evict expired entries.
            c.entries.erase(std::remove_if(c.entries.begin(), c.entries.end(),
                                           [&](const WatchNextEntry& e) {
                                               return !e.in_flight && (!e.ready || now >= e.expires_at);
                                           }),
                            c.entries.end());
            auto it = std::find_if(c.entries.begin(), c.entries.end(), [&](const WatchNextEntry& e) { return e.key == key; });
            if (it != c.entries.end()) {
                if (it->ready) {
                    OMEGA_PROF_COUNT("yt.watch_next_hit", 1);
                    return it->response;
                }
                if (it->in_flight) {
                    c.cv.wait_for(lock, std::chrono::milliseconds(100));
                    continue;
                }
            }
            OMEGA_PROF_COUNT("yt.watch_next_miss", 1);
            if (c.entries.size() >= 2) {
                auto victim = std::find_if(c.entries.begin(), c.entries.end(), [](const WatchNextEntry& e) { return !e.in_flight; });
                if (victim != c.entries.end()) c.entries.erase(victim);
            }
            c.entries.push_back(WatchNextEntry{key, {}, {}, true, false});
            break;
        }
    }

    auto res = std::make_shared<net::Response>();
    {
        // Shared across concurrent details()/related()/comments() callers: one cancelled caller must not abort the shared fetch.
        net::CancelScope shared_scope(nullptr);
        *res = fetcher();
    }

    {
        std::lock_guard<std::mutex> lock(c.mu);
        auto it = std::find_if(c.entries.begin(), c.entries.end(), [&](const WatchNextEntry& e) { return e.key == key; });
        if (it != c.entries.end()) {
            if (res->ok()) {
                it->response = res;
                it->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                it->in_flight = false;
                it->ready = true;
            } else {
                c.entries.erase(it);
            }
        }
    }
    c.cv.notify_all();
    if (caller_ct && caller_ct->is_aborted()) {
        auto aborted = std::make_shared<net::Response>();
        aborted->error = "cancelled";
        return aborted;
    }
    return res;
}

// One InnerTube client as described by remote-config.json ("player", "browse" or "search").
struct ClientDef {
    std::string name, user_agent, version, name_id, visitor, context_json;
};

ClientDef client_def_from(const cfg::ClientConfig& c, const std::string& visitor,
                          const std::string& version_override = "") {
    ClientDef d;
    d.name = c.client_name;
    d.user_agent = c.user_agent;
    d.version = version_override.empty() ? c.client_version : version_override;
    d.name_id = std::to_string(c.client_name_id);
    d.visitor = visitor;
    d.context_json = c.context_json;
    return d;
}

ClientDef client_def(const char* role, const std::string& visitor, const std::string& version_override = "") {
    return client_def_from(cfg::client(role), visitor, version_override);
}

yyjson_mut_val* make_context_body(yjson::MutDoc& md, const ClientDef& d) {
    yyjson_mut_val* body = md.obj();
    md.set_root(body);
    yyjson_mut_val* client = md.copy_obj_from_json(d.context_json);
    md.put_str(client, "clientName", d.name);
    md.put_str(client, "clientVersion", d.version);
    md.put_str(client, "hl", cfg::language());
    md.put_str(client, "gl", cfg::region());
    if (!d.visitor.empty()) md.put_str(client, "visitorData", d.visitor);
    yyjson_mut_val* ctx = md.obj();
    md.add_val(ctx, "client", client);
    md.add_val(body, "context", ctx);
    return body;
}

std::string dump_body(const ClientDef& d,
                      std::initializer_list<std::pair<const char*, std::string_view>> fields = {}) {
    yjson::MutDoc md;
    yyjson_mut_val* body = make_context_body(md, d);
    for (const auto& kv : fields) md.add_str(body, kv.first, kv.second);
    return md.dump();
}

net::Headers client_headers(const ClientDef& d, const std::string& visitor) {
    net::Headers h = {{"Content-Type", "application/json"},
                      {"User-Agent", d.user_agent},
                      {"X-YouTube-Client-Name", d.name_id},
                      {"X-YouTube-Client-Version", d.version},
                      {"Origin", "https://www.youtube.com"}};
    if (!visitor.empty()) h.emplace_back("X-Goog-Visitor-Id", visitor);
    return h;
}

// RAII wrapper for a single-arena in-situ yyjson document (zero string copy/alloc).
struct YDoc {
    yyjson_doc* doc = nullptr;
    std::string buf;
    YDoc() = default;
    YDoc(yyjson_doc* d, std::string&& b) : doc(d), buf(std::move(b)) {}
    ~YDoc() { reset(); }
    YDoc(YDoc&& o) noexcept : doc(o.doc), buf(std::move(o.buf)) { o.doc = nullptr; }
    YDoc& operator=(YDoc&& o) noexcept {
        if (this != &o) {
            reset();
            doc = o.doc;
            buf = std::move(o.buf);
            o.doc = nullptr;
        }
        return *this;
    }
    YDoc(const YDoc&) = delete;
    YDoc& operator=(const YDoc&) = delete;
    yyjson_val* root() const { return doc ? yyjson_doc_get_root(doc) : nullptr; }
    explicit operator bool() const { return doc != nullptr; }
    void reset() {
        if (doc) {
            yyjson_doc_free(doc);
            doc = nullptr;
        }
        std::string().swap(buf);
    }
};

YDoc yparse(std::string& body) {
    if (body.empty()) return {};
    std::string buf = std::move(body);
    const size_t len = buf.size();
    buf.append(YYJSON_PADDING_SIZE, '\0');
    yyjson_doc* doc = yyjson_read_opts(buf.data(), len, YYJSON_READ_INSITU, nullptr, nullptr);
    if (!doc) return {};
    return YDoc(doc, std::move(buf));
}

// Non-mutating parse for shared cached responses (avoids copying multi-MB response bodies).
YDoc yparse_view(std::string_view body) {
    if (body.empty()) return {};
    yyjson_doc* doc = yyjson_read(body.data(), body.size(), 0);
    if (!doc) return {};
    return YDoc(doc, {});
}

yyjson_val* yobj(yyjson_val* j, const char* key) {
    yyjson_val* v = yyjson_is_obj(j) ? yyjson_obj_get(j, key) : nullptr;
    return yyjson_is_obj(v) ? v : nullptr;
}

yyjson_val* yarr(yyjson_val* j, const char* key) {
    yyjson_val* v = yyjson_is_obj(j) ? yyjson_obj_get(j, key) : nullptr;
    return yyjson_is_arr(v) ? v : nullptr;
}

std::string_view ysv(yyjson_val* v) {
    if (!yyjson_is_str(v)) return {};
    const char* s = yyjson_get_str(v);
    return s ? std::string_view(s, yyjson_get_len(v)) : std::string_view{};
}

std::string ystr(yyjson_val* j, const char* key, const char* def = "") {
    yyjson_val* v = yyjson_is_obj(j) ? yyjson_obj_get(j, key) : nullptr;
    if (yyjson_is_str(v)) {
        const char* s = yyjson_get_str(v);
        return s ? std::string(s, yyjson_get_len(v)) : std::string(def);
    }
    return def;
}

bool ybool(yyjson_val* j, const char* key, bool def = false) {
    yyjson_val* v = yyjson_is_obj(j) ? yyjson_obj_get(j, key) : nullptr;
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : def;
}

int64_t yint(yyjson_val* j, const char* key) {
    yyjson_val* v = yyjson_is_obj(j) ? yyjson_obj_get(j, key) : nullptr;
    if (!v) return 0;
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return static_cast<int64_t>(yyjson_get_uint(v));
    if (yyjson_is_real(v)) return static_cast<int64_t>(yyjson_get_real(v));
    if (yyjson_is_str(v)) {
        std::string_view sv = ysv(v);
        int64_t n = 0;
        if (std::from_chars(sv.data(), sv.data() + sv.size(), n).ec == std::errc{}) return n;
    }
    return 0;
}

std::string ytext(yyjson_val* j) {
    if (!yyjson_is_obj(j)) return "";
    if (yyjson_val* st = yyjson_obj_get(j, "simpleText"); yyjson_is_str(st)) {
        std::string_view sv = ysv(st);
        return std::string(sv.data(), sv.size());
    }
    std::string out;
    if (yyjson_val* runs = yarr(j, "runs")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(runs);
        while (yyjson_val* run = yyjson_arr_iter_next(&it)) {
            std::string_view sv = ysv(yyjson_is_obj(run) ? yyjson_obj_get(run, "text") : nullptr);
            out.append(sv.data(), sv.size());
        }
    }
    if (out.empty()) {
        if (yyjson_val* ct = yyjson_obj_get(j, "content"); yyjson_is_str(ct)) {
            std::string_view sv = ysv(ct);
            out.assign(sv.data(), sv.size());  // view-model texts
        }
    }
    return out;
}

std::string trimmed(std::string s) {
    size_t a = s.find_first_not_of(" \t\n\xC2\xA0");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\n");
    return s.substr(a, b - a + 1);
}

// First value of `key` anywhere under j (depth-first), or nullptr.
yyjson_val* yfind(yyjson_val* j, const char* key) {
    if (!j) return nullptr;
    if (yyjson_is_obj(j)) {
        if (yyjson_val* hit = yyjson_obj_get(j, key)) return hit;
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            if (yyjson_val* f = yfind(yyjson_obj_iter_get_val(k), key)) return f;
        }
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* v = yyjson_arr_iter_next(&it)) {
            if (yyjson_val* f = yfind(v, key)) return f;
        }
    }
    return nullptr;
}

// A playlist card and a video card of the same first video are different entries.
bool already_listed(const Feed& out, const FeedItem& item) {
    for (const FeedItem& existing : out.items)
        if (existing.video_id == item.video_id && existing.playlist_id == item.playlist_id) return true;
    return false;
}

std::string playlist_kind(const std::string& playlist_id) { return playlist_id.compare(0, 2, "RD") == 0 ? "mix" : "playlist"; }

std::string ythumb(yyjson_val* thumbs) {
    yyjson_val* list = yarr(thumbs, "thumbnails");
    yyjson_val* last = list ? yyjson_arr_get_last(list) : nullptr;
    return ystr(last, "url");
}

bool ycontains_str(yyjson_val* j, const char* needle) {
    if (!j) return false;
    if (yyjson_is_str(j)) return ysv(j).find(needle) != std::string_view::npos;
    if (yyjson_is_obj(j)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it))
            if (ycontains_str(yyjson_obj_iter_get_val(k), needle)) return true;
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* v = yyjson_arr_iter_next(&it))
            if (ycontains_str(v, needle)) return true;
    }
    return false;
}

// The account's progress on a video: resume overlay (videoRenderer / tile) or progress bar (lockup).
int ywatched(yyjson_val* j) {
    for (const char* key : {"percentDurationWatched", "startPercent"}) {
        if (yyjson_val* v = yfind(j, key)) {
            int pct = 0;
            if (yyjson_is_num(v)) pct = static_cast<int>(yyjson_get_num(v));
            else if (yyjson_is_str(v)) pct = atoi(yyjson_get_str(v));
            return std::max(0, std::min(100, pct));
        }
    }
    return 0;
}

void parse_video_renderer(yyjson_val* v, Feed& out) {
    if (!yyjson_is_obj(v)) return;
    FeedItem item;
    item.video_id = ystr(v, "videoId");
    if (item.video_id.empty()) return;
    item.title = ytext(yobj(v, "title"));
    yyjson_val* owner = yobj(v, "ownerText");
    item.channel = ytext(owner ? owner : yobj(v, "longBylineText"));
    item.duration = ytext(yobj(v, "lengthText"));
    yyjson_val* short_views = yobj(v, "shortViewCountText");
    item.views = ytext(short_views ? short_views : yobj(v, "viewCountText"));
    item.published = ytext(yobj(v, "publishedTimeText"));
    item.thumbnail = "https://i.ytimg.com/vi/" + item.video_id + "/mqdefault.jpg";
    if (yyjson_val* badges = yarr(v, "badges")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(badges);
        while (yyjson_val* badge = yyjson_arr_iter_next(&it))
            if (ycontains_str(badge, "LIVE")) item.is_live = true;
    }
    // Broadcasts have no length and count viewers ("18 k spectateurs" / "1.2K watching") instead of views.
    if (item.duration.empty() && (item.views.find("spectateur") != std::string::npos ||
                                  item.views.find("watching") != std::string::npos))
        item.is_live = true;
    item.watched_percent = ywatched(yarr(v, "thumbnailOverlays"));
    out.items.push_back(std::move(item));
}

// A row of a playlist page (WEB browse VL<id>): no channel avatar, "views • age" in videoInfo.
void parse_playlist_video(yyjson_val* v, Feed& out) {
    if (!yyjson_is_obj(v) || !ybool(v, "isPlayable", true)) return;  // deleted / private entries
    FeedItem item;
    item.video_id = ystr(v, "videoId");
    if (item.video_id.empty()) return;
    item.title = ytext(yobj(v, "title"));
    item.channel = ytext(yobj(v, "shortBylineText"));
    item.duration = ytext(yobj(v, "lengthText"));
    if (yyjson_val* runs = yarr(yobj(v, "videoInfo"), "runs")) {
        if (yyjson_val* r0 = yyjson_arr_get(runs, 0)) item.views = ystr(r0, "text");
        if (yyjson_val* r2 = yyjson_arr_get(runs, 2)) item.published = ystr(r2, "text");
    }
    item.thumbnail = "https://i.ytimg.com/vi/" + item.video_id + "/mqdefault.jpg";
    item.watched_percent = ywatched(yarr(v, "thumbnailOverlays"));
    out.items.push_back(std::move(item));
}

// TV client layout (as in SmartTube's TileItem / ytps5): id in onSelectCommand.watchEndpoint, title in
// metadata.tileMetadataRenderer, thumbnail and duration in header.tileHeaderRenderer.
void parse_tile(yyjson_val* t, Feed& out) {
    if (!yyjson_is_obj(t)) return;
    yyjson_val* watch = yobj(yobj(t, "onSelectCommand"), "watchEndpoint");
    if (!watch) return;  // Shorts (reelWatchEndpoint), channels
    FeedItem item;
    item.video_id = ystr(watch, "videoId");
    if (item.video_id.empty()) return;
    if (ysv(yyjson_obj_get(t, "contentType")) == "TILE_CONTENT_TYPE_PLAYLIST") {
        item.playlist_id = ystr(watch, "playlistId");
        if (item.playlist_id.empty()) return;
        item.kind = playlist_kind(item.playlist_id);
    }
    if (already_listed(out, item)) return;
    yyjson_val* meta = yobj(yobj(t, "metadata"), "tileMetadataRenderer");
    yyjson_val* header = yobj(yobj(t, "header"), "tileHeaderRenderer");
    item.title = ytext(yobj(meta, "title"));
    if (item.title.empty()) return;
    // lines[0]: channel • views • age (sometimes split over two lines); "•" separators are skipped.
    std::vector<std::string> parts;
    if (yyjson_val* lines = yarr(meta, "lines")) {
        yyjson_arr_iter lit = yyjson_arr_iter_with(lines);
        while (yyjson_val* line = yyjson_arr_iter_next(&lit)) {
            if (yyjson_val* items = yarr(yobj(line, "lineRenderer"), "items")) {
                yyjson_arr_iter iit = yyjson_arr_iter_with(items);
                while (yyjson_val* li = yyjson_arr_iter_next(&iit)) {
                    std::string text = ytext(yobj(yobj(li, "lineItemRenderer"), "text"));
                    if (!text.empty() && text != "\xE2\x80\xA2" && text != " \xE2\x80\xA2 ") parts.push_back(std::move(text));
                }
            }
        }
    }
    if (!parts.empty()) item.channel = std::move(parts[0]);
    if (parts.size() > 1) item.views = std::move(parts[1]);
    if (parts.size() > 2) item.published = std::move(parts[2]);
    item.thumbnail = "https://i.ytimg.com/vi/" + item.video_id + "/mqdefault.jpg";
    yyjson_val* overlays = yarr(header, "thumbnailOverlays");
    if (overlays) {
        yyjson_arr_iter oit = yyjson_arr_iter_with(overlays);
        while (yyjson_val* o = yyjson_arr_iter_next(&oit)) {
            yyjson_val* ts = yobj(o, "thumbnailOverlayTimeStatusRenderer");
            if (!ts) continue;
            item.duration = ytext(yobj(ts, "text"));
            if (ysv(yyjson_obj_get(ts, "style")) == "LIVE") item.is_live = true;
        }
    }
    item.watched_percent = ywatched(overlays);
    out.items.push_back(std::move(item));
}

// 2025+ layout: lockupViewModel (contentId, lockupMetadataViewModel; duration in a thumbnail badge).
void parse_lockup(yyjson_val* l, Feed& out) {
    if (!yyjson_is_obj(l)) return;
    std::string_view type = ysv(yyjson_obj_get(l, "contentType"));
    FeedItem item;
    if (type == "LOCKUP_CONTENT_TYPE_PLAYLIST") {
        // Playlist / mix: contentId is the list; play it from its first video (the card's watchEndpoint).
        item.playlist_id = ystr(l, "contentId");
        yyjson_val* watch = yfind(l, "watchEndpoint");
        if (item.playlist_id.empty() || !yyjson_is_obj(watch)) return;
        item.video_id = ystr(watch, "videoId");
        item.kind = playlist_kind(item.playlist_id);
    } else if (type == "LOCKUP_CONTENT_TYPE_VIDEO") {
        item.video_id = ystr(l, "contentId");
    } else {
        return;
    }
    if (item.video_id.size() != 11) return;
    if (already_listed(out, item)) return;
    yyjson_val* meta = yobj(yobj(l, "metadata"), "lockupMetadataViewModel");
    item.title = ytext(yobj(meta, "title"));
    if (item.title.empty()) return;
    // metadataRows: [channel], [views, age]
    std::vector<std::string> parts;
    if (yyjson_val* rows = yarr(yobj(yobj(meta, "metadata"), "contentMetadataViewModel"), "metadataRows")) {
        yyjson_arr_iter rit = yyjson_arr_iter_with(rows);
        while (yyjson_val* row = yyjson_arr_iter_next(&rit)) {
            if (yyjson_val* mparts = yarr(row, "metadataParts")) {
                yyjson_arr_iter pit = yyjson_arr_iter_with(mparts);
                while (yyjson_val* part = yyjson_arr_iter_next(&pit)) {
                    std::string text = ytext(yobj(part, "text"));
                    if (!text.empty()) parts.push_back(std::move(text));
                }
            }
        }
    }
    if (!parts.empty()) item.channel = std::move(parts[0]);
    if (parts.size() > 1) item.views = std::move(parts[1]);
    if (parts.size() > 2) item.published = std::move(parts[2]);
    item.thumbnail = "https://i.ytimg.com/vi/" + item.video_id + "/mqdefault.jpg";
    yyjson_val* content_image = yobj(l, "contentImage");
    if (yyjson_val* badge = yfind(content_image, "thumbnailBadgeViewModel")) {
        if (yyjson_val* txt = yfind(badge, "text"); yyjson_is_str(txt)) {
            std::string_view sv = ysv(txt);
            item.duration.assign(sv.data(), sv.size());
            if (item.duration == "LIVE" || item.duration == "EN DIRECT") item.is_live = true;
        }
    }
    if (item.kind == "mix") item.duration = "MIX";  // its badge is an icon
    if (item.views == "Playlist") item.views.clear();  // the type label, already shown by the badge
    item.watched_percent = ywatched(content_image);
    out.items.push_back(std::move(item));
}

bool is_ignored_branch(std::string_view k) {
    return k == "responseContext" || k == "trackingParams" || k == "clickTrackingParams" ||
           k == "adPlacements" || k == "adSlots" || k == "playerAds" || k == "adSlotRenderer" ||
           k == "storyboards" || k == "microformat" || k == "loggingDirectives";
}

// Walks the whole response: YouTube moves renderers around between layouts, so search by key.
// highlights: where titled TV shelves go (subscriptions), instead of the main list.
void collect(yyjson_val* j, Feed& out, Feed* highlights = nullptr) {
    if (!j) return;
    if (yyjson_is_obj(j)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            std::string_view key = ysv(k);
            yyjson_val* val = yyjson_obj_iter_get_val(k);
            if (is_ignored_branch(key) || key == "reelShelfRenderer" || key == "shortsLockupViewModel") continue;
            if (key == "shelfRenderer" && yyjson_is_obj(val)) {
                if (ysv(yyjson_obj_get(val, "tvhtml5ShelfRendererType")) == "TVHTML5_SHELF_RENDERER_TYPE_SHORTS") continue;
                if (highlights && yyjson_obj_get(val, "headerRenderer")) collect(val, *highlights);
                else collect(val, out, highlights);
            } else if (key == "videoRenderer" || key == "compactVideoRenderer") {
                parse_video_renderer(val, out);
            } else if (key == "lockupViewModel") {
                parse_lockup(val, out);
            } else if (key == "playlistVideoRenderer") {
                parse_playlist_video(val, out);
            } else if (key == "tileRenderer") {
                parse_tile(val, out);
            } else if (key == "nextContinuationData" && out.continuation.empty()) {
                out.continuation = ystr(val, "continuation");
            } else if (key == "continuationCommand" && out.continuation.empty() && yyjson_is_obj(val) && yyjson_obj_get(val, "token")) {
                out.continuation = ystr(val, "token");
            } else {  // continuationItemViewModel: the token sits in a nested continuationCommand
                collect(val, out, highlights);
            }
        }
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* e = yyjson_arr_iter_next(&it)) collect(e, out, highlights);
    }
}

// The TV home: one Shelf per titled shelfRenderer (Shorts and ads left out); the page continuation is the one
// outside the shelves (theirs only extend their own row).
void collect_shelves(yyjson_val* j, Feed& out) {
    if (!j) return;
    if (yyjson_is_obj(j)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            std::string_view key = ysv(k);
            yyjson_val* val = yyjson_obj_iter_get_val(k);
            if (is_ignored_branch(key)) continue;
            if (key == "shelfRenderer" && yyjson_is_obj(val)) {
                if (ysv(yyjson_obj_get(val, "tvhtml5ShelfRendererType")) == "TVHTML5_SHELF_RENDERER_TYPE_SHORTS") continue;
                Shelf shelf;
                if (yyjson_val* hdr = yyjson_obj_get(val, "headerRenderer"))
                    if (yyjson_val* title = yfind(hdr, "title")) shelf.title = ytext(title);
                Feed row;
                collect(yobj(val, "content"), row);
                if (row.items.empty()) continue;
                shelf.items = std::move(row.items);
                shelf.continuation = row.continuation;
                out.shelves.push_back(std::move(shelf));
            } else if (key == "nextContinuationData" && out.continuation.empty()) {
                out.continuation = ystr(val, "continuation");
            } else {
                collect_shelves(val, out);
            }
        }
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* e = yyjson_arr_iter_next(&it)) collect_shelves(e, out);
    }
}

// "video/mp4; codecs=\"avc1.64002A\"" -> mime + codecs
void split_mime(const std::string& full, std::string& mime, std::string& codecs) {
    size_t semi = full.find(';');
    mime = full.substr(0, semi);
    size_t q1 = full.find('"', semi == std::string::npos ? 0 : semi);
    size_t q2 = q1 == std::string::npos ? std::string::npos : full.find('"', q1 + 1);
    codecs = (q1 != std::string::npos && q2 != std::string::npos) ? full.substr(q1 + 1, q2 - q1 - 1) : "";
}

// Subtitle tracks and the machine-translation targets (captions.playerCaptionsTracklistRenderer).
void parse_captions(yyjson_val* captions, VideoInfo& out) {
    out.captions.clear();
    out.translations.clear();
    yyjson_val* list = yobj(captions, "playerCaptionsTracklistRenderer");
    if (yyjson_val* tracks = yarr(list, "captionTracks")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(tracks);
        while (yyjson_val* t = yyjson_arr_iter_next(&it)) {
            CaptionTrack track;
            track.url = ystr(t, "baseUrl");
            if (track.url.empty()) continue;
            if (track.url[0] == '/') track.url = "https://www.youtube.com" + track.url;
            track.lang = ystr(t, "languageCode");
            track.name = ytext(yobj(t, "name"));
            track.automatic = ysv(yyjson_is_obj(t) ? yyjson_obj_get(t, "kind") : nullptr) == "asr";
            track.translatable = ybool(t, "isTranslatable");
            if (track.name.empty()) track.name = track.lang;
            out.captions.push_back(std::move(track));
        }
    }
    if (yyjson_val* langs = yarr(list, "translationLanguages")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(langs);
        while (yyjson_val* l = yyjson_arr_iter_next(&it)) {
            std::string code = ystr(l, "languageCode");
            if (!code.empty()) out.translations.emplace_back(std::move(code), ytext(yobj(l, "languageName")));
        }
    }
}

int parse_preroll_ad_wait_ms(yyjson_val* root) {
    if (!yyjson_is_obj(root)) return 0;
    int64_t total_ms = 0;
    std::vector<std::string> seen_ids;

    std::function<void(yyjson_val*)> add_instream_ads = [&](yyjson_val* node) {
        if (!node) return;
        if (yyjson_is_obj(node)) {
            if (yyjson_val* iva = yobj(node, "instreamVideoAdRenderer")) {
                std::string ext_id = ystr(iva, "externalVideoId");
                if (!ext_id.empty()) {
                    if (std::find(seen_ids.begin(), seen_ids.end(), ext_id) != seen_ids.end()) return;
                    seen_ids.push_back(std::move(ext_id));
                }
                if (yyjson_obj_get(iva, "skipOffsetMilliseconds") != nullptr) {
                    total_ms += std::max<int64_t>(0, yint(iva, "skipOffsetMilliseconds"));
                } else {
                    std::string_view pv = ysv(yyjson_obj_get(iva, "playerVars"));
                    size_t pos = 0;
                    while ((pos = pv.find("length_seconds=", pos)) != std::string_view::npos) {
                        if (pos == 0 || pv[pos - 1] == '&') {
                            std::string_view val = pv.substr(pos + 15);
                            int64_t sec = 0;
                            if (std::from_chars(val.data(), val.data() + val.size(), sec).ec == std::errc{} && sec > 0) {
                                total_ms += sec * 1000;
                            }
                            break;
                        }
                        pos += 15;
                    }
                }
                return;
            }
            yyjson_obj_iter it = yyjson_obj_iter_with(node);
            while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
                add_instream_ads(yyjson_obj_iter_get_val(k));
            }
        } else if (yyjson_is_arr(node)) {
            yyjson_arr_iter it = yyjson_arr_iter_with(node);
            while (yyjson_val* v = yyjson_arr_iter_next(&it)) add_instream_ads(v);
        }
    };

    if (yyjson_val* placements = yarr(root, "adPlacements")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(placements);
        while (yyjson_val* p = yyjson_arr_iter_next(&it)) {
            yyjson_val* apr = yobj(p, "adPlacementRenderer");
            if (ysv(yyjson_obj_get(yobj(yobj(apr, "config"), "adPlacementConfig"), "kind")) ==
                "AD_PLACEMENT_KIND_START") {
                add_instream_ads(yobj(apr, "renderer"));
            }
        }
    }
    if (yyjson_val* slots = yarr(root, "adSlots")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(slots);
        while (yyjson_val* s = yyjson_arr_iter_next(&it)) {
            yyjson_val* asr = yobj(s, "adSlotRenderer");
            if (ysv(yyjson_obj_get(yobj(asr, "adSlotMetadata"), "triggerEvent")) ==
                "SLOT_TRIGGER_EVENT_BEFORE_CONTENT") {
                add_instream_ads(yobj(asr, "fulfillmentContent"));
            }
        }
    }
    return static_cast<int>(std::clamp<int64_t>(total_ms, 0, 30000));
}

// `url` without its `name` query parameter.
std::string drop_param(const std::string& url, const std::string& name) {
    size_t mark = url.find('?');
    if (mark == std::string::npos) return url;
    std::string_view sv(url);
    std::string out;
    out.reserve(url.size());
    out.append(sv.substr(0, mark + 1));
    bool first = true;
    for (size_t at = mark + 1; at <= sv.size();) {
        size_t end = sv.find('&', at);
        if (end == std::string_view::npos) end = sv.size();
        std::string_view pair = sv.substr(at, end - at);
        if (!pair.empty() && pair.substr(0, pair.find('=')) != name) {
            if (!first) out += '&';
            out.append(pair);
            first = false;
        }
        at = end + 1;
    }
    return out;
}

// POST to an InnerTube endpoint as the signed-in account (TV client + Bearer), as YouTube's TV app does.
template <typename FillFn>
net::Response post_as_account_fn(const std::string& endpoint, const std::string& access_token, FillFn&& fill) {
    ClientDef def = client_def("browse", "");
    yjson::MutDoc md;
    yyjson_mut_val* body = make_context_body(md, def);
    fill(md, body);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/" + endpoint + "?prettyPrint=false";
    req.headers = client_headers(def, "");
    req.headers.emplace_back("Authorization", "Bearer " + access_token);
    req.body = md.dump();
    return net::fetch(req);
}

net::Response post_as_account(const std::string& endpoint,
                              std::initializer_list<std::pair<const char*, std::string_view>> fields,
                              const std::string& access_token) {
    return post_as_account_fn(endpoint, access_token, [&](yjson::MutDoc& md, yyjson_mut_val* body) {
        for (const auto& kv : fields) md.add_str(body, kv.first, kv.second);
    });
}

std::string http_error(const char* what, const net::Response& res) {
    return std::string(what) + ": " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
}

// Every text of `key` objects under j (e.g. all "metadataParts" texts of a header).
void texts_under(yyjson_val* j, const char* key, std::vector<std::string>& out) {
    if (!j) return;
    if (yyjson_is_obj(j)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            yyjson_val* val = yyjson_obj_iter_get_val(k);
            if (yyjson_equals_str(k, key) && yyjson_is_arr(val)) {
                yyjson_arr_iter ait = yyjson_arr_iter_with(val);
                while (yyjson_val* part = yyjson_arr_iter_next(&ait)) out.push_back(ytext(yobj(part, "text")));
            } else {
                texts_under(val, key, out);
            }
        }
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* e = yyjson_arr_iter_next(&it)) texts_under(e, key, out);
    }
}

bool contains_any(const std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words)
        if (s.find(w) != std::string::npos) return true;
    return false;
}

VideoCodec classify_video_codec(const std::string& mime, const std::string& codecs) {
    if (mime == "video/mp4" && codecs.compare(0, 4, "avc1") == 0) return VideoCodec::H264;
    if ((mime == "video/webm" || mime == "video/mp4") &&
        (codecs == "vp9" || codecs.compare(0, 5, "vp09.") == 0))
        return VideoCodec::VP9;
    if ((mime == "video/mp4" || mime == "video/webm") && codecs.compare(0, 5, "av01.") == 0) return VideoCodec::AV1;
    return VideoCodec::Unknown;
}

bool icontains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               std::tolower(static_cast<unsigned char>(hay[i + j])) == static_cast<unsigned char>(needle[j])) {
            ++j;
        }
        if (j == needle.size()) return true;
    }
    return false;
}

constexpr auto kUnauthBotCooldown = std::chrono::minutes(10);
std::atomic<int64_t> g_unauth_bot_until_ns{0};

bool unauth_bot_cooled_down() {
    const int64_t until = g_unauth_bot_until_ns.load(std::memory_order_relaxed);
    if (until <= 0) return false;
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    if (now < until) return true;
    g_unauth_bot_until_ns.store(0, std::memory_order_relaxed);
    return false;
}

void mark_unauth_bot_cooldown() {
    const int64_t until = (std::chrono::steady_clock::now() + kUnauthBotCooldown).time_since_epoch().count();
    g_unauth_bot_until_ns.store(until, std::memory_order_relaxed);
}

void clear_unauth_bot_cooldown() {
    g_unauth_bot_until_ns.store(0, std::memory_order_relaxed);
}

bool is_bot_login_refusal(const std::string& status, const std::string& reason) {
    if (status != "LOGIN_REQUIRED") return false;
    return !icontains(reason, "age") && reason.find("\xC3\xA2ge") == std::string::npos &&
           reason.find("\xC3\x82ge") == std::string::npos && !icontains(reason, "edad") &&
           !icontains(reason, "alter") && !icontains(reason, "leeftijd");
}

std::string lang_base(std::string_view code) {
    size_t cut = code.find_first_of(".-_");
    if (cut != std::string_view::npos) code = code.substr(0, cut);
    std::string out(code);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

int audio_track_id_type(std::string_view id) {
    size_t dot = id.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= id.size()) return -1;
    std::string_view suf = id.substr(dot + 1);
    int val = -1;
    auto [ptr, ec] = std::from_chars(suf.data(), suf.data() + suf.size(), val);
    if (ec != std::errc{} || ptr != suf.data() + suf.size()) return -1;
    return val;
}

struct XTagsInfo {
    std::string acont;
    std::string lang;
};

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]), lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string base64url_decode(std::string_view in) {
    auto b64_val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    std::string out;
    out.reserve((in.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (c == '=') break;
        int v = b64_val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

bool read_varint(const uint8_t* data, size_t len, size_t& pos, uint64_t& out) {
    out = 0;
    int shift = 0;
    while (pos < len && shift < 64) {
        uint8_t b = data[pos++];
        out |= static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
    }
    return false;
}

bool skip_pb_field(const uint8_t* data, size_t len, size_t& pos, uint64_t wire_type) {
    uint64_t v = 0;
    switch (wire_type) {
        case 0: return read_varint(data, len, pos, v);
        case 1:
            if (pos + 8 > len) return false;
            pos += 8;
            return true;
        case 2:
            if (!read_varint(data, len, pos, v) || v > len - pos) return false;
            pos += static_cast<size_t>(v);
            return true;
        case 5:
            if (pos + 4 > len) return false;
            pos += 4;
            return true;
        default: return false;
    }
}

XTagsInfo parse_url_xtags(std::string_view url) {
    XTagsInfo info;
    size_t q = url.find('?');
    if (q == std::string_view::npos) return info;
    std::string_view query = url.substr(q + 1);
    std::string_view raw;
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        std::string_view part = query.substr(pos, amp - pos);
        if (part.size() >= 6 && part.compare(0, 6, "xtags=") == 0) {
            raw = part.substr(6);
            break;
        }
        pos = amp + 1;
    }
    if (raw.empty()) return info;

    std::string decoded = url_decode(raw);
    auto apply_kv = [&info](std::string_view key, std::string_view val) {
        if (key == "acont") info.acont.assign(val.data(), val.size());
        else if (key == "lang") info.lang.assign(val.data(), val.size());
    };

    // Colon-separated key=value format (e.g. "acont=original:lang=ta"); check keys explicitly so base64 '=' padding doesn't false-match.
    if (decoded.rfind("acont=", 0) == 0 || decoded.find(":acont=") != std::string::npos ||
        decoded.rfind("lang=", 0) == 0 || decoded.find(":lang=") != std::string::npos) {
        size_t start = 0;
        while (start < decoded.size()) {
            size_t colon = decoded.find(':', start);
            if (colon == std::string::npos) colon = decoded.size();
            std::string_view kv(decoded.data() + start, colon - start);
            size_t eq = kv.find('=');
            if (eq != std::string_view::npos) apply_kv(kv.substr(0, eq), kv.substr(eq + 1));
            start = colon + 1;
        }
        return info;
    }

    // Base64url-encoded Protobuf: message XTags { repeated Tag { string key = 1; string value = 2; } = 1; }
    std::string pb = base64url_decode(decoded);
    const auto* data = reinterpret_cast<const uint8_t*>(pb.data());
    size_t len = pb.size();
    size_t p = 0;
    while (p < len) {
        uint64_t tag = 0;
        if (!read_varint(data, len, p, tag)) break;
        uint64_t fn = tag >> 3, wt = tag & 7;
        if (fn == 1 && wt == 2) {
            uint64_t mlen = 0;
            if (!read_varint(data, len, p, mlen) || mlen > len - p) break;
            size_t mend = p + static_cast<size_t>(mlen);
            std::string_view key, val;
            while (p < mend) {
                uint64_t itag = 0;
                if (!read_varint(data, mend, p, itag)) {
                    p = mend;
                    break;
                }
                uint64_t ifn = itag >> 3, iwt = itag & 7;
                if ((ifn == 1 || ifn == 2) && iwt == 2) {
                    uint64_t slen = 0;
                    if (!read_varint(data, mend, p, slen) || slen > mend - p) {
                        p = mend;
                        break;
                    }
                    std::string_view sv(reinterpret_cast<const char*>(data + p), static_cast<size_t>(slen));
                    if (ifn == 1) key = sv;
                    else val = sv;
                    p += static_cast<size_t>(slen);
                } else if (!skip_pb_field(data, mend, p, iwt)) {
                    p = mend;
                    break;
                }
            }
            if (!key.empty()) apply_kv(key, val);
        } else if (!skip_pb_field(data, len, p, wt)) {
            break;
        }
    }
    return info;
}

struct VisitorState {
    std::mutex mutex;
    std::condition_variable cv;
    bool loading = false;
    std::string visitor_data;
    std::string web_client_version;
};

VisitorState& visitor_state() {
    static omega::NoDestroy<VisitorState> g_visitor;
    return *g_visitor;
}

// Harvests responseContext.visitorData from InnerTube responses (e.g. Home browse) so ensure_visitor()
// avoids downloading ~1 MB of youtube.com HTML on the first video click.
void seed_visitor_from_response(yyjson_val* root) {
    if (!yyjson_is_obj(root)) return;
    std::string v = ystr(yobj(root, "responseContext"), "visitorData");
    if (v.empty()) return;
    VisitorState& st = visitor_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.visitor_data.empty()) {
        st.visitor_data = std::move(v);
        if (st.web_client_version.empty()) {
            st.web_client_version = cfg::str({"innertube", "search", "clientVersion"});
        }
    }
}

}  // namespace

bool Client::ensure_visitor(std::string& visitor_out, std::string& version_out, std::string& error) {
    net::CancelToken* caller_ct = net::CancelScope::current();
    VisitorState& st = visitor_state();

    std::unique_lock<std::mutex> lock(st.mutex);
    while (st.loading) {
        if (caller_ct && caller_ct->is_aborted()) {
            error = "cancelled";
            return false;
        }
        st.cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    if (!st.visitor_data.empty()) {
        visitor_out = st.visitor_data;
        version_out = st.web_client_version;
        return true;
    }
    if (caller_ct && caller_ct->is_aborted()) {
        error = "cancelled";
        return false;
    }
    st.loading = true;
    lock.unlock();

    struct LoadingGuard {
        VisitorState& s;
        ~LoadingGuard() {
            {
                std::lock_guard<std::mutex> lk(s.mutex);
                s.loading = false;
            }
            s.cv.notify_all();
        }
    } guard{st};

    net::Request req;
    req.url = "https://www.youtube.com/";
    req.headers = {{"User-Agent", cfg::str({"innertube", "search", "userAgent"})}, {"Accept-Language", "en-US"}};
    net::Response res;
    {
        // Shared across screens: a leaving page must not abort visitorData fetch for another screen.
        net::CancelScope shared_scope(nullptr);
        res = net::fetch(req);
    }
    if (!res.ok()) {
        error = "youtube.com: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    const std::string key = "\"VISITOR_DATA\":\"";
    size_t at = res.body.find(key);
    if (at == std::string::npos) {
        error = "VISITOR_DATA not found";
        return false;
    }
    at += key.size();
    size_t end = res.body.find('"', at);
    if (end == std::string::npos || end == at) {
        error = "VISITOR_DATA malformed";
        return false;
    }
    std::string visitor = res.body.substr(at, end - at);
    std::string web_ver;
    const std::string ver_key = "\"INNERTUBE_CLIENT_VERSION\":\"";
    size_t v = res.body.find(ver_key);
    if (v != std::string::npos) {
        v += ver_key.size();
        size_t vend = res.body.find('"', v);
        if (vend != std::string::npos && vend > v) web_ver = res.body.substr(v, vend - v);
    }
    if (web_ver.empty()) web_ver = cfg::str({"innertube", "search", "clientVersion"});

    lock.lock();
    st.visitor_data = std::move(visitor);
    st.web_client_version = std::move(web_ver);
    visitor_out = st.visitor_data;
    version_out = st.web_client_version;
    lock.unlock();
    if (caller_ct && caller_ct->is_aborted()) {
        error = "cancelled";
        return false;
    }
    return true;
}

net::Headers Client::stream_headers() const { return {{"User-Agent", cfg::str({"innertube", "player", "userAgent"})}}; }

bool Client::player(const std::string& video_id, VideoInfo& out, std::string& error, const std::string& only_client,
                    bool prefer_auth) {
    OMEGA_PROF("yt.player");
    refusal_ = {};
    std::string visitor, web_ver, visitor_err;
    const bool have_visitor = ensure_visitor(visitor, web_ver, visitor_err);
    if (!have_visitor && !shared_auth().signed_in()) {
        error = visitor_err;
        refusal_ = {"NETWORK", error};
        return false;
    }
    // Always in the config's order, not the last client that worked first: after one video only TVHTML5 could
    // play, every video went through it (player JS + googlevideo refusing its URLs for ~5 s) while VISIONOS,
    // ~1 s, would have played them. A refused VISIONOS costs ~0.2 s.
    std::vector<cfg::ClientConfig> clients = cfg::player_clients(!only_client.empty());
    std::string errors;
    const bool signed_in = shared_auth().signed_in();
    bool has_auth_client = false;
    for (const auto& c : clients) {
        if (c.auth != "never" &&
            std::find(skipped_clients_.begin(), skipped_clients_.end(), c.effective_id()) == skipped_clients_.end()) {
            has_auth_client = true;
            break;
        }
    }
    const bool skip_unauth = only_client.empty() && signed_in && has_auth_client && unauth_bot_cooled_down();
    bool prior_auth_needed = !have_visitor || prefer_auth || skip_unauth;
    bool saw_bot_login_on_unauth = false;
    bool skipped_any_unauth = false;
    for (size_t i = 0; i < clients.size(); i++) {
        if (auto* ct = net::CancelScope::current(); ct && ct->is_aborted()) {
            error = "cancelled";
            return false;
        }
        const cfg::ClientConfig& c = clients[i];
        const std::string& cid = c.effective_id();
        if (!only_client.empty() && cid != only_client) continue;
        if (std::find(skipped_clients_.begin(), skipped_clients_.end(), cid) != skipped_clients_.end()) continue;
        if (!have_visitor && c.auth == "never") continue;
        if (c.auth == "never" && only_client.empty() && signed_in && has_auth_client &&
            (skip_unauth || prior_auth_needed)) {
            skipped_any_unauth = true;
            continue;
        }
        std::string err;
        if (try_client(c, video_id, visitor, out, err, prior_auth_needed)) {
            out.client = c.client_name;
            out.client_id = cid;
            if (saw_bot_login_on_unauth && out.used_auth) mark_unauth_bot_cooldown();
            if (i > 0) OLOG("yt: %s played through %s", video_id.c_str(), cid.c_str());
            return true;
        }
        if (c.auth == "never" && is_bot_login_refusal(refusal_.status, refusal_.reason)) {
            saw_bot_login_on_unauth = true;
        }
        if (refusal_.status == "LOGIN_REQUIRED" || refusal_.status.rfind("AGE_", 0) == 0) prior_auth_needed = true;
        OLOG("yt: %s via %s: %s", video_id.c_str(), cid.c_str(), err.c_str());
        errors += (errors.empty() ? "" : "; ") + cid + ": " + err;
    }
    if (skipped_any_unauth) {
        clear_unauth_bot_cooldown();
        for (size_t i = 0; i < clients.size(); i++) {
            if (auto* ct = net::CancelScope::current(); ct && ct->is_aborted()) {
                error = "cancelled";
                return false;
            }
            const cfg::ClientConfig& c = clients[i];
            if (c.auth != "never" || !have_visitor) continue;
            const std::string& cid = c.effective_id();
            if (std::find(skipped_clients_.begin(), skipped_clients_.end(), cid) != skipped_clients_.end()) continue;
            std::string err;
            if (try_client(c, video_id, visitor, out, err, false)) {
                out.client = c.client_name;
                out.client_id = cid;
                OLOG("yt: %s played through %s", video_id.c_str(), cid.c_str());
                return true;
            }
            OLOG("yt: %s via %s: %s", video_id.c_str(), cid.c_str(), err.c_str());
            errors += (errors.empty() ? "" : "; ") + cid + ": " + err;
        }
    }
    error = errors.empty() ? (have_visitor ? "no player client" : visitor_err) : errors;
    return false;
}

// One client: deciphering when its URLs need the player JS, and (auth "retry") once more as the signed-in
// account when YouTube wants a login (bot check, age); auth "always" sends the account right away.
bool Client::try_client(const cfg::ClientConfig& c, const std::string& video_id, const std::string& visitor,
                        VideoInfo& out, std::string& error, bool prefer_auth) {
    const bool decipher = c.decipher;
    if (decipher && !shared_decipher(c.sts_v8).ensure(error)) return false;
    const std::string& auth = c.auth;
    std::string token;
    if (auth != "never" && shared_auth().signed_in()) {
        std::string token_error;
        token = shared_auth().access_token(token_error);
    }
    if ((auth == "always" || (auth == "retry" && prefer_auth)) && !token.empty()) {
        if (player_with(c, video_id, visitor, out, error, token) && !out.formats.empty()) {
            return true;
        }
        if (auth == "always") return false;
        error.clear();
        if (player_with(c, video_id, visitor, out, error) && !out.formats.empty()) return true;
        if (error.empty()) error = decipher ? "no playable formats" : "no direct formats";
        return false;
    }
    if (player_with(c, video_id, visitor, out, error) && !out.formats.empty()) return true;
    bool account_may_help = refusal_.status == "LOGIN_REQUIRED" || refusal_.status.rfind("AGE_", 0) == 0;
    if (auth == "retry" && account_may_help && !token.empty()) {
        error.clear();
        if (player_with(c, video_id, visitor, out, error, token) && !out.formats.empty()) {
            OLOG("yt: %s played as the signed-in account", video_id.c_str());
            return true;
        }
    }
    if (error.empty()) error = decipher ? "no playable formats" : "no direct formats";
    return false;
}

bool Client::player_with(const cfg::ClientConfig& c, const std::string& video_id, const std::string& visitor,
                         VideoInfo& out, std::string& error, const std::string& access_token) {
    const bool decipher = c.decipher;
    const std::string empty_visitor;
    const std::string& eff_visitor = access_token.empty() ? visitor : empty_visitor;
    ClientDef def = client_def_from(c, eff_visitor);
    yjson::MutDoc md;
    yyjson_mut_val* body = make_context_body(md, def);
    md.add_str(body, "videoId", video_id);
    md.add_bool(body, "contentCheckOk", true);
    md.add_bool(body, "racyCheckOk", true);
    yyjson_mut_val* cpc = md.obj();
    md.add_str(cpc, "html5Preference", "HTML5_PREF_WANTS");
    if (decipher) md.add_int(cpc, "signatureTimestamp", shared_decipher(c.sts_v8).signature_timestamp());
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
    req.headers = client_headers(def, eff_visitor);
    if (!access_token.empty()) req.headers.emplace_back("Authorization", "Bearer " + access_token);
    req.body = md.dump();
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "player: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        refusal_ = res.status > 0 ? Refusal{"HTTP_" + std::to_string(res.status), ""} : Refusal{"NETWORK", res.error};
        return false;
    }

    record_response(res.body);
    YDoc doc = yparse(res.body);
    yyjson_val* r = doc.root();
    if (!yyjson_is_obj(r)) {
        error = "player: invalid json";
        return false;
    }
    seed_visitor_from_response(r);
    yyjson_val* ps = yobj(r, "playabilityStatus");
    std::string status = ystr(ps, "status");
    if (status != "OK") {
        std::string reason = ystr(ps, "reason");
        error = "playability " + status + ": " + reason;
        refusal_ = {std::move(status), std::move(reason)};
        return false;
    }
    yyjson_val* details = yobj(r, "videoDetails");
    out.id = video_id;
    out.title = ystr(details, "title");
    out.author = ystr(details, "author");
    out.length_s = yint(details, "lengthSeconds");
    out.is_live = ybool(details, "isLive");
    out.description = ystr(details, "shortDescription");
    out.channel_id = ystr(details, "channelId");
    out.views = ystr(details, "viewCount");
    out.has_audio_loudness = false;
    out.audio_loudness_db = 0.0;
    if (yyjson_val* ac = yobj(yobj(r, "playerConfig"), "audioConfig")) {
        if (yyjson_val* ld = yyjson_obj_get(ac, "loudnessDb"); yyjson_is_num(ld)) {
            out.has_audio_loudness = true;
            out.audio_loudness_db = yyjson_get_num(ld);
        }
    }
    parse_captions(yobj(r, "captions"), out);
    out.formats.clear();
    out.user_agent = def.user_agent;
    out.client = def.name;
    out.client_id = c.effective_id();
    out.client_version = def.version;
    out.used_auth = !access_token.empty();
    out.deciphered = decipher;
    out.ad_wait_ms = parse_preroll_ad_wait_ms(r);
    out.resolved_at = std::chrono::steady_clock::now();
    out.tracking_playback.clear();
    out.tracking_watchtime.clear();
    if (!access_token.empty()) {
        if (yyjson_val* pt = yobj(r, "playbackTracking")) {
            out.tracking_playback = ystr(yobj(pt, "videostatsPlaybackUrl"), "baseUrl");
            out.tracking_watchtime = ystr(yobj(pt, "videostatsWatchtimeUrl"), "baseUrl");
        }
    }
    size_t failed = 0;
    size_t drm_skipped = 0;
    size_t total_adaptive = 0;
    std::string first_err;
    if (yyjson_val* af = yarr(yobj(r, "streamingData"), "adaptiveFormats")) {
        struct RawAudioMeta {
            size_t fmt_idx;
            XTagsInfo xt;
            bool explicit_dub;
        };
        std::vector<RawAudioMeta> raw_audio;
        yyjson_arr_iter it = yyjson_arr_iter_with(af);
        while (yyjson_val* f = yyjson_arr_iter_next(&it)) {
            if (!yyjson_is_obj(f)) continue;
            ++total_adaptive;
            if (yyjson_val* drm = yarr(f, "drmFamilies"); drm && yyjson_arr_size(drm) > 0) {
                ++drm_skipped;
                continue;
            }
            if (ysv(yyjson_obj_get(f, "type")) == "FORMAT_STREAM_TYPE_OTF") continue;
            Format fmt;
            if (decipher) {
                std::string err;
                std::string sc = ystr(f, "signatureCipher");
                if (sc.empty()) sc = ystr(f, "cipher");
                if (!shared_decipher(c.sts_v8).stream_url(ystr(f, "url"), sc, fmt.url, err)) {
                    if (failed++ == 0) {
                        first_err = err;
                        OLOG("yt: decipher itag %lld: %s", static_cast<long long>(yint(f, "itag")), err.c_str());
                    }
                    continue;
                }
            } else {
                fmt.url = ystr(f, "url");
                if (fmt.url.empty()) continue;  // ciphered formats: only through a deciphering client
            }
            fmt.itag = static_cast<int>(yint(f, "itag"));
            split_mime(ystr(f, "mimeType"), fmt.mime, fmt.codecs);
            fmt.width = static_cast<int>(yint(f, "width"));
            fmt.height = static_cast<int>(yint(f, "height"));
            fmt.fps = static_cast<int>(yint(f, "fps"));
            int64_t avg_br = yint(f, "averageBitrate");
            fmt.bitrate = avg_br > 0 ? avg_br : yint(f, "bitrate");
            fmt.content_length = yint(f, "contentLength");
            fmt.audio_sample_rate = static_cast<int>(yint(f, "audioSampleRate"));
            int ch = static_cast<int>(yint(f, "audioChannels"));
            fmt.audio_channels = ch > 0 ? ch : 2;
            if (ybool(f, "isDrc")) continue;  // loudness-compressed duplicate of an audio format

            bool explicit_dub = false;
            XTagsInfo xt;
            if (fmt.is_audio()) {
                yyjson_val* track = yobj(f, "audioTrack");
                fmt.audio_track_id = ystr(track, "id");
                fmt.audio_track_name = ystr(track, "displayName");
                fmt.audio_default = ybool(track, "audioIsDefault");
                bool json_auto_dub = ybool(track, "isAutoDubbed");
                xt = parse_url_xtags(fmt.url);
                int id_type = audio_track_id_type(fmt.audio_track_id);
                fmt.audio_descriptive = (xt.acont == "descriptive") || (id_type == 2) ||
                                        icontains(fmt.audio_track_name, "descriptive");
                fmt.audio_auto_dubbed = json_auto_dub || (xt.acont == "dubbed-auto") ||
                                        (id_type == 6 || id_type == 10) ||
                                        fmt.audio_track_id.rfind("ml.", 0) == 0 ||
                                        icontains(fmt.audio_track_name, "auto-dub") ||
                                        icontains(fmt.audio_track_name, "autodub");
                explicit_dub = fmt.audio_descriptive || fmt.audio_auto_dubbed ||
                               (xt.acont == "dubbed") || (id_type == 3) ||
                               icontains(fmt.audio_track_name, "dubbed") ||
                               icontains(fmt.audio_track_name, "doublage");
                fmt.audio_original = !explicit_dub &&
                                     ((xt.acont == "original") ||
                                      icontains(fmt.audio_track_name, "original") ||
                                      (id_type == 4));
            }

            if (fmt.is_video()) {
                fmt.codec = classify_video_codec(fmt.mime, fmt.codecs);
                yyjson_val* ci = yobj(f, "colorInfo");
                std::string_view tc = ysv(ci ? yyjson_obj_get(ci, "transferCharacteristics") : nullptr);
                if (tc.find("SMPTEST2084") != std::string_view::npos) {
                    fmt.hdr_mode = HdrMode::HDR10;
                } else if (tc.find("ARIB_STD_B67") != std::string_view::npos) {
                    fmt.hdr_mode = HdrMode::HLG;
                }
            }

            if (fmt.is_audio()) raw_audio.push_back({out.formats.size(), std::move(xt), explicit_dub});
            out.formats.push_back(std::move(fmt));
        }

        // If a client omitted audioTrack JSON on a multi-audio video, synthesize ids from xtags.
        bool has_any_track_id = false;
        for (const auto& m : raw_audio) {
            if (!out.formats[m.fmt_idx].audio_track_id.empty()) {
                has_any_track_id = true;
                break;
            }
        }
        if (!has_any_track_id && !raw_audio.empty()) {
            std::vector<std::string> distinct_keys;
            for (const auto& m : raw_audio) {
                if (m.xt.lang.empty()) continue;
                std::string k = m.xt.lang + "|" + m.xt.acont;
                if (std::find(distinct_keys.begin(), distinct_keys.end(), k) == distinct_keys.end())
                    distinct_keys.push_back(std::move(k));
            }
            if (distinct_keys.size() > 1) {
                for (const auto& m : raw_audio) {
                    if (m.xt.lang.empty()) continue;
                    const char* suf = (m.xt.acont == "original")      ? ".4"
                                    : (m.xt.acont == "dubbed-auto")   ? ".10"
                                    : (m.xt.acont == "descriptive")   ? ".2"
                                    : (m.xt.acont == "dubbed")        ? ".3"
                                                                      : "";
                    out.formats[m.fmt_idx].audio_track_id = m.xt.lang + suf;
                }
            }
        }

        // Guarantee one original track on multi-track videos even if YouTube omitted explicit original markers.
        bool has_multi_playable = false;
        bool has_original = false;
        for (const auto& m : raw_audio) {
            const Format& f = out.formats[m.fmt_idx];
            if (!f.audio_track_id.empty() && is_playable_audio(out, f)) {
                has_multi_playable = true;
                if (f.audio_original) {
                    has_original = true;
                    break;
                }
            }
        }
        if (has_multi_playable && !has_original) {
            int best_score = -1;
            std::string fallback_orig_id;
            for (const auto& m : raw_audio) {
                const Format& f = out.formats[m.fmt_idx];
                if (f.audio_track_id.empty() || !is_playable_audio(out, f)) continue;
                int score = (f.audio_descriptive ? 0 : 1000) + (!m.explicit_dub ? 500 : 0) +
                            (!f.audio_auto_dubbed ? 100 : 0) + (f.audio_default ? 10 : 0);
                if (score > best_score) {
                    best_score = score;
                    fallback_orig_id = f.audio_track_id;
                }
            }
            if (!fallback_orig_id.empty()) {
                for (const auto& m : raw_audio) {
                    Format& f = out.formats[m.fmt_idx];
                    if (f.audio_track_id == fallback_orig_id) f.audio_original = true;
                }
            }
        }
    }
    if (out.formats.empty()) {
        if (total_adaptive == 0) {
            error = "no adaptiveFormats in streamingData";
        } else if (drm_skipped > 0 && failed == 0) {
            error = "0 usable of " + std::to_string(total_adaptive) + " adaptiveFormats (" +
                    std::to_string(drm_skipped) + " DRM)";
        } else if (failed > 0) {
            error = std::to_string(failed) + "/" + std::to_string(total_adaptive) + " decipher failed: " + first_err;
        } else {
            error = "0 usable of " + std::to_string(total_adaptive) + " adaptiveFormats";
        }
    }
    return true;
}

bool Client::search(const std::string& query, const std::string& continuation, Feed& out, std::string& error) {
    OMEGA_PROF("yt.search");
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/search?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = continuation.empty() ? dump_body(def, {{"query", query}}) : dump_body(def, {{"continuation", continuation}});
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "search: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    record_response(res.body);
    YDoc doc = yparse(res.body);
    if (!doc) {
        error = "search: invalid json";
        return false;
    }
    out = Feed{};
    collect(doc.root(), out);
    return true;
}

bool Client::playlist(const std::string& video_id, const std::string& playlist_id, Feed& out, std::string& title,
                      std::string& error) {
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/next?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = dump_body(def, {{"videoId", video_id}, {"playlistId", playlist_id}});
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "playlist: "+ (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    YDoc doc = yparse(res.body);
    yyjson_val* panel = doc ? yfind(doc.root(), "playlist") : nullptr;
    if (yyjson_val* inner = yobj(panel, "playlist")) panel = inner;
    yyjson_val* contents = yarr(panel, "contents");
    if (!panel || !contents) {
        error = "playlist: no playlist panel";
        return false;
    }
    yyjson_val* t = yyjson_obj_get(panel, "title");
    title = yyjson_is_str(t) ? std::string(ysv(t)) : ytext(t);
    out = Feed{};
    // The panel is a window of the list around the current video: keep what comes after it.
    std::vector<FeedItem> all;
    size_t after = 0;
    yyjson_arr_iter cit = yyjson_arr_iter_with(contents);
    while (yyjson_val* c = yyjson_arr_iter_next(&cit)) {
        yyjson_val* v = yobj(c, "playlistPanelVideoRenderer");
        if (!v) continue;
        FeedItem item;
        item.video_id = ystr(v, "videoId");
        if (item.video_id.empty()) continue;  // unavailable entries
        item.title = ytext(yobj(v, "title"));
        item.channel = ytext(yobj(v, "shortBylineText"));
        item.duration = ytext(yobj(v, "lengthText"));
        item.thumbnail = "https://i.ytimg.com/vi/" + item.video_id + "/mqdefault.jpg";
        item.playlist_id = playlist_id;
        if (ybool(v, "selected") || item.video_id == video_id) after = all.size() + 1;
        all.push_back(std::move(item));
    }
    // A window of what follows (each new video asks again, so it slides along the list): a row of hundreds of
    // cards reaches coordinates the TV's GPU does not render reliably.
    constexpr size_t kWindow = 25;
    size_t first = std::min(after, all.size());
    out.items.assign(all.begin() + static_cast<long>(first),
                     all.begin() + static_cast<long>(std::min(all.size(), first + kWindow)));
    return true;
}

bool Client::playlist_page(const std::string& playlist_id, const std::string& continuation, Feed& out,
                           std::string& title, std::string& error) {
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    std::string vl = "VL" + playlist_id;
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = continuation.empty() ? dump_body(def, {{"browseId", vl}}) : dump_body(def, {{"continuation", continuation}});
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = http_error("playlist", res);
        return false;
    }
    record_response(res.body);
    YDoc doc = yparse(res.body);
    if (!doc) {
        error = "playlist: invalid json";
        return false;
    }
    out = Feed{};
    collect(doc.root(), out);
    for (FeedItem& item : out.items) item.playlist_id = playlist_id;
    if (yyjson_val* meta = yfind(doc.root(), "playlistMetadataRenderer")) title = ystr(meta, "title");
    return true;
}

bool Client::related(const std::string& video_id, const std::string& continuation, const std::string& access_token,
                     Feed& out, std::string& error) {
    OMEGA_PROF("yt.related");
    // Signed in: TV "next" gives personalized suggestions (current video + account history).
    // Read singleColumnWatchNextResults.results in order (not the whole JSON tree), and promote
    // YouTube's organic autoplay pick to index 0 for Up Next.
    if (!access_token.empty()) {
        auto fetch_tv = [&] {
            return continuation.empty() ? post_as_account("next", {{"videoId", video_id}}, access_token)
                                        : post_as_account("next", {{"continuation", continuation}}, access_token);
        };
        std::shared_ptr<const net::Response> tv =
            continuation.empty() ? fetch_watch_next_cached("tv:" + video_id + ":" + access_token, fetch_tv)
                                 : std::make_shared<net::Response>(fetch_tv());
        YDoc tdoc = (tv && tv->ok()) ? yparse_view(tv->body) : YDoc();
        yyjson_val* t = tdoc.root();
        if (yyjson_is_obj(t)) {
            seed_visitor_from_response(t);
            out = Feed{};
            yyjson_val* sc = continuation.empty() ? yobj(yobj(t, "contents"), "singleColumnWatchNextResults") : nullptr;
            if (sc) {
                // TV /next places related shelves under `pivot` (historically also `results`).
                if (yyjson_val* pivot = yyjson_obj_get(sc, "pivot")) collect(pivot, out);
                if (out.items.empty()) {
                    if (yyjson_val* results = yyjson_obj_get(sc, "results")) collect(results, out);
                }
                if (yyjson_val* autoplay = yyjson_obj_get(sc, "autoplay")) {
                    // Prefer the NORMAL autoplay set over LOOP_ONE / replayVideoRenderer.
                    std::string next_id;
                    if (yyjson_val* sets = yarr(yobj(autoplay, "autoplay"), "sets")) {
                        yyjson_arr_iter it = yyjson_arr_iter_with(sets);
                        while (yyjson_val* st = yyjson_arr_iter_next(&it)) {
                            if (ysv(yyjson_obj_get(st, "mode")) == "NORMAL") {
                                if (yyjson_val* we = yfind(yobj(st, "autoplayVideoRenderer"), "watchEndpoint"))
                                    next_id = ystr(we, "videoId");
                                break;
                            }
                        }
                    }
                    if (next_id.empty()) {
                        if (yyjson_val* we = yfind(autoplay, "watchEndpoint")) next_id = ystr(we, "videoId");
                    }
                    if (!next_id.empty()) {
                        auto it = std::find_if(out.items.begin(), out.items.end(),
                                               [&](const FeedItem& i) { return i.video_id == next_id; });
                        if (it != out.items.end() && it != out.items.begin()) {
                            std::rotate(out.items.begin(), it, it + 1);
                        }
                    }
                }
            } else {
                collect(t, out);
            }
            out.items.erase(std::remove_if(out.items.begin(), out.items.end(),
                                           [&](const FeedItem& i) { return i.video_id == video_id; }),
                            out.items.end());
            if (!out.items.empty() || !continuation.empty()) return true;
        } else {
            error = tv ? http_error("tv next", *tv) : "tv next: failed";
            OLOG("yt: related %s: %s", video_id.c_str(), error.c_str());
            if (!continuation.empty()) return false;
        }
    }
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/next?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = continuation.empty() ? dump_body(def, {{"videoId", video_id}}) : dump_body(def, {{"continuation", continuation}});
    std::shared_ptr<const net::Response> res =
        continuation.empty() ? fetch_watch_next_cached("web:" + video_id, [&] { return net::fetch(req); })
                             : std::make_shared<net::Response>(net::fetch(req));
    if (!res || !res->ok()) {
        error = res ? ("next: " + (res->error.empty() ? "http " + std::to_string(res->status) : res->error))
                    : "next: failed";
        return false;
    }
    YDoc doc = yparse_view(res->body);
    if (!doc) {
        error = "next: invalid json";
        return false;
    }
    out = Feed{};
    // Only the secondary results column: the primary one repeats the current video.
    yyjson_val* secondary = yobj(yobj(yobj(doc.root(), "contents"), "twoColumnWatchNextResults"), "secondaryResults");
    collect(secondary ? secondary : doc.root(), out);
    out.items.erase(std::remove_if(out.items.begin(), out.items.end(),
                                   [&](const FeedItem& i) { return i.video_id == video_id; }),
                    out.items.end());
    return true;
}

namespace {

// First continuationCommand token under j.
std::string continuation_token(yyjson_val* j) {
    if (yyjson_val* cmd = yfind(j, "continuationCommand"); yyjson_is_obj(cmd))
        return ystr(cmd, "token");
    return "";
}

// Extracts the initial comments section continuation token from a WEB "next" watch-page response.
std::string find_comments_token(yyjson_val* j) {
    if (!j) return "";
    if (yyjson_is_obj(j)) {
        if (yyjson_val* isr = yobj(j, "itemSectionRenderer");
            isr && ysv(yyjson_obj_get(isr, "sectionIdentifier")) == "comment-item-section") {
            return continuation_token(isr);
        }
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            if (is_ignored_branch(ysv(k))) continue;
            std::string tok = find_comments_token(yyjson_obj_iter_get_val(k));
            if (!tok.empty()) return tok;
        }
    } else if (yyjson_is_arr(j)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(j);
        while (yyjson_val* v = yyjson_arr_iter_next(&it)) {
            std::string tok = find_comments_token(v);
            if (!tok.empty()) return tok;
        }
    }
    return "";
}

std::string chapter_title_of(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : nullptr;
    if (!v) return "";
    if (yyjson_is_str(v)) return trimmed(std::string(ysv(v)));
    if (yyjson_is_obj(v)) return trimmed(ytext(v));
    return "";
}

bool parse_timestamp_ms(std::string_view sv, int64_t& out_ms) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    if (sv.empty()) return false;
    int64_t parts[3] = {0, 0, 0};
    int count = 0;
    size_t pos = 0;
    while (pos <= sv.size()) {
        if (count >= 3) return false;
        size_t colon = sv.find(':', pos);
        std::string_view seg = colon == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, colon - pos);
        if (seg.empty()) return false;
        if (count > 0 && seg.size() != 2) return false;
        int64_t val = 0;
        for (char ch : seg) {
            if (ch < '0' || ch > '9') return false;
            val = val * 10 + (ch - '0');
        }
        parts[count++] = val;
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    if (count == 2) {
        if (parts[0] < 0 || parts[0] > 240 || parts[1] < 0 || parts[1] >= 60) return false;
        out_ms = (parts[0] * 60 + parts[1]) * 1000;
        return true;
    }
    if (count == 3) {
        if (parts[0] < 0 || parts[0] > 99 || parts[1] < 0 || parts[1] >= 60 || parts[2] < 0 || parts[2] >= 60)
            return false;
        out_ms = (parts[0] * 3600 + parts[1] * 60 + parts[2]) * 1000;
        return true;
    }
    return false;
}

void collect_chapters_from_markers_map(yyjson_val* bar, std::vector<Chapter>& out) {
    yyjson_val* map = yarr(bar, "markersMap");
    if (!map) return;
    int best_rank = 0;
    std::vector<Chapter> best;
    yyjson_arr_iter it = yyjson_arr_iter_with(map);
    while (yyjson_val* entry = yyjson_arr_iter_next(&it)) {
        std::string key = ystr(entry, "key");
        int rank = key == "DESCRIPTION_CHAPTERS" ? 3 : key == "AUTO_CHAPTERS" ? 2 : 1;
        if (rank <= best_rank) continue;
        yyjson_val* chapters = yarr(yobj(entry, "value"), "chapters");
        if (!chapters) continue;
        std::vector<Chapter> cand;
        yyjson_arr_iter cit = yyjson_arr_iter_with(chapters);
        while (yyjson_val* item = yyjson_arr_iter_next(&cit)) {
            yyjson_val* cr = yobj(item, "chapterRenderer");
            if (!cr) continue;
            std::string title = chapter_title_of(cr, "title");
            int64_t start_ms = yint(cr, "timeRangeStartMillis");
            if (!title.empty() && start_ms >= 0) cand.push_back({start_ms, std::move(title)});
        }
        if (!cand.empty()) {
            best_rank = rank;
            best = std::move(cand);
        }
    }
    out = std::move(best);
}

void walk_chapter_entities(yyjson_val* node, int& best_rank, std::vector<Chapter>& best) {
    if (!node) return;
    if (yyjson_is_obj(node)) {
        if (yyjson_val* ent = yobj(node, "macroMarkersListEntity")) {
            yyjson_val* ml = yobj(ent, "markersList");
            std::string mtype = ystr(ml, "markerType");
            if (mtype != "MARKER_TYPE_HEATMAP") {
                int rank = mtype == "MARKER_TYPE_CHAPTERS" ? 3 : mtype == "MARKER_TYPE_TIMESTAMPS" ? 2 : 1;
                if (rank > best_rank) {
                    if (yyjson_val* markers = yarr(ml, "markers")) {
                        std::vector<Chapter> cand;
                        yyjson_arr_iter mit = yyjson_arr_iter_with(markers);
                        while (yyjson_val* m = yyjson_arr_iter_next(&mit)) {
                            std::string title = chapter_title_of(m, "title");
                            int64_t start_ms = yint(m, "startMillis");
                            if (!title.empty() && start_ms >= 0) cand.push_back({start_ms, std::move(title)});
                        }
                        if (!cand.empty()) {
                            best_rank = rank;
                            best = std::move(cand);
                        }
                    }
                }
            }
        }
        yyjson_obj_iter it = yyjson_obj_iter_with(node);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            walk_chapter_entities(yyjson_obj_iter_get_val(k), best_rank, best);
        }
    } else if (yyjson_is_arr(node)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(node);
        while (yyjson_val* v = yyjson_arr_iter_next(&it)) {
            walk_chapter_entities(v, best_rank, best);
        }
    }
}

void walk_macro_markers_renderers(yyjson_val* node, std::vector<Chapter>& out) {
    if (!node || !out.empty()) return;
    if (yyjson_is_obj(node)) {
        if (yyjson_val* mm = yobj(node, "macroMarkersListRenderer")) {
            if (yyjson_val* contents = yarr(mm, "contents")) {
                std::vector<Chapter> cand;
                yyjson_arr_iter it = yyjson_arr_iter_with(contents);
                while (yyjson_val* item = yyjson_arr_iter_next(&it)) {
                    yyjson_val* ir = yobj(item, "macroMarkersListItemRenderer");
                    if (!ir) continue;
                    std::string title = chapter_title_of(ir, "title");
                    if (title.empty()) continue;
                    int64_t start_ms = -1;
                    yyjson_val* we = yobj(yobj(ir, "onTap"), "watchEndpoint");
                    yyjson_val* sts = yyjson_is_obj(we) ? yyjson_obj_get(we, "startTimeSeconds") : nullptr;
                    if (sts) {
                        if (yyjson_is_real(sts)) {
                            start_ms = static_cast<int64_t>(yyjson_get_real(sts) * 1000.0 + 0.5);
                        } else if (yyjson_is_sint(sts) || yyjson_is_uint(sts) || yyjson_is_str(sts)) {
                            start_ms = yint(we, "startTimeSeconds") * 1000;
                        }
                    }
                    if (start_ms < 0) parse_timestamp_ms(chapter_title_of(ir, "timeDescription"), start_ms);
                    if (start_ms >= 0) cand.push_back({start_ms, std::move(title)});
                }
                if (!cand.empty()) {
                    out = std::move(cand);
                    return;
                }
            }
        }
        yyjson_obj_iter it = yyjson_obj_iter_with(node);
        while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
            walk_macro_markers_renderers(yyjson_obj_iter_get_val(k), out);
            if (!out.empty()) return;
        }
    } else if (yyjson_is_arr(node)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(node);
        while (yyjson_val* v = yyjson_arr_iter_next(&it)) {
            walk_macro_markers_renderers(v, out);
            if (!out.empty()) return;
        }
    }
}

std::vector<Chapter> extract_chapters(yyjson_val* root) {
    std::vector<Chapter> chapters;
    if (yyjson_val* bar = yfind(root, "multiMarkersPlayerBarRenderer")) {
        collect_chapters_from_markers_map(bar, chapters);
    }
    if (chapters.empty()) {
        int best_rank = 0;
        if (yyjson_val* muts = yarr(yobj(yobj(root, "frameworkUpdates"), "entityBatchUpdate"), "mutations")) {
            walk_chapter_entities(muts, best_rank, chapters);
        } else {
            walk_chapter_entities(root, best_rank, chapters);
        }
    }
    if (chapters.empty()) {
        walk_macro_markers_renderers(root, chapters);
    }
    chapters.erase(std::remove_if(chapters.begin(), chapters.end(),
                                  [](const Chapter& c) { return c.start_ms < 0 || c.title.empty(); }),
                   chapters.end());
    std::stable_sort(chapters.begin(), chapters.end(),
                     [](const Chapter& a, const Chapter& b) { return a.start_ms < b.start_ms; });
    chapters.erase(std::unique(chapters.begin(), chapters.end(),
                               [](const Chapter& a, const Chapter& b) { return a.start_ms == b.start_ms; }),
                   chapters.end());
    if (chapters.size() > 500) chapters.resize(500);
    return chapters;
}

}  // namespace

bool Client::details(const std::string& video_id, const std::string& access_token, VideoDetails& out,
                     std::string& error) {
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/next?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = dump_body(def, {{"videoId", video_id}});

    // Fetch the account's subscription state (TV "next") concurrently with the WEB "next" page.
    std::shared_ptr<const net::Response> tv;
    std::thread tv_thread;
    net::CancelToken* parent_ct = net::CancelScope::current();
    if (!access_token.empty()) {
        tv_thread = std::thread([&] {
            net::CancelScope scope(parent_ct);
            tv = fetch_watch_next_cached("tv:" + video_id + ":" + access_token,
                                         [&] { return post_as_account("next", {{"videoId", video_id}}, access_token); });
        });
    }
    std::shared_ptr<const net::Response> res = fetch_watch_next_cached("web:" + video_id, [&] { return net::fetch(req); });
    if (tv_thread.joinable()) tv_thread.join();

    if (!res || !res->ok()) {
        error = res ? http_error("next", *res) : "next: failed";
        return false;
    }
    YDoc doc = yparse_view(res->body);
    yyjson_val* r = doc.root();
    if (!r) {
        error = "next: invalid json";
        return false;
    }
    out = VideoDetails{};
    if (yyjson_val* primary = yfind(r, "videoPrimaryInfoRenderer"))
        out.date = ytext(yobj(primary, "dateText"));
    if (yyjson_val* owner = yfind(r, "videoOwnerRenderer")) {
        out.channel = ytext(yobj(owner, "title"));
        out.channel_avatar = ythumb(yobj(owner, "thumbnail"));
        out.subscribers = ytext(yobj(owner, "subscriberCountText"));
        // The channel link moved from navigationEndpoint into the title runs: take any browseId under the owner.
        if (yyjson_val* browse = yfind(owner, "browseId"); yyjson_is_str(browse))
            out.channel_id.assign(yyjson_get_str(browse), yyjson_get_len(browse));
    }
    if (out.channel_id.empty())
        if (yyjson_val* sub = yfind(r, "subscribeButtonRenderer"); yyjson_is_obj(sub))
            out.channel_id = ystr(sub, "channelId");
    if (out.channel_avatar.compare(0, 2, "//") == 0) out.channel_avatar = "https:" + out.channel_avatar;
    if (yyjson_val* lb = yfind(r, "likeButtonViewModel")) {
        if (yyjson_val* def_btn = yfind(lb, "defaultButtonViewModel")) {
            if (yyjson_val* vm = yfind(def_btn, "buttonViewModel")) {
                std::string t = ystr(vm, "title");
                if (!t.empty()) out.like_count = trimmed(std::move(t));
            }
        }
        if (out.like_count.empty()) {
            if (yyjson_val* ent = yfind(lb, "likeCountEntity")) {
                if (yyjson_val* txt = yfind(ent, "likeCountIfIndifferent"))
                    out.like_count = ytext(txt);
            }
        }
    } else if (yyjson_val* seg = yfind(r, "segmentedLikeDislikeButtonRenderer")) {
        if (yyjson_val* lb = yfind(seg, "likeButton"))
            out.like_count = ytext(yobj(yobj(lb, "toggleButtonRenderer"), "defaultText"));
    }
    if (out.like_count.find_first_of("0123456789") == std::string::npos) out.like_count.clear();
    // Cache the comments section continuation token from this WEB "next" response so opening Comments
    // skips a redundant ~1.5 MB watch-page fetch and parse.
    if (std::string comments_tok = find_comments_token(r); !comments_tok.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_comments_video_id_ = video_id;
        cached_comments_token_ = std::move(comments_tok);
        cached_comments_at_ = std::chrono::steady_clock::now();
    }
    out.chapters = extract_chapters(r);
    doc.reset();  // release the WEB arena before parsing the TV account-state arena

    // Parse the account's subscribe state fetched above.
    if (!access_token.empty()) {
        YDoc tdoc = (tv && tv->ok()) ? yparse_view(tv->body) : YDoc();
        yyjson_val* t = tdoc.root();
        if (yyjson_is_obj(t)) {
            if (yyjson_val* sub = yfind(t, "subscribeButtonRenderer"); yyjson_is_obj(sub)) {
                if (yyjson_obj_get(sub, "subscribed")) out.subscribed = ybool(sub, "subscribed") ? 1 : 0;
                if (out.channel_id.empty()) out.channel_id = ystr(sub, "channelId");
            }
            if (out.subscribed < 0) {
                if (yyjson_val* sse = yfind(t, "subscriptionStateEntity"); yyjson_is_obj(sse)) {
                    if (yyjson_obj_get(sse, "subscribed")) out.subscribed = ybool(sse, "subscribed") ? 1 : 0;
                }
            }
        } else {
            OLOG("yt: details %s: account state %s", video_id.c_str(), tv ? http_error("tv next", *tv).c_str() : "failed");
        }
    }
    return true;
}

bool Client::channel(const std::string& channel_id, const std::string& continuation, Feed& out, ChannelInfo& header,
                     std::string& error) {
    OMEGA_PROF("yt.channel");
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false";
    req.headers = client_headers(def, visitor);
    req.body = continuation.empty()
                   ? dump_body(def, {{"browseId", channel_id}, {"params", "EgZ2aWRlb3PyBgQKAjoA"}})  // "Vidéos" tab
                   : dump_body(def, {{"continuation", continuation}});
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = http_error("channel", res);
        return false;
    }
    record_response(res.body);
    YDoc doc = yparse(res.body);
    yyjson_val* r = doc.root();
    if (!r) {
        error = "channel: invalid json";
        return false;
    }
    out = Feed{};
    collect(r, out);
    if (yyjson_val* meta = yfind(r, "channelMetadataRenderer")) {
        header.title = ystr(meta, "title");
        header.avatar = ythumb(yobj(meta, "avatar"));
    }
    if (yyjson_val* page = yfind(r, "pageHeaderViewModel")) {
        std::vector<std::string> parts;
        texts_under(page, "metadataParts", parts);
        for (const std::string& p : parts)
            if (contains_any(p, {"abonn", "subscriber"})) header.subscribers = p;
    }
    // Videos of a channel page carry no channel name: lockups then list [views, age] where parse_lockup
    // expects [channel, views, age].
    for (FeedItem& item : out.items) {
        if (contains_any(item.channel, {"vue", "view"})) {
            item.published = item.views;
            item.views = item.channel;
            item.channel.clear();
        }
        if (item.channel.empty()) item.channel = header.title;
    }
    return true;
}

namespace {

std::string ypath_str(yyjson_val* j, std::initializer_list<const char*> path) {
    yyjson_val* at = j;
    for (const char* k : path) {
        if (!yyjson_is_obj(at)) return "";
        at = yyjson_obj_get(at, k);
        if (!at) return "";
    }
    return yyjson_is_str(at) ? std::string(yyjson_get_str(at), yyjson_get_len(at)) : "";
}

// New layout: the thread only holds keys, the texts are commentEntityPayload mutations of frameworkUpdates.
Comment comment_from_entity(yyjson_val* p) {
    Comment c;
    yyjson_val* props = yobj(p, "properties");
    yyjson_val* author = yobj(p, "author");
    yyjson_val* toolbar = yobj(p, "toolbar");
    c.id = ystr(props, "commentId");
    c.text = ypath_str(props, {"content", "content"});
    c.published = ystr(props, "publishedTime");
    c.author = ystr(author, "displayName");
    c.avatar = ystr(author, "avatarThumbnailUrl");
    c.creator = ybool(author, "isCreator");
    if (c.avatar.empty())
        if (yyjson_val* src = yfind(yobj(p, "avatar"), "sources"); yyjson_is_arr(src))
            if (yyjson_val* last = yyjson_arr_get_last(src)) c.avatar = ystr(last, "url");
    c.likes = trimmed(ystr(toolbar, "likeCountNotliked"));
    if (c.likes == "0") c.likes.clear();
    c.replies = trimmed(ystr(toolbar, "replyCount"));
    if (c.replies == "0") c.replies.clear();
    return c;
}

// Old layout: commentRenderer carries everything.
Comment comment_from_renderer(yyjson_val* r) {
    Comment c;
    c.id = ystr(r, "commentId");
    c.author = ytext(yobj(r, "authorText"));
    c.avatar = ythumb(yobj(r, "authorThumbnail"));
    c.text = ytext(yobj(r, "contentText"));
    c.published = ytext(yobj(r, "publishedTimeText"));
    c.likes = trimmed(ytext(yobj(r, "voteCount")));
    if (yyjson_is_obj(r) && yyjson_obj_get(r, "replyCount"))
        c.replies = std::to_string(yint(r, "replyCount"));
    if (c.replies == "0") c.replies.clear();
    c.creator = ybool(r, "authorIsChannelOwner");
    c.pinned = yyjson_is_obj(r) && yyjson_obj_get(r, "pinnedCommentBadge") != nullptr;
    return c;
}

// Header + threads + next page of a comments continuation answer (reload or append), or of a create_comment one.
void parse_comments(yyjson_val* r, CommentPage& out) {
    std::unordered_map<std::string_view, yyjson_val*> entities;
    if (yyjson_val* mutations = yarr(yobj(yobj(r, "frameworkUpdates"), "entityBatchUpdate"), "mutations")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(mutations);
        while (yyjson_val* m = yyjson_arr_iter_next(&it)) {
            yyjson_val* e = yobj(yobj(m, "payload"), "commentEntityPayload");
            if (!e) continue;
            if (std::string_view ek = ysv(yyjson_obj_get(m, "entityKey")); !ek.empty()) entities[ek] = e;
            if (std::string_view k = ysv(yyjson_obj_get(e, "key")); !k.empty()) entities[k] = e;
        }
    }
    auto from_view_model = [&](yyjson_val* vm, Comment& c) {
        yyjson_val* model = yobj(vm, "commentViewModel");
        if (!model) model = vm;
        auto e = entities.find(ysv(yyjson_is_obj(model) ? yyjson_obj_get(model, "commentKey") : nullptr));
        if (e == entities.end()) return false;
        c = comment_from_entity(e->second);
        c.pinned = yyjson_is_obj(model) && yyjson_obj_get(model, "pinnedText") != nullptr;
        return true;
    };
    auto add = [&](Comment c) {
        if (c.avatar.compare(0, 2, "//") == 0) c.avatar = "https:" + c.avatar;
        if (!c.text.empty() || !c.author.empty()) out.items.push_back(std::move(c));
    };
    std::function<void(yyjson_val*)> walk = [&](yyjson_val* j) {
        if (!j) return;
        if (yyjson_is_arr(j)) {
            yyjson_arr_iter it = yyjson_arr_iter_with(j);
            while (yyjson_val* e = yyjson_arr_iter_next(&it)) walk(e);
            return;
        }
        if (!yyjson_is_obj(j)) return;
        yyjson_obj_iter it = yyjson_obj_iter_with(j);
        while (yyjson_val* kp = yyjson_obj_iter_next(&it)) {
            std::string_view k = ysv(kp);
            yyjson_val* v = yyjson_obj_iter_get_val(kp);
            if (is_ignored_branch(k) || k == "frameworkUpdates") continue;
            if (k == "commentsHeaderRenderer" && yyjson_is_obj(v)) {
                out.count = ytext(yobj(v, "countText"));
                if (out.count.empty()) out.count = ytext(yobj(v, "commentsCount"));
                if (yyjson_val* items = yfind(v, "subMenuItems"); yyjson_is_arr(items)) {
                    if (yyjson_val* i0 = yyjson_arr_get(items, 0)) out.sort_top = continuation_token(i0);
                    if (yyjson_val* i1 = yyjson_arr_get(items, 1)) out.sort_newest = continuation_token(i1);
                }
                if (yyjson_val* params = yfind(v, "createCommentParams"); yyjson_is_str(params))
                    out.create_params.assign(yyjson_get_str(params), yyjson_get_len(params));
            } else if (k == "commentThreadRenderer" && yyjson_is_obj(v)) {
                Comment c;
                if (yyjson_val* vm = yfind(v, "commentViewModel")) {
                    if (!from_view_model(vm, c)) continue;
                } else if (yyjson_val* cr = yfind(v, "commentRenderer")) {
                    c = comment_from_renderer(cr);
                } else {
                    continue;
                }
                if (yyjson_val* rep = yyjson_obj_get(v, "replies")) c.reply_token = continuation_token(rep);
                add(std::move(c));
            } else if (k == "commentViewModel" && yyjson_is_obj(v)) {
                // A reply: outside any thread.
                Comment c;
                if (from_view_model(v, c)) add(std::move(c));
            } else if (k == "commentRenderer" && yyjson_is_obj(v)) {
                add(comment_from_renderer(v));
            } else if (k == "continuationItemRenderer" && yyjson_is_obj(v)) {
                // The thread's own replies continuation sits inside commentThreadRenderer, skipped above.
                std::string token = continuation_token(v);
                if (!token.empty()) out.continuation = std::move(token);
            } else {
                walk(v);
            }
        }
    };
    walk(r);
}

// Params of the comment endpoints. YouTube only hands them to WEB sessions, which refuse the TV OAuth token, so
// they are built here: protobuf, base64, '=' percent-encoded.
void pb_varint(std::string& out, uint64_t v) {
    for (; v >= 0x80; v >>= 7) out += static_cast<char>((v & 0x7f) | 0x80);
    out += static_cast<char>(v);
}

void pb_int(std::string& out, int field, uint64_t v) {
    pb_varint(out, static_cast<uint64_t>(field) << 3);
    pb_varint(out, v);
}

void pb_string(std::string& out, int field, const std::string& v) {
    pb_varint(out, (static_cast<uint64_t>(field) << 3) | 2);
    pb_varint(out, v.size());
    out += v;
}

std::string params_token(const std::string& pb) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((pb.size() + 2) / 3) * 4 + 4);
    for (size_t i = 0; i < pb.size(); i += 3) {
        size_t left = pb.size() - i;
        unsigned n = static_cast<unsigned char>(pb[i]) << 16;
        if (left > 1) n |= static_cast<unsigned char>(pb[i + 1]) << 8;
        if (left > 2) n |= static_cast<unsigned char>(pb[i + 2]);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        if (left > 1) out += kAlphabet[(n >> 6) & 63];
        else out += "%3D";
        if (left > 2) out += kAlphabet[n & 63];
        else out += "%3D";
    }
    return out;
}

// {2: videoId, [4: commentId,] 5: {1: 0}, 10: 7}: a comment, or a reply in a thread.
std::string create_params(const std::string& video_id, const std::string& comment_id) {
    if (video_id.empty()) return "";
    std::string pb, inner;
    pb_string(pb, 2, video_id);
    if (!comment_id.empty()) pb_string(pb, 4, comment_id);
    pb_int(inner, 1, 0);
    pb_string(pb, 5, inner);
    pb_int(pb, 10, 7);
    return params_token(pb);
}

// {1: action, 2: 2, 3: commentId, 5: videoId, 6: 0, 7: undo, 23: " "}, as in the WEB toolbar's own commands.
std::string comment_action_params(int action, bool undo, const std::string& video_id, const std::string& comment_id) {
    std::string pb;
    pb_int(pb, 1, static_cast<uint64_t>(action));
    pb_int(pb, 2, 2);
    pb_string(pb, 3, comment_id);
    pb_string(pb, 5, video_id);
    pb_int(pb, 6, 0);
    pb_int(pb, 7, undo ? 1 : 0);
    pb_string(pb, 23, " ");
    return params_token(pb);
}

// The account's vote on each comment: the TV client answers the same continuation as WEB, as commentRenderers
// carrying it. Cosmetic: on any failure the comments simply show no vote.
void apply_votes(net::Response& res, CommentPage& page) {
    if (!res.ok()) {
        OLOG("yt: comment votes: http %d", res.status);
        return;
    }
    YDoc doc = yparse(res.body);
    if (!doc) return;
    std::unordered_map<std::string_view, std::string_view> votes;
    std::function<void(yyjson_val*)> walk = [&](yyjson_val* j) {
        if (!j) return;
        if (yyjson_is_arr(j)) {
            yyjson_arr_iter it = yyjson_arr_iter_with(j);
            while (yyjson_val* e = yyjson_arr_iter_next(&it)) walk(e);
        } else if (yyjson_is_obj(j)) {
            yyjson_obj_iter it = yyjson_obj_iter_with(j);
            while (yyjson_val* kp = yyjson_obj_iter_next(&it)) {
                std::string_view k = ysv(kp);
                yyjson_val* v = yyjson_obj_iter_get_val(kp);
                if (is_ignored_branch(k)) continue;
                if (k == "commentRenderer" && yyjson_is_obj(v)) {
                    std::string_view cid = ysv(yyjson_obj_get(v, "commentId"));
                    if (!cid.empty()) {
                        votes[cid] = ybool(v, "isLiked") ? std::string_view("LIKE") : ysv(yyjson_obj_get(v, "voteStatus"));
                    }
                } else {
                    walk(v);
                }
            }
        }
    };
    walk(doc.root());
    for (Comment& c : page.items) {
        auto v = votes.find(c.id);
        if (v == votes.end()) continue;
        c.liked = v->second == "LIKE";
        c.disliked = v->second == "DISLIKE";
    }
}

}  // namespace

bool Client::comments(const std::string& video_id, const std::string& continuation, const std::string& access_token,
                      CommentPage& out, std::string& error) {
    OMEGA_PROF("yt.comments");
    std::string visitor, web_ver;
    if (!ensure_visitor(visitor, web_ver, error)) return false;
    ClientDef def = client_def("search", visitor, web_ver);
    auto next = [&](std::initializer_list<std::pair<const char*, std::string_view>> fields, YDoc& doc) {
        net::Request req;
        req.method = "POST";
        req.url = "https://www.youtube.com/youtubei/v1/next?prettyPrint=false";
        req.headers = client_headers(def, visitor);
        req.body = dump_body(def, fields);
        net::Response res = net::fetch(req);
        if (!res.ok()) {
            error = http_error("comments", res);
            return false;
        }
        record_response(res.body);
        doc = yparse(res.body);
        if (!doc) {
            error = "comments: invalid json";
            return false;
        }
        return true;
    };
    out = CommentPage{};
    std::string token = continuation;
    bool from_cache = false;
    if (token.empty()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cached_comments_video_id_ == video_id && !cached_comments_token_.empty() &&
                std::chrono::steady_clock::now() - cached_comments_at_ < std::chrono::minutes(10)) {
                token = cached_comments_token_;
                from_cache = true;
            }
        }
        if (token.empty()) {
            // The watch page only holds the continuation of the comments section; reuse the shared WEB "next" fetch.
            net::Request wreq;
            wreq.method = "POST";
            wreq.url = "https://www.youtube.com/youtubei/v1/next?prettyPrint=false";
            wreq.headers = client_headers(def, visitor);
            wreq.body = dump_body(def, {{"videoId", video_id}});
            auto wres = fetch_watch_next_cached("web:" + video_id, [&] { return net::fetch(wreq); });
            if (!wres || !wres->ok()) {
                error = wres ? http_error("comments", *wres) : "comments: failed";
                return false;
            }
            record_response(wres->body);
            YDoc watch = yparse_view(wres->body);
            if (!watch) {
                error = "comments: invalid json";
                return false;
            }
            token = find_comments_token(watch.root());
            if (!token.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                cached_comments_video_id_ = video_id;
                cached_comments_token_ = token;
                cached_comments_at_ = std::chrono::steady_clock::now();
            } else {
                out.disabled = true;  // turned off, or a live chat instead
                return true;
            }
        }
    }
    // Fetch the account's votes (TV "next") concurrently with the WEB comments page when signed in.
    net::Response votes_res;
    std::thread votes_thread;
    net::CancelToken* parent_ct = net::CancelScope::current();
    if (!access_token.empty()) {
        votes_thread = std::thread([&] {
            net::CancelScope scope(parent_ct);
            votes_res = post_as_account("next", {{"continuation", token}}, access_token);
        });
    }
    YDoc doc;
    bool ok = next({{"continuation", token}}, doc);
    if (votes_thread.joinable()) votes_thread.join();
    if (!ok && from_cache) {
        // Fallback if the cached continuation token expired or failed: fetch the watch page normally.
        YDoc watch;
        if (!next({{"videoId", video_id}}, watch)) return false;
        token = find_comments_token(watch.root());
        if (token.empty()) {
            out.disabled = true;
            return true;
        }
        if (!access_token.empty()) {
            votes_thread = std::thread([&] {
                net::CancelScope scope(parent_ct);
                votes_res = post_as_account("next", {{"continuation", token}}, access_token);
            });
        }
        ok = next({{"continuation", token}}, doc);
        if (votes_thread.joinable()) votes_thread.join();
    }
    if (!ok) return false;
    parse_comments(doc.root(), out);
    doc.reset();  // release WEB comments arena before parsing TV votes arena
    if (out.create_params.empty()) out.create_params = create_params(video_id, "");
    if (!access_token.empty() && !out.items.empty()) apply_votes(votes_res, out);
    return true;
}

bool Client::warm_visitor(std::string& error) {
    std::string visitor, web_ver;
    return ensure_visitor(visitor, web_ver, error);
}

bool Client::browse(const std::string& browse_id, const std::string& continuation, const std::string& access_token,
                    Feed& out, std::string& error) {
    OMEGA_PROF("yt.browse");
    ClientDef def = client_def("browse", "");
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false";
    req.headers = client_headers(def, "");
    req.headers.emplace_back("Authorization", "Bearer " + access_token);
    req.body = continuation.empty() ? dump_body(def, {{"browseId", browse_id}}) : dump_body(def, {{"continuation", continuation}});
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "browse " + browse_id + ": " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    record_response(res.body);
    YDoc doc;
    {
        OMEGA_PROF("yt.browse.parse");
        doc = yparse(res.body);
        if (!doc) {
            error = "browse: invalid json";
            return false;
        }
        seed_visitor_from_response(doc.root());
        out = Feed{};
        if (browse_id == "FEwhat_to_watch") {
            // Home: rows by topic (next pages bring more rows).
            collect_shelves(doc.root(), out);
        } else {
            // Subscriptions "Tous" tab: a titled "most relevant" shelf, then untitled shelves in date order.
            Feed picked;
            collect(doc.root(), out, browse_id == "FEsubscriptions" && continuation.empty() ? &picked : nullptr);
            out.highlights = std::move(picked.items);
        }
    }
    return true;
}

bool suggest(const std::string& query, std::vector<std::string>& out, std::string& error) {
    std::string q;
    for (unsigned char c : query) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            q += static_cast<char>(c);
        } else {
            char hex[4];
            snprintf(hex, sizeof(hex), "%%%02X", c);
            q += hex;
        }
    }
    net::Request req;
    req.url = "https://suggestqueries.google.com/complete/search?client=firefox&ds=yt&ie=utf-8&oe=utf-8&hl=" + cfg::language() + "&q=" + q;
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "suggest: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    YDoc doc = yparse(res.body);  // ["query", ["s1", "s2", ...]]
    out.clear();
    if (yyjson_val* r = doc.root(); yyjson_is_arr(r)) {
        if (yyjson_val* arr = yyjson_arr_get(r, 1); yyjson_is_arr(arr)) {
            yyjson_arr_iter it = yyjson_arr_iter_with(arr);
            while (yyjson_val* s = yyjson_arr_iter_next(&it))
                if (yyjson_is_str(s)) out.emplace_back(yyjson_get_str(s), yyjson_get_len(s));
        }
    }
    return true;
}

void Client::record_response(const std::string& body) {
    if (!capture_response_) return;
    std::lock_guard<std::mutex> lock(mutex_);
    last_response_ = body;
}

Client& shared_client() {
    static omega::NoDestroy<Client> client;
    return *client;
}

std::string Format::video_codec() const {
    if (!is_video()) return "";
    VideoCodec c = codec != VideoCodec::Unknown ? codec : classify_video_codec(mime, codecs);
    switch (c) {
        case VideoCodec::H264: return "avc1";
        case VideoCodec::VP9: return "vp9";
        case VideoCodec::AV1: return "av01";
        default: return "";
    }
}

std::vector<const Format*> rank_videos(const VideoInfo& info, int max_height, const std::vector<std::string>& codecs) {
    const long no_match = static_cast<long>(codecs.size());
    auto find_codec_pref = [&](const char* name) -> long {
        auto it = std::find(codecs.begin(), codecs.end(), name);
        return it != codecs.end() ? static_cast<long>(it - codecs.begin()) : no_match;
    };
    const long pref_h264 = find_codec_pref("avc1");
    const long pref_vp9 = find_codec_pref("vp9");
    const long pref_av1 = find_codec_pref("av01");

    auto codec_of = [](const Format* f) -> VideoCodec {
        if (!f->is_video()) return VideoCodec::Unknown;
        return f->codec != VideoCodec::Unknown ? f->codec : classify_video_codec(f->mime, f->codecs);
    };
    auto pref = [&](VideoCodec c) -> long {
        switch (c) {
            case VideoCodec::H264: return pref_h264;
            case VideoCodec::VP9: return pref_vp9;
            case VideoCodec::AV1: return pref_av1;
            default: return no_match;
        }
    };
    std::vector<const Format*> out;
    out.reserve(info.formats.size());
    for (const Format& f : info.formats)
        if (f.height > 0 && f.height <= max_height && pref(codec_of(&f)) < no_match) out.push_back(&f);
    auto hdr_rank = [](HdrMode m) -> int {
        if (m == HdrMode::HDR10) return 2;
        if (m == HdrMode::HLG) return 1;
        return 0;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Format* a, const Format* b) {
        if (a->height != b->height) return a->height > b->height;
        int ha = hdr_rank(a->hdr_mode), hb = hdr_rank(b->hdr_mode);
        if (ha != hb) return ha > hb;
        if (a->fps != b->fps) return a->fps > b->fps;
        long pa = pref(codec_of(a)), pb = pref(codec_of(b));
        if (pa != pb) return pa < pb;
        bool a_prem = (a->itag == 356 || a->itag == 616);
        bool b_prem = (b->itag == 356 || b->itag == 616);
        if (a_prem != b_prem) return a_prem > b_prem;
        return a->bitrate > b->bitrate;
    });
    return out;
}

std::vector<std::string> parse_codec_list(const std::string& list) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= list.size()) {
        size_t comma = list.find(',', start);
        if (comma == std::string::npos) comma = list.size();
        std::string_view sv(list.data() + start, comma - start);
        while (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
        while (!sv.empty() && sv.back() == ' ') sv.remove_suffix(1);
        if (!sv.empty()) out.emplace_back(sv);
        start = comma + 1;
    }
    return out;
}

bool is_playable_audio(const VideoInfo& info, const Format& f) {
    if (!f.is_audio() || f.audio_channels > 8) return false;
    if (f.mime == "audio/mp4" && f.codecs.compare(0, 4, "mp4a") == 0) return true;
    if (!info.is_live && f.mime == "audio/webm" && f.codecs == "opus") return true;
    return false;
}

std::vector<const Format*> rank_audios(const VideoInfo& info, const std::string& track) {
    // The track to play: exact id, else same language ("fr" matches "fr.3" and "fr-FR.3", preferring original /
    // human dub / non-descriptive tracks), else the creator's original track.
    std::string wanted;
    if (!track.empty()) {
        for (const Format& f : info.formats)
            if (is_playable_audio(info, f) && f.audio_track_id == track) {
                wanted = track;
                break;
            }
        if (wanted.empty()) {
            std::string lang = lang_base(track);
            int best_score = -1;
            for (const Format& f : info.formats) {
                if (!is_playable_audio(info, f) || f.audio_track_id.empty()) continue;
                if (lang_base(f.audio_track_id) != lang) continue;
                int score = (f.audio_descriptive ? 0 : 100) +
                            (f.audio_original ? 20 : (!f.audio_auto_dubbed ? 10 : 0)) +
                            (f.audio_default ? 1 : 0);
                if (score > best_score) {
                    best_score = score;
                    wanted = f.audio_track_id;
                }
            }
        }
    }
    if (wanted.empty()) {
        int best_score = -1;
        for (const Format& f : info.formats) {
            if (!is_playable_audio(info, f) || f.audio_track_id.empty()) continue;
            int score = (f.audio_descriptive ? 0 : 1000) + (f.audio_original ? 500 : 0) +
                        (!f.audio_auto_dubbed ? 100 : 0) + (f.audio_default ? 10 : 0);
            if (score > best_score) {
                best_score = score;
                wanted = f.audio_track_id;
            }
        }
    }
    std::vector<const Format*> out;
    for (const Format& f : info.formats) {
        if (!is_playable_audio(info, f) || (!wanted.empty() && f.audio_track_id != wanted)) continue;
        out.push_back(&f);
    }
    // Weight Opus ~1.35x AAC: 128-160k Opus (itag 251) beats 128k AAC (140), while 256k Premium AAC (141) beats
    // 128-160k Opus and 128k AAC beats low-bitrate 48-64k Opus (249/250).
    auto effective_audio_bitrate = [](const Format* f) -> int64_t {
        int64_t weight = (f->codecs == "opus") ? 135 : 100;
        return (f->bitrate * weight) / 100;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Format* a, const Format* b) {
        // Prefer native mono/stereo over downmixed multi-channel so 2.0 streams keep native mastering & bitrate.
        const bool a_stereo = (a->audio_channels <= 2);
        const bool b_stereo = (b->audio_channels <= 2);
        if (a_stereo != b_stereo) return a_stereo > b_stereo;
        int64_t ea = effective_audio_bitrate(a), eb = effective_audio_bitrate(b);
        if (ea != eb) return ea > eb;
        bool a_opus = (a->codecs == "opus");
        bool b_opus = (b->codecs == "opus");
        if (a_opus != b_opus) return a_opus > b_opus;
        return a->bitrate > b->bitrate;
    });
    return out;
}

const Format* pick_audio(const VideoInfo& info, const std::string& track) {
    auto list = rank_audios(info, track);
    return list.empty() ? nullptr : list.front();
}

bool fetch_captions(const std::string& url, const std::string& translate_to, std::vector<CaptionCue>& out,
                    std::string& error) {
    net::Request req;
    std::string base = drop_param(drop_param(url, "fmt"), "tlang");
    if (base.find('?') == std::string::npos) base += "?fmt=json3";
    else if (base.back() == '?' || base.back() == '&') base += "fmt=json3";
    else base += "&fmt=json3";
    req.url = std::move(base);
    if (!translate_to.empty()) req.url += "&tlang=" + translate_to;
    req.headers = {{"User-Agent", cfg::str({"innertube", "search", "userAgent"})}};
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "captions: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    if (res.body.empty()) {
        error = "captions: empty answer";
        return false;
    }
    YDoc doc = yparse(res.body);
    yyjson_val* r = doc.root();
    if (!yyjson_is_obj(r)) {
        error = "captions: invalid json";
        return false;
    }
    out.clear();
    // json3: events[].{tStartMs, dDurationMs, segs:[{utf8}]}; ASR tracks split lines into word segments.
    if (yyjson_val* events = yarr(r, "events")) {
        out.reserve(yyjson_arr_size(events));
        yyjson_arr_iter eit = yyjson_arr_iter_with(events);
        while (yyjson_val* e = yyjson_arr_iter_next(&eit)) {
            yyjson_val* segs = yarr(e, "segs");
            if (!segs) continue;
            CaptionCue cue;
            yyjson_arr_iter sit = yyjson_arr_iter_with(segs);
            while (yyjson_val* seg = yyjson_arr_iter_next(&sit)) {
                std::string_view sv = ysv(yyjson_is_obj(seg) ? yyjson_obj_get(seg, "utf8") : nullptr);
                cue.text.append(sv.data(), sv.size());
            }
            size_t first = cue.text.find_first_not_of(" \r\n\t");
            if (first == std::string::npos) continue;
            cue.text = cue.text.substr(first, cue.text.find_last_not_of(" \r\n\t") + 1 - first);
            cue.start_ms = yint(e, "tStartMs");
            int64_t dur = yint(e, "dDurationMs");
            cue.end_ms = dur > 0 ? cue.start_ms + dur : 0;
            out.push_back(std::move(cue));
        }
    }
    // Infer end_ms for cues that omit dDurationMs (common on ASR / live-originated json3 tracks).
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i].end_ms > out[i].start_ms) continue;
        if (i + 1 < out.size() && out[i + 1].start_ms > out[i].start_ms) {
            out[i].end_ms = std::min(out[i + 1].start_ms, out[i].start_ms + int64_t{5000});
        } else {
            out[i].end_ms = out[i].start_ms + 3000;
        }
    }
    return true;
}

bool set_subscribed(const std::string& channel_id, bool subscribe, const std::string& access_token, std::string& error) {
    std::string endpoint = subscribe ? "subscription/subscribe" : "subscription/unsubscribe";
    net::Response res = post_as_account_fn(endpoint, access_token, [&](yjson::MutDoc& md, yyjson_mut_val* body) {
        yyjson_mut_val* ids = md.arr();
        yyjson_mut_arr_append(ids, md.str_val(channel_id));
        md.add_val(body, "channelIds", ids);
    });
    if (!res.ok()) {
        error = http_error(endpoint.c_str(), res);
        return false;
    }
    return true;
}

namespace {

// A comment or reply creation: only a succeeded status or the new comment itself counts (a 200 can be a refusal).
bool create_comment_request(const char* endpoint,
                            std::initializer_list<std::pair<const char*, std::string_view>> fields,
                            const std::string& access_token, Comment& out, std::string& error) {
    net::Response res = post_as_account(endpoint, fields, access_token);
    if (!res.ok()) {
        error = http_error(endpoint, res);
        OLOG("yt: %s %s", error.c_str(), res.body.substr(0, 300).c_str());
        return false;
    }
    std::string body_preview = res.body.substr(0, 600);
    YDoc doc = yparse(res.body);
    CommentPage page;
    std::string status;
    if (yyjson_val* r = doc.root(); yyjson_is_obj(r)) {
        parse_comments(r, page);
        status = ystr(yobj(r, "actionResult"), "status");
    }
    if (page.items.empty() && status != "STATUS_SUCCEEDED") {
        error = std::string(endpoint) + ": refused" + (status.empty() ? std::string() : " (" + status + ")");
        OLOG("yt: %s %s", error.c_str(), body_preview.c_str());
        return false;
    }
    if (!page.items.empty()) out = page.items.front();
    return true;
}

}  // namespace

bool post_comment(const std::string& create_params, const std::string& text, const std::string& access_token,
                  Comment& out, std::string& error) {
    return create_comment_request("comment/create_comment", {{"createCommentParams", create_params}, {"commentText", text}},
                                  access_token, out, error);
}

bool post_reply(const std::string& video_id, const std::string& comment_id, const std::string& text,
                const std::string& access_token, Comment& out, std::string& error) {
    return create_comment_request("comment/create_comment_reply",
                                  {{"createReplyParams", create_params(video_id, comment_id)}, {"commentText", text}},
                                  access_token, out, error);
}

bool comment_action(const std::string& video_id, const std::string& comment_id, const std::string& action,
                    const std::string& access_token, std::string& error) {
    // Codes read from the WEB toolbar: 5 like, 4 dislike, field 7 undoes them. Never guess one: 6 DELETES the comment.
    int type = action == "like" || action == "unlike" ? 5 : action == "dislike" || action == "undislike" ? 4 : 0;
    bool undo = action == "unlike" || action == "undislike";
    if (type == 0 || video_id.empty() || comment_id.empty()) {
        error = "comment action '" + action + "' not supported";
        return false;
    }
    std::string act = comment_action_params(type, undo, video_id, comment_id);
    net::Response res =
        post_as_account_fn("comment/perform_comment_action", access_token, [&](yjson::MutDoc& md, yyjson_mut_val* body) {
            yyjson_mut_val* actions = md.arr();
            yyjson_mut_arr_append(actions, md.str_val(act));
            md.add_val(body, "actions", actions);
        });
    if (!res.ok()) {
        error = http_error("comment action", res);
        OLOG("yt: %s %s", error.c_str(), res.body.substr(0, 300).c_str());
        return false;
    }
    std::string body_preview = res.body.substr(0, 600);
    YDoc doc = yparse(res.body);
    bool done = false;
    if (yyjson_val* arr = yarr(doc.root(), "actionResults")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(arr);
        while (yyjson_val* a = yyjson_arr_iter_next(&it))
            done = done || (ysv(yyjson_is_obj(a) ? yyjson_obj_get(a, "status") : nullptr) == "STATUS_SUCCEEDED");
    }
    if (!done) {
        error = "comment action: refused";
        OLOG("yt: %s %s", error.c_str(), body_preview.c_str());
        return false;
    }
    return true;
}

bool account_info(const std::string& access_token, AccountInfo& out, std::string& error) {
    ClientDef def = client_def("browse", "");
    net::Request req;
    req.method = "POST";
    req.url = "https://www.youtube.com/youtubei/v1/account/accounts_list?prettyPrint=false";
    req.headers = client_headers(def, "");
    req.headers.emplace_back("Authorization", "Bearer " + access_token);
    req.body = dump_body(def);
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "accounts_list: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    YDoc doc = yparse(res.body);
    // accountItem {accountName, accountPhoto, channelHandle, isSelected}: the selected one, else the first.
    std::vector<yyjson_val*> items;
    std::function<void(yyjson_val*)> walk = [&](yyjson_val* j) {
        if (!j) return;
        if (yyjson_is_obj(j)) {
            yyjson_obj_iter it = yyjson_obj_iter_with(j);
            while (yyjson_val* kp = yyjson_obj_iter_next(&it)) {
                std::string_view k = ysv(kp);
                yyjson_val* v = yyjson_obj_iter_get_val(kp);
                if ((k == "accountItem" || k == "accountItemRenderer") && yyjson_is_obj(v))
                    items.push_back(v);
                else
                    walk(v);
            }
        } else if (yyjson_is_arr(j)) {
            yyjson_arr_iter it = yyjson_arr_iter_with(j);
            while (yyjson_val* e = yyjson_arr_iter_next(&it)) walk(e);
        }
    };
    walk(doc.root());
    yyjson_val* item = nullptr;
    for (yyjson_val* i : items)
        if (!item || ybool(i, "isSelected")) item = i;
    if (!item) {
        error = "accounts_list: no account";
        return false;
    }
    out.name = ytext(yobj(item, "accountName"));
    out.handle = ytext(yobj(item, "channelHandle"));
    out.photo = ythumb(yobj(item, "accountPhoto"));
    if (out.photo.compare(0, 2, "//") == 0) out.photo = "https:" + out.photo;
    return true;
}

}  // namespace omega::yt
