#include "omega/core.h"

#include <dirent.h>
#ifdef __linux__
#include <dlfcn.h>
#endif
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "net/http.h"
#include "player/player.h"
#include "util/log.h"
#include "util/no_destroy.h"
#include "util/remote_config.h"
#include "util/yjson.h"
#include "yt/auth.h"
#include "yt/innertube.h"
#include "yt/js_solver.h"
#include "yt/sponsorblock.h"
#include "yt/watch.h"

namespace {
constexpr const char* kVersion = OMEGA_VERSION;  // from the repo's VERSION file
// Samsung S85H: 4K OLED with a 4K-class decoder (NQ4 AI Gen2): never offer or pick 8K (4320p) formats.
constexpr int kPanelMaxHeight = 2160;
std::atomic<int> g_default_audio_delay_ms{0};
std::atomic<double> g_default_playback_rate{1.0};

// Bumped by omega_player_cancel_pending(): an omega_player_create_youtube started before it gives up.
std::atomic<uint64_t> g_player_create_gen{0};
std::atomic<uint64_t> g_auth_gen{0};

struct PendingCreatesState {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::shared_ptr<omega::net::CancelToken>> tokens;
};

PendingCreatesState& pending_creates() {
    static omega::NoDestroy<PendingCreatesState> s;
    return *s;
}

// Player clients whose streams googlevideo refused (403 with fresh URLs) are skipped for a while: the next
// video would otherwise burn the same refusal wait again before falling back.
struct RefusedClientsState {
    std::mutex mutex;
    std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> entries;
};

RefusedClientsState& refused_clients_state() {
    static omega::NoDestroy<RefusedClientsState> s;
    return *s;
}
constexpr auto kRefusedClientTtl = std::chrono::minutes(5);

std::vector<std::string> recent_refused_clients() {
    RefusedClientsState& st = refused_clients_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::string> active;
    for (auto it = st.entries.begin(); it != st.entries.end();) {
        if (now - it->second >= kRefusedClientTtl) {
            it = st.entries.erase(it);
        } else {
            active.push_back(it->first);
            ++it;
        }
    }
    return active;
}

void remember_refused_client(const std::string& name) {
    if (name.empty()) return;
    RefusedClientsState& st = refused_clients_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto now = std::chrono::steady_clock::now();
    for (auto& e : st.entries) {
        if (e.first == name) {
            e.second = now;
            return;
        }
    }
    st.entries.emplace_back(name, now);
}
}

struct omega_player {
    omega::Player impl;
    std::unique_ptr<omega::yt::WatchReporter> history;  // signed-in YouTube playback only
    std::string formats_json = "{\"available\":[]}";    // pre-serialized JSON for omega_player_formats
    explicit omega_player(omega::PlayerConfig cfg) : impl(std::move(cfg)) {}
    ~omega_player() {
        impl.stop();      // the decoder (and its audio) stops first, whatever the history thread is doing
        history.reset();  // then stop pinging
    }
};

const char* omega_version(void) { return kVersion; }

int omega_tls_info(char* buf, int buf_size) {
    if (!buf || buf_size <= 0) return 0;
    std::string info = omega::net::tls_info();
    size_t n = std::min(info.size(), static_cast<size_t>(buf_size - 1));
    if (n > 0) memcpy(buf, info.data(), n);
    buf[n] = '\0';
    return static_cast<int>(n);
}

void omega_log_init_udp(const char* host, int port) {
    omega::log::init_udp(host ? host : "", port);
    OLOG("omegacore %s: log sink %s:%d", kVersion, host ? host : "-", port);
}

void omega_log_line(const char* text) {
    OLOG("app: %s", text ? text : "");
}

int omega_log_tail(char* buf, int buf_size, int max_lines) {
    if (!buf || buf_size <= 0) return 0;
    std::string joined;
    for (const auto& line : omega::log::tail(max_lines > 0 ? static_cast<size_t>(max_lines) : 0)) {
        joined += line;
        joined += '\n';
    }
    size_t n = std::min(joined.size(), static_cast<size_t>(buf_size - 1));
    memcpy(buf, joined.data(), n);
    buf[n] = '\0';
    return static_cast<int>(n);
}

#ifdef __linux__
namespace {

struct WlInterface {
    const char* name;
    int version;
    int method_count;
    const void* methods;
    int event_count;
    const void* events;
};

struct WlOutputInfo {
    uint32_t name = 0;
    void* proxy = nullptr;
    int32_t x = 0, y = 0, phys_w = 0, phys_h = 0, subpixel = 0, transform = 0, scale = 1;
    std::string make, model;
    struct Mode {
        uint32_t flags = 0;
        int32_t w = 0, h = 0, refresh_mhz = 0;
    };
    std::vector<Mode> modes;
};

struct WlRegistryListener {
    void (*global)(void* data, void* registry, uint32_t name, const char* interface, uint32_t version);
    void (*global_remove)(void* data, void* registry, uint32_t name);
};

struct WlOutputListener {
    void (*geometry)(void* data, void* output, int32_t x, int32_t y, int32_t phys_w, int32_t phys_h,
                     int32_t subpixel, const char* make, const char* model, int32_t transform);
    void (*mode)(void* data, void* output, uint32_t flags, int32_t w, int32_t h, int32_t refresh);
    void (*done)(void* data, void* output);
    void (*scale)(void* data, void* output, int32_t factor);
    void (*name)(void* data, void* output, const char* name);
    void (*description)(void* data, void* output, const char* description);
};

struct WlProbeCtx {
    using BindFn = void* (*)(void*, uint32_t, const WlInterface*, uint32_t, ...);
    using AddListenerFn = int (*)(void*, void (**)(void), void*);
    BindFn bind_fn = nullptr;
    AddListenerFn add_listener = nullptr;
    const WlInterface* output_iface = nullptr;
    std::string globals;
    std::vector<std::unique_ptr<WlOutputInfo>> outputs;
};

void on_wl_output_geometry(void* data, void*, int32_t x, int32_t y, int32_t phys_w, int32_t phys_h,
                           int32_t subpixel, const char* make, const char* model, int32_t transform) {
    auto* o = static_cast<WlOutputInfo*>(data);
    o->x = x;
    o->y = y;
    o->phys_w = phys_w;
    o->phys_h = phys_h;
    o->subpixel = subpixel;
    o->transform = transform;
    if (make) o->make = make;
    if (model) o->model = model;
}

void on_wl_output_mode(void* data, void*, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    auto* o = static_cast<WlOutputInfo*>(data);
    o->modes.push_back({flags, w, h, refresh});
}

void on_wl_output_done(void*, void*) {}

void on_wl_output_scale(void* data, void*, int32_t factor) {
    static_cast<WlOutputInfo*>(data)->scale = factor;
}

void on_wl_output_name(void*, void*, const char*) {}
void on_wl_output_desc(void*, void*, const char*) {}

const WlOutputListener kWlOutputListener = {
    &on_wl_output_geometry,
    &on_wl_output_mode,
    &on_wl_output_done,
    &on_wl_output_scale,
    &on_wl_output_name,
    &on_wl_output_desc,
};

bool is_interesting_wl_global(const char* iface) {
    if (!iface) return false;
    return strstr(iface, "output") != nullptr || strstr(iface, "present") != nullptr ||
           strstr(iface, "tizen") != nullptr || strstr(iface, "compositor") != nullptr ||
           strstr(iface, "dmabuf") != nullptr || strstr(iface, "tbm") != nullptr ||
           strstr(iface, "drm") != nullptr || strstr(iface, "refresh") != nullptr ||
           strstr(iface, "frame") != nullptr || strstr(iface, "policy") != nullptr;
}

void on_wl_global(void* data, void* registry, uint32_t name, const char* interface, uint32_t version) {
    auto* ctx = static_cast<WlProbeCtx*>(data);
    if (is_interesting_wl_global(interface)) {
        if (!ctx->globals.empty()) ctx->globals += ' ';
        ctx->globals += interface;
        ctx->globals += 'v';
        ctx->globals += std::to_string(version);
    }
    if (interface && strcmp(interface, "wl_output") == 0 && ctx->bind_fn && ctx->add_listener && ctx->output_iface) {
        const uint32_t bind_ver = std::min<uint32_t>(version, 2u);
        void* proxy = ctx->bind_fn(registry, 0u /* WL_REGISTRY_BIND */, ctx->output_iface, bind_ver, name,
                                   ctx->output_iface->name, bind_ver, static_cast<void*>(nullptr));
        if (proxy) {
            auto info = std::make_unique<WlOutputInfo>();
            info->name = name;
            info->proxy = proxy;
            ctx->add_listener(proxy, reinterpret_cast<void (**)(void)>(const_cast<WlOutputListener*>(&kWlOutputListener)),
                              info.get());
            ctx->outputs.push_back(std::move(info));
        }
    }
}

void on_wl_global_remove(void*, void*, uint32_t) {}

const WlRegistryListener kWlRegistryListener = {
    &on_wl_global,
    &on_wl_global_remove,
};

void probe_drm_sysfs() {
    DIR* dir = opendir("/sys/class/drm");
    if (!dir) {
        OLOG("ui probe: /sys/class/drm unreadable");
        return;
    }
    std::string summary;
    while (dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        std::string base = std::string("/sys/class/drm/") + ent->d_name;
        FILE* sf = fopen((base + "/status").c_str(), "r");
        if (!sf) continue;
        char st[64]{};
        if (fgets(st, sizeof(st), sf)) {
            st[strcspn(st, "\r\n")] = '\0';
        }
        fclose(sf);
        if (strcmp(st, "connected") != 0) continue;
        std::string modes;
        if (FILE* mf = fopen((base + "/modes").c_str(), "r")) {
            char line[64]{};
            int count = 0;
            while (count < 8 && fgets(line, sizeof(line), mf)) {
                line[strcspn(line, "\r\n")] = '\0';
                if (!line[0]) continue;
                if (!modes.empty()) modes += ',';
                modes += line;
                ++count;
            }
            fclose(mf);
        }
        if (!summary.empty()) summary += "; ";
        summary += ent->d_name;
        summary += '=';
        summary += modes.empty() ? st : modes;
    }
    closedir(dir);
    OLOG("ui probe: drm=%s", summary.empty() ? "none" : summary.c_str());
}

void probe_loaded_gfx_libs() {
    static const char* kLibs[] = {
        "libdali2-adaptor.so", "libdali2-adaptor.so.2", "libdali2-core.so",
        "libdali2-core.so.2",  "libecore_wl2.so.1",     "libwayland-client.so.0",
        "libEGL.so.1",         "libGLESv2.so.2",
    };
    std::string loaded;
    for (const char* name : kLibs) {
        void* h = dlopen(name, RTLD_LAZY | RTLD_NOLOAD | RTLD_LOCAL);
        if (h) {
            if (!loaded.empty()) loaded += ' ';
            loaded += name;
            dlclose(h);
        }
    }
    OLOG("ui probe: gfx_libs=%s", loaded.empty() ? "none" : loaded.c_str());
}

}  // namespace
#endif

void omega_ui_probe(void) {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
#ifdef __linux__
    probe_loaded_gfx_libs();
    probe_drm_sysfs();

    void* wl = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!wl) {
        OLOG("ui probe: libwayland-client.so.0 dlopen failed: %s", dlerror());
        return;
    }
    using ConnectFn = void* (*)(const char*);
    using DisconnectFn = void (*)(void*);
    using RoundtripFn = int (*)(void*);
    using MarshalCtorFn = void* (*)(void*, uint32_t, const WlInterface*, ...);
    using ProxyDestroyFn = void (*)(void*);

    auto wl_connect = reinterpret_cast<ConnectFn>(dlsym(wl, "wl_display_connect"));
    auto wl_disconnect = reinterpret_cast<DisconnectFn>(dlsym(wl, "wl_display_disconnect"));
    auto wl_roundtrip = reinterpret_cast<RoundtripFn>(dlsym(wl, "wl_display_roundtrip"));
    auto wl_ctor = reinterpret_cast<MarshalCtorFn>(dlsym(wl, "wl_proxy_marshal_constructor"));
    auto wl_ctor_v = reinterpret_cast<WlProbeCtx::BindFn>(dlsym(wl, "wl_proxy_marshal_constructor_versioned"));
    auto wl_add_listener = reinterpret_cast<WlProbeCtx::AddListenerFn>(dlsym(wl, "wl_proxy_add_listener"));
    auto wl_proxy_destroy = reinterpret_cast<ProxyDestroyFn>(dlsym(wl, "wl_proxy_destroy"));
    auto wl_reg_iface = reinterpret_cast<const WlInterface*>(dlsym(wl, "wl_registry_interface"));
    auto wl_out_iface = reinterpret_cast<const WlInterface*>(dlsym(wl, "wl_output_interface"));

    if (!wl_connect || !wl_disconnect || !wl_roundtrip || !wl_ctor || !wl_ctor_v || !wl_add_listener ||
        !wl_proxy_destroy || !wl_reg_iface || !wl_out_iface) {
        OLOG("ui probe: libwayland-client missing expected symbols");
        dlclose(wl);
        return;
    }

    void* disp = wl_connect(nullptr);
    if (!disp) {
        OLOG("ui probe: wl_display_connect(NULL) failed (WAYLAND_DISPLAY=%s)",
             getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "unset");
        dlclose(wl);
        return;
    }

    void* reg = wl_ctor(disp, 1u /* WL_DISPLAY_GET_REGISTRY */, wl_reg_iface, static_cast<void*>(nullptr));
    if (reg) {
        WlProbeCtx ctx;
        ctx.bind_fn = wl_ctor_v;
        ctx.add_listener = wl_add_listener;
        ctx.output_iface = wl_out_iface;
        wl_add_listener(reg, reinterpret_cast<void (**)(void)>(const_cast<WlRegistryListener*>(&kWlRegistryListener)),
                        &ctx);
        wl_roundtrip(disp);  // discover globals & bind wl_output(s)
        wl_roundtrip(disp);  // receive wl_output geometry/mode/scale events

        OLOG("ui probe: wl_globals=%s", ctx.globals.empty() ? "none" : ctx.globals.c_str());
        if (ctx.outputs.empty()) {
            OLOG("ui probe: wl_outputs=0");
        }
        for (size_t i = 0; i < ctx.outputs.size(); ++i) {
            const auto& o = *ctx.outputs[i];
            OLOG("ui probe: wl_output#%zu id=%u pos=%d,%d phys=%dx%dmm scale=%d transform=%d make=%s model=%s",
                 i, o.name, o.x, o.y, o.phys_w, o.phys_h, o.scale, o.transform,
                 o.make.empty() ? "-" : o.make.c_str(), o.model.empty() ? "-" : o.model.c_str());
            for (const auto& m : o.modes) {
                const double hz = (m.refresh_mhz > 0 && m.refresh_mhz < 1000) ? static_cast<double>(m.refresh_mhz)
                                                                              : (m.refresh_mhz / 1000.0);
                OLOG("ui probe: wl_output#%zu mode=%dx%d refresh=%.2fHz (raw=%d) flags=0x%x%s%s", i, m.w, m.h, hz,
                     m.refresh_mhz, m.flags, (m.flags & 1u) ? " current" : "", (m.flags & 2u) ? " preferred" : "");
            }
            if (o.proxy) wl_proxy_destroy(o.proxy);
        }
        wl_proxy_destroy(reg);
    } else {
        OLOG("ui probe: wl_display_get_registry failed");
    }
    wl_disconnect(disp);
    dlclose(wl);
#else
    OLOG("ui probe: non-linux host");
#endif
}

namespace {

omega_player* start_youtube(void* window, int width, int height, omega::yt::Client& client,
                            const omega::yt::VideoInfo& info, const omega::yt::Format* video,
                            const omega::yt::Format* audio, int64_t start_ms,
                            const std::vector<std::string>& skipped_clients, bool& stream_refused,
                            std::string& start_error, const std::function<bool()>& cancel_check) {
    stream_refused = false;
    start_error.clear();
    OLOG("youtube: video itag %d %dx%d@%d %s %lld kb/s, audio itag %d %s %d Hz", video->itag, video->width,
         video->height, video->fps, video->codecs.c_str(), static_cast<long long>(video->bitrate / 1000), audio->itag,
         audio->codecs.c_str(), audio->audio_sample_rate);

    omega::PlayerConfig cfg;
    cfg.window = window;
    cfg.width = width;
    cfg.height = height;
    cfg.video_url = video->url;
    cfg.audio_url = audio->url;
    // Stream requests carry the User-Agent of the client that resolved them (primary or fallback).
    cfg.stream_headers = info.user_agent.empty() ? client.stream_headers()
                                                 : omega::net::Headers{{"User-Agent", info.user_agent}};
    cfg.fps = video->fps > 0 ? video->fps : 30;
    cfg.video_width = video->width;
    cfg.video_height = video->height;
    // Provision at least 4K UHD decoder/scaler headroom so 1080p streams allocate the UHD tier.
    cfg.max_width = std::max(video->width, 3840);
    cfg.max_height = std::max(video->height, 2160);
    cfg.audio_bitrate = audio->bitrate > 0 ? audio->bitrate : 128000;
    cfg.has_audio_loudness = info.has_audio_loudness;
    cfg.audio_loudness_db = info.audio_loudness_db;
    cfg.audio_delay_ms = g_default_audio_delay_ms.load();
    cfg.duration_ms = info.length_s * 1000;
    cfg.live = info.is_live;
    cfg.start_ms = info.is_live ? 0 : start_ms;
    cfg.is_hdr = (video->hdr_mode != omega::yt::HdrMode::None);
    cfg.hdr_mode = (video->hdr_mode == omega::yt::HdrMode::HLG) ? 2 : (cfg.is_hdr ? 1 : 0);
    cfg.refusal_budget_ms = (info.used_auth || info.deciphered) ? 5000 : 1500;
    // Expired URLs (403/410): ask InnerTube again and keep the same formats (and audio language).
    std::string id = info.id, audio_track = audio->audio_track_id, client_name = info.client;
    int video_itag = video->itag, audio_itag = audio->itag;
    bool used_auth = info.used_auth;
    cfg.refresh_urls = [id, video_itag, audio_itag, audio_track, client_name, used_auth,
                        skipped_clients](std::string& v, std::string& a) {
        omega::yt::Client fresh_client;
        for (const auto& name : skipped_clients) fresh_client.skip_client(name);
        omega::yt::VideoInfo fresh;
        std::string err;
        bool ok = false;
        if (!client_name.empty() &&
            std::find(skipped_clients.begin(), skipped_clients.end(), client_name) == skipped_clients.end()) {
            ok = fresh_client.player(id, fresh, err, client_name, used_auth);
        }
        if (!ok) ok = fresh_client.player(id, fresh, err, "", used_auth);
        if (!ok) {
            OLOG("refresh %s: %s", id.c_str(), err.c_str());
            return false;
        }
        for (const auto& f : fresh.formats) {
            if (f.itag == video_itag) v = f.url;
            if (f.itag == audio_itag && f.audio_track_id == audio_track) a = f.url;
        }
        return !v.empty() && !a.empty();
    };
    cfg.app_id = "org.forgetube.app";
    cfg.app_version = kVersion;
    cfg.app_runtitle = "YouTube";
    cfg.playback_rate = info.is_live ? 1.0 : g_default_playback_rate.load(std::memory_order_relaxed);
    cfg.cancel_check = cancel_check;
    auto* p = new omega_player(std::move(cfg));
    if (!p->impl.start()) {
        start_error = p->impl.error();
        OLOG("player start failed: %s", start_error.c_str());
        stream_refused = p->impl.stream_refused();
        delete p;
        return nullptr;
    }
    if (omega::yt::shared_auth().signed_in() && !info.is_live) {
        omega::Player* player = &p->impl;
        omega::yt::TrackingUrls pre_track;
        if (info.used_auth && !info.tracking_playback.empty()) {
            pre_track.playback = info.tracking_playback;
            pre_track.watchtime = info.tracking_watchtime;
            pre_track.client_name = info.client;
            pre_track.client_version = info.client_version;
            pre_track.user_agent = info.user_agent;
        }
        p->history = std::make_unique<omega::yt::WatchReporter>(
            id, info.length_s * 1000,
            [player] {
                omega::PlayerStats s = player->stats();
                return s.state == 3 ? s.position_ms : int64_t(-1);  // only while PLAYING
            },
            std::move(pre_track));
    }
    return p;
}

}  // namespace

namespace {

// Why the last omega_player_create_youtube failed (omega_player_last_error).
struct PlayErrorState {
    std::mutex mutex;
    std::string err_json = "{}";
};

PlayErrorState& play_error_state() {
    static omega::NoDestroy<PlayErrorState> s;
    return *s;
}

void set_play_error(const std::string& kind, const std::string& status, const std::string& reason,
                    const std::string& detail) {
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.set_root(r);
    md.add_str(r, "kind", kind);
    md.add_str(r, "status", status);
    md.add_str(r, "reason", reason);
    md.add_str(r, "detail", detail);
    md.add_bool(r, "signedIn", omega::yt::shared_auth().signed_in());
    std::string serialized = md.dump();
    PlayErrorState& st = play_error_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.err_json = std::move(serialized);
}

// YouTube's playabilityStatus (or HTTP refusal) -> the app's error kinds.
std::string refusal_kind(const std::string& status) {
    if (status == "LOGIN_REQUIRED") return "login";
    if (status.rfind("AGE_", 0) == 0 || status == "CONTENT_CHECK_REQUIRED") return "age";
    if (status == "LIVE_STREAM_OFFLINE") return "upcoming";
    if (status == "UNPLAYABLE") return "unplayable";
    if (status == "ERROR") return "unavailable";
    if (status == "HTTP_429") return "rate_limited";
    if (status.rfind("HTTP_", 0) == 0) return "http";
    if (status == "NETWORK") return "network";
    return "other";
}

// Audio languages of a multi-track video, original track first, then remaining tracks in YouTube's order.
yyjson_mut_val* audio_tracks_json(omega::yjson::MutDoc& md, const omega::yt::VideoInfo& info) {
    struct TrackEntry {
        std::string id;
        std::string name;
        bool original = false;
        bool auto_dubbed = false;
        bool descriptive = false;
    };
    std::vector<TrackEntry> entries;
    for (const auto& f : info.formats) {
        if (!omega::yt::is_playable_audio(info, f) || f.audio_track_id.empty()) continue;
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&](const TrackEntry& e) { return e.id == f.audio_track_id; });
        if (it == entries.end()) {
            entries.push_back({f.audio_track_id, f.audio_track_name, f.audio_original,
                               f.audio_auto_dubbed, f.audio_descriptive});
        } else {
            if (it->name.empty() && !f.audio_track_name.empty()) it->name = f.audio_track_name;
            it->original = it->original || f.audio_original;
            it->auto_dubbed = it->auto_dubbed || f.audio_auto_dubbed;
            it->descriptive = it->descriptive || f.audio_descriptive;
        }
    }
    std::stable_partition(entries.begin(), entries.end(), [](const TrackEntry& e) { return e.original; });
    yyjson_mut_val* tracks = md.arr();
    for (const auto& t : entries) {
        yyjson_mut_val* item = md.obj();
        md.add_str(item, "id", t.id);
        md.add_str(item, "name", t.name);
        md.add_bool(item, "default", t.original);
        md.add_bool(item, "original", t.original);
        md.add_bool(item, "autoDubbed", t.auto_dubbed);
        md.add_bool(item, "descriptive", t.descriptive);
        yyjson_mut_arr_append(tracks, item);
    }
    return tracks;
}

struct PreloadedVideo {
    std::string video_id;
    omega::yt::VideoInfo info;
    uint64_t auth_gen = 0;
    std::chrono::steady_clock::time_point ts;
    std::string in_flight;  // video id being resolved by omega_yt_preload right now
};
struct PreloadState {
    std::mutex mutex;
    std::condition_variable cv;
    PreloadedVideo entry;
};

PreloadState& preload_state() {
    static omega::NoDestroy<PreloadState> s;
    return *s;
}
constexpr auto kPreloadTtl = std::chrono::seconds(45);

void clear_preload() {
    PreloadState& st = preload_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.entry.info = omega::yt::VideoInfo{};
    st.entry.video_id.clear();
}

}  // namespace

void omega_yt_preload(const char* video_id) {
    if (!video_id || !*video_id) return;
    std::string vid(video_id);
    const uint64_t auth_gen = g_auth_gen.load(std::memory_order_acquire);
    PreloadState& st = preload_state();
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.entry.in_flight == vid) return;
        if (st.entry.video_id == vid && st.entry.auth_gen == auth_gen && !st.entry.info.formats.empty() &&
            std::chrono::steady_clock::now() - st.entry.ts < kPreloadTtl) {
            return;
        }
        st.entry.in_flight = vid;
    }
    bool ok = false;
    {
        omega::yt::Client client;
        for (const auto& name : recent_refused_clients()) client.skip_client(name);
        omega::yt::VideoInfo info;
        std::string error;
        ok = client.player(vid, info, error) && !info.formats.empty();
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            if (st.entry.in_flight == vid) st.entry.in_flight.clear();
            if (ok && g_auth_gen.load(std::memory_order_acquire) == auth_gen) {
                st.entry.video_id = vid;
                st.entry.info = std::move(info);
                st.entry.auth_gen = auth_gen;
                st.entry.ts = std::chrono::steady_clock::now();
                OLOG("youtube %s: preloaded (%zu formats)", vid.c_str(), st.entry.info.formats.size());
            }
        }
    }
    st.cv.notify_all();
}

omega_player* omega_player_create_youtube(void* window, int width, int height, const char* video_id,
                                          int max_height, const char* codecs, int64_t start_ms,
                                          const char* audio_track) {
    const uint64_t create_gen = g_player_create_gen.load(std::memory_order_acquire);
    auto cancel_tok = std::make_shared<omega::net::CancelToken>();
    {
        PendingCreatesState& pc = pending_creates();
        std::lock_guard<std::mutex> lock(pc.mutex);
        pc.tokens.push_back(cancel_tok);
    }
    struct PendingGuard {
        std::shared_ptr<omega::net::CancelToken> tok;
        ~PendingGuard() {
            bool empty = false;
            {
                PendingCreatesState& pc = pending_creates();
                std::lock_guard<std::mutex> lock(pc.mutex);
                auto& v = pc.tokens;
                v.erase(std::remove(v.begin(), v.end(), tok), v.end());
                empty = v.empty();
            }
            if (empty) pending_creates().cv.notify_all();
        }
    } pending_guard{cancel_tok};
    omega::net::CancelScope cancel_scope(cancel_tok.get());

    const std::function<bool()> is_cancelled = [create_gen] {
        return g_player_create_gen.load(std::memory_order_acquire) != create_gen;
    };
    if (is_cancelled()) cancel_tok->abort();
    auto return_cancelled = []() -> omega_player* {
        set_play_error("cancelled", "CANCELLED", "", "cancelled");
        return nullptr;
    };

    omega::yt::Client client;
    omega::yt::VideoInfo info;
    std::string error;
    std::string vid = video_id ? video_id : "";
    // Clients that were refused recently go straight to the back of the line (see remember_refused_client).
    std::vector<std::string> skipped_clients = recent_refused_clients();
    for (const auto& name : skipped_clients) client.skip_client(name);
    bool used_preload = false;
    if (!vid.empty()) {
        PreloadState& st = preload_state();
        const uint64_t auth_gen = g_auth_gen.load(std::memory_order_acquire);
        std::unique_lock<std::mutex> lock(st.mutex);
        // A preload of this very video still resolving: wait for it instead of resolving it twice, or abort on cancel.
        st.cv.wait_for(lock, std::chrono::seconds(4),
                       [&] { return st.entry.in_flight != vid || is_cancelled(); });
        if (!is_cancelled() && st.entry.video_id == vid && st.entry.auth_gen == auth_gen &&
            !st.entry.info.formats.empty() && std::chrono::steady_clock::now() - st.entry.ts < kPreloadTtl) {
            info = std::move(st.entry.info);
            used_preload = true;
        }
        // Single use; a stale entry for another video is dropped too.
        st.entry.info = omega::yt::VideoInfo{};
        st.entry.video_id.clear();
    }
    if (is_cancelled()) return return_cancelled();
    if (used_preload) {
        OLOG("youtube %s: using preloaded VideoInfo (%zu formats)", vid.c_str(), info.formats.size());
    } else if (!client.player(vid, info, error)) {
        bool recovered = false;
        if (!skipped_clients.empty() && !is_cancelled()) {
            // Every client that was not refused recently failed: the cooldown must never lock playback out.
            OLOG("youtube %s: retrying with every player client", video_id ? video_id : "-");
            omega::yt::Client fresh;
            std::string fresh_error;
            if (fresh.player(vid, info, fresh_error)) {
                recovered = true;
                skipped_clients.clear();
            } else {
                error = fresh_error;
            }
        }
        if (is_cancelled()) return return_cancelled();
        if (!recovered) {
            OLOG("youtube %s: %s", video_id ? video_id : "-", error.c_str());
            const omega::yt::Client::Refusal& r = client.refusal();
            set_play_error(refusal_kind(r.status), r.status, r.reason, error);
            return nullptr;
        }
    }
    if (is_cancelled()) return return_cancelled();
    std::vector<std::string> prefs = omega::yt::parse_codec_list(codecs && *codecs ? codecs : "av01,vp9,avc1");
    // Clients whose streams googlevideo refused (403 even with fresh URLs: our IP flagged as a bot) are kept in
    // skipped_clients (seeded above from the recent refusals).
    for (;;) {
        std::vector<const omega::yt::Format*> videos =
            omega::yt::rank_videos(info, std::min(max_height > 0 ? max_height : 1080, kPanelMaxHeight), prefs);
        std::vector<const omega::yt::Format*> audios = omega::yt::rank_audios(info, audio_track ? audio_track : "");
        if (videos.empty() || audios.empty()) {
            OLOG("youtube %s: no playable video (%s) / audio format", video_id, codecs ? codecs : "-");
            set_play_error("formats", "", "", videos.empty() ? "no video format for " + std::string(codecs ? codecs : "-")
                                                              : "no audio format");
            return nullptr;
        }
        const omega::yt::Format* audio = audios.front();
        const omega::yt::Format* fallback_aac = nullptr;
        for (const omega::yt::Format* a : audios) {
            if (a->codecs.compare(0, 4, "mp4a") == 0) {
                fallback_aac = a;
                break;
            }
        }
        // A codec the TV refuses (ESPlayer rejects its stream info) is dropped and the next best format tried.
        std::vector<std::string> refused;
        bool stream_refused = false;
        std::string last_start_error;
        for (const omega::yt::Format* video : videos) {
            if (is_cancelled()) return nullptr;
            if (std::find(refused.begin(), refused.end(), video->video_codec()) != refused.end()) continue;
            omega_player* p = start_youtube(window, width, height, client, info, video, audio, start_ms,
                                            skipped_clients, stream_refused, last_start_error, is_cancelled);
            if (!p && !stream_refused && audio->codecs == "opus" && fallback_aac && !is_cancelled()) {
                // If the TV refused Opus audio rather than the video codec, retry with AAC.
                if (last_start_error.find("audio Opus") != std::string::npos) {
                    audio = fallback_aac;
                    p = start_youtube(window, width, height, client, info, video, audio, start_ms,
                                      skipped_clients, stream_refused, last_start_error, is_cancelled);
                }
            }
            if (!p && is_cancelled()) return nullptr;  // not a codec problem: nobody wants this player any more
            if (p && is_cancelled()) {
                delete p;
                return nullptr;
            }
            if (p) {
                // What the quality panel offers: the format each height cap would pick (codecs the TV refused aside).
                omega::yjson::MutDoc md;
                yyjson_mut_val* formats = md.obj();
                md.set_root(formats);
                auto entry = [&](const omega::yt::Format* f) {
                    yyjson_mut_val* o = md.obj();
                    md.add_int(o, "width", f->width);
                    md.add_int(o, "height", f->height);
                    md.add_int(o, "fps", f->fps);
                    md.add_str(o, "codec", f->video_codec());
                    md.add_int(o, "bitrate", f->bitrate);
                    md.add_bool(o, "hdr", f->hdr_mode != omega::yt::HdrMode::None);
                    md.add_str(o, "hdr_mode",
                               f->hdr_mode == omega::yt::HdrMode::HDR10
                                   ? "HDR10"
                                   : (f->hdr_mode == omega::yt::HdrMode::HLG ? "HLG" : "None"));
                    return o;
                };
                yyjson_mut_val* available = md.arr();
                int last_height = -1;
                for (const omega::yt::Format* f : omega::yt::rank_videos(info, kPanelMaxHeight, prefs)) {
                    if (f->height == last_height ||
                        std::find(refused.begin(), refused.end(), f->video_codec()) != refused.end())
                        continue;
                    last_height = f->height;
                    yyjson_mut_arr_append(available, entry(f));
                }
                const auto& vi = p->impl.video_info();
                yyjson_mut_val* current_entry = entry(video);
                if (vi.fps_num > 0 && vi.fps_den > 0) {
                    md.add_uint(current_entry, "fpsNum", vi.fps_num);
                    md.add_uint(current_entry, "fpsDen", vi.fps_den);
                }
                md.add_val(formats, "current", current_entry);
                md.add_val(formats, "available", available);
                md.add_bool(formats, "live", info.is_live);
                md.add_str(formats, "client", info.client);
                md.add_str(formats, "container", vi.container == omega::media::Container::WebM ? "webm" : "mp4");
                const bool eff_hdr = vi.has_hdr || video->hdr_mode != omega::yt::HdrMode::None;
                const uint32_t eff_bits =
                    (eff_hdr && vi.bits_per_channel < 10) ? 10u : (vi.bits_per_channel ? vi.bits_per_channel : 8u);
                md.add_uint(formats, "colorPrimaries", vi.color_primaries);
                md.add_uint(formats, "colorTransfer", vi.transfer_characteristics);
                md.add_uint(formats, "colorBits", eff_bits);
                md.add_uint(formats, "colorRange", vi.color_range);
                md.add_bool(formats, "containerHdr", vi.has_hdr);
                md.add_str(formats, "title", info.title);
                md.add_str(formats, "description", info.description);
                md.add_str(formats, "views", info.views);
                md.add_str(formats, "channelId", info.channel_id);
                md.add_str(formats, "audioTrack", audio->audio_track_id);
                md.add_str(formats, "audioCodec", audio ? audio->codecs : "");
                md.add_int(formats, "audioBitrate", audio ? audio->bitrate : 0);
                md.add_val(formats, "audioTracks", audio_tracks_json(md, info));
                yyjson_mut_val* captions = md.arr();
                for (const auto& c : info.captions) {
                    yyjson_mut_val* co = md.obj();
                    md.add_str(co, "url", c.url);
                    md.add_str(co, "lang", c.lang);
                    md.add_str(co, "name", c.name);
                    md.add_bool(co, "auto", c.automatic);
                    md.add_bool(co, "translatable", c.translatable);
                    yyjson_mut_arr_append(captions, co);
                }
                yyjson_mut_val* translations = md.arr();
                for (const auto& t : info.translations) {
                    yyjson_mut_val* to = md.obj();
                    md.add_str(to, "code", t.first);
                    md.add_str(to, "name", t.second);
                    yyjson_mut_arr_append(translations, to);
                }
                md.add_val(formats, "captions", captions);
                md.add_val(formats, "translations", translations);
                p->formats_json = md.dump();
                return p;
            }
            if (stream_refused) break;  // not the codec: the other formats of this client would be refused too
            refused.push_back(video->video_codec());
        }
        if (!stream_refused) {
            set_play_error("player", "", "", last_start_error);
            return nullptr;
        }
        OLOG("youtube %s: streams refused for %s, trying another player client", video_id, info.client.c_str());
        const std::string refused_client = info.client;
        skipped_clients.push_back(refused_client);
        client.skip_client(refused_client);
        if (is_cancelled()) return nullptr;
        if (!client.player(video_id, info, error)) {
            OLOG("youtube %s: %s", video_id, error.c_str());
            std::string refused_list;
            for (size_t i = 0; i < skipped_clients.size(); ++i) {
                if (i > 0) refused_list += ", ";
                refused_list += skipped_clients[i];
            }
            std::string detail = "Streams refused (403/410) for: " + refused_list;
            if (!error.empty()) detail += " | Fallback: " + error;
            // Shown like a bot check: same cause (flagged IP), same advice.
            set_play_error("login", "STREAM_REFUSED", "", detail);
            return nullptr;
        }
        remember_refused_client(refused_client);
    }
}

void omega_player_toggle_pause(omega_player* p) {
    if (p) p->impl.toggle_pause();
}

int omega_player_seek(omega_player* p, int64_t position_ms) { return p && p->impl.seek(position_ms) ? 0 : -1; }

int omega_player_set_rate(omega_player* p, double rate) { return p && p->impl.set_rate(rate) ? 0 : -1; }

void omega_set_default_audio_delay(int delay_ms) { g_default_audio_delay_ms = delay_ms; }

void omega_set_default_playback_rate(double rate) {
    g_default_playback_rate.store(rate > 0.0 ? rate : 1.0, std::memory_order_relaxed);
}

void omega_player_cancel_pending(void) {
    g_player_create_gen.fetch_add(1, std::memory_order_acq_rel);
    std::vector<std::shared_ptr<omega::net::CancelToken>> tokens;
    {
        PendingCreatesState& pc = pending_creates();
        std::lock_guard<std::mutex> lock(pc.mutex);
        tokens = pc.tokens;
    }
    for (const auto& t : tokens) {
        if (t) t->abort();
    }
    preload_state().cv.notify_all();
}

void omega_yt_prewarm_decipher(void) {
    // Yield while any video open is actively resolving/preparing so prewarm doesn't compete for CPU/TLS.
    {
        PendingCreatesState& pc = pending_creates();
        std::unique_lock<std::mutex> lock(pc.mutex);
        pc.cv.wait_for(lock, std::chrono::seconds(15), [&] { return pc.tokens.empty(); });
        if (!pc.tokens.empty()) return;
    }
    std::string error;
    omega::yt::shared_decipher().ensure(error);
    if (!error.empty()) OLOG("decipher prewarm: %s", error.c_str());
}

void omega_yt_prewarm_visitor(void) {
    std::string error;
    omega::yt::Client client;
    client.warm_visitor(error);
}

namespace {
thread_local std::vector<std::unique_ptr<omega::net::CancelScope>> g_cancel_scopes;
}

void* omega_cancel_create(void) {
    return new (std::nothrow) std::shared_ptr<omega::net::CancelToken>(std::make_shared<omega::net::CancelToken>());
}

void omega_cancel_trigger(void* token) {
    if (!token) return;
    auto* sp = static_cast<std::shared_ptr<omega::net::CancelToken>*>(token);
    if (*sp) (*sp)->abort();
}

void omega_cancel_destroy(void* token) {
    delete static_cast<std::shared_ptr<omega::net::CancelToken>*>(token);
}

void omega_cancel_enter(void* token) {
    if (!token) return;
    auto* sp = static_cast<std::shared_ptr<omega::net::CancelToken>*>(token);
    if (*sp) g_cancel_scopes.push_back(std::make_unique<omega::net::CancelScope>(sp->get()));
}

void omega_cancel_leave(void) {
    if (!g_cancel_scopes.empty()) g_cancel_scopes.pop_back();
}

void omega_player_set_audio_delay(omega_player* p, int delay_ms) {
    if (p) p->impl.set_audio_delay_ms(delay_ms);
}

int omega_bt_audio_delay_ms(void) { return omega::esp::query_bt_audio_delay_ms(); }

void omega_player_get_stats(omega_player* p, omega_player_stats* out) {
    if (!p || !out) return;
    omega::PlayerStats s = p->impl.stats();
    out->state = s.state;
    out->eos = s.eos;
    out->position_ms = s.position_ms;
    out->video_queued_ms = s.video_queued_ms;
    out->audio_queued_ms = s.audio_queued_ms;
    out->video_submitted_ms = s.video_submitted_ms;
    out->audio_submitted_ms = s.audio_submitted_ms;
    out->stalls = s.stalls;
    out->errors = s.errors;
    out->duration_ms = s.duration_ms;
    out->reconnecting = s.reconnecting;
    out->dropped_frames = s.dropped_frames;
    out->dsp_bits = s.dsp_bits;
    out->dsp_hf = s.dsp_hf;
    out->video_bitrate_kbps = s.video_bitrate_kbps;
}

void omega_player_stop(omega_player* p) {
    if (p) p->impl.stop();
}

void omega_player_destroy(omega_player* p) { delete p; }

namespace {
char* to_c_string(std::string_view s) {
    char* out = static_cast<char*>(malloc(s.size() + 1));
    if (!out) return nullptr;
    if (!s.empty()) memcpy(out, s.data(), s.size());
    out[s.size()] = '\0';
    return out;
}

char* json_ok() { return to_c_string("{\"ok\":true}"); }

char* json_error(std::string_view msg) {
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_str(r, "error", msg);
    return md.dump_malloc(r);
}
}  // namespace

char* omega_player_last_error(void) {
    PlayErrorState& st = play_error_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    return to_c_string(st.err_json);
}

char* omega_player_formats(omega_player* p) {
    static constexpr std::string_view kEmpty = "{\"available\":[]}";
    return to_c_string(p ? std::string_view(p->formats_json) : kEmpty);
}

namespace {

// Single-allocation little-endian binary writer backed directly by malloc/realloc so
// release() hands ownership to the caller (released via omega_free) with zero extra copies.
class BinWriter {
public:
    BinWriter() = default;
    ~BinWriter() { std::free(buf_); }
    BinWriter(const BinWriter&) = delete;
    BinWriter& operator=(const BinWriter&) = delete;

    bool reserve(size_t extra) {
        if (failed_) return false;
        if (extra > std::numeric_limits<size_t>::max() - len_) {
            failed_ = true;
            return false;
        }
        size_t need = len_ + extra;
        if (need <= cap_) return true;
        size_t next = cap_ ? cap_ : 256;
        while (next < need) {
            if (next > std::numeric_limits<size_t>::max() / 2) {
                next = need;
                break;
            }
            next *= 2;
        }
        auto* p = static_cast<uint8_t*>(std::realloc(buf_, next));
        if (!p) {
            failed_ = true;
            return false;
        }
        buf_ = p;
        cap_ = next;
        return true;
    }

    void u8(uint8_t v) {
        if (!reserve(1)) return;
        buf_[len_++] = v;
    }

    void u32(uint32_t v) {
        if (!reserve(4)) return;
        buf_[len_++] = static_cast<uint8_t>(v & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }

    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }

    void i64(int64_t v) {
        uint64_t u = static_cast<uint64_t>(v);
        if (!reserve(8)) return;
        for (int i = 0; i < 8; ++i) buf_[len_++] = static_cast<uint8_t>((u >> (i * 8)) & 0xFFu);
    }

    void str(std::string_view s) {
        uint32_t n = static_cast<uint32_t>(s.size());
        if (!reserve(4 + static_cast<size_t>(n))) return;
        buf_[len_++] = static_cast<uint8_t>(n & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((n >> 8) & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((n >> 16) & 0xFFu);
        buf_[len_++] = static_cast<uint8_t>((n >> 24) & 0xFFu);
        if (n > 0) {
            std::memcpy(buf_ + len_, s.data(), n);
            len_ += n;
        }
    }

    uint8_t* release(uint32_t* out_len) {
        if (failed_) {
            std::free(buf_);
            buf_ = nullptr;
            len_ = cap_ = 0;
            if (out_len) *out_len = 0;
            return nullptr;
        }
        if (out_len) *out_len = static_cast<uint32_t>(len_);
        uint8_t* out = buf_;
        buf_ = nullptr;
        len_ = cap_ = 0;
        return out;
    }

private:
    uint8_t* buf_ = nullptr;
    size_t len_ = 0;
    size_t cap_ = 0;
    bool failed_ = false;
};

uint8_t* bin_error(std::string_view msg, uint32_t* out_len) noexcept {
    BinWriter w;
    w.reserve(5 + msg.size());
    w.u8(0);
    w.str(msg);
    return w.release(out_len);
}

void write_feed_items(BinWriter& w, const std::vector<omega::yt::FeedItem>& list) {
    w.u32(static_cast<uint32_t>(list.size()));
    for (const auto& it : list) {
        w.str(it.video_id);
        w.str(it.title);
        w.str(it.channel);
        w.str(it.duration);
        w.str(it.views);
        w.str(it.published);
        w.str(it.thumbnail);
        w.str(it.playlist_id);
        w.str(it.kind);
        w.u8(it.is_live ? 1 : 0);
        w.i32(it.watched_percent);
    }
}

uint8_t* feed_to_bin(const omega::yt::Feed& feed, std::string_view title, std::string_view avatar,
                     std::string_view subscribers, uint32_t* out_len) {
    size_t total_items = feed.items.size() + feed.highlights.size();
    for (const auto& s : feed.shelves) total_items += s.items.size();
    BinWriter w;
    w.reserve(256 + total_items * 240 + feed.shelves.size() * 64);
    w.u8(1);
    w.str(feed.continuation);
    w.str(title);
    w.str(avatar);
    w.str(subscribers);
    write_feed_items(w, feed.items);
    write_feed_items(w, feed.highlights);
    w.u32(static_cast<uint32_t>(feed.shelves.size()));
    for (const auto& s : feed.shelves) {
        w.str(s.title);
        w.str(s.continuation);
        write_feed_items(w, s.items);
    }
    return w.release(out_len);
}

}  // namespace

uint8_t* omega_yt_search(const char* query, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::Feed feed;
    std::string error;
    if (!omega::yt::shared_client().search(query ? query : "", continuation ? continuation : "", feed, error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, "", "", "", out_len);
}

uint8_t* omega_yt_browse(const char* browse_id, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return bin_error(error.empty() ? "signed out" : error, out_len);
    omega::yt::Feed feed;
    if (!omega::yt::shared_client().browse(browse_id ? browse_id : "", continuation ? continuation : "", token, feed,
                                           error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, "", "", "", out_len);
}

uint8_t* omega_yt_playlist(const char* video_id, const char* playlist_id, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::Feed feed;
    std::string title, error;
    if (!omega::yt::shared_client().playlist(video_id ? video_id : "", playlist_id ? playlist_id : "", feed, title,
                                             error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, title, "", "", out_len);
}

uint8_t* omega_yt_playlist_page(const char* playlist_id, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::Feed feed;
    std::string title, error;
    if (!omega::yt::shared_client().playlist_page(playlist_id ? playlist_id : "", continuation ? continuation : "",
                                                  feed, title, error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, title, "", "", out_len);
}

uint8_t* omega_yt_related(const char* video_id, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::Feed feed;
    std::string error;
    std::string token = omega::yt::shared_auth().signed_in() ? omega::yt::shared_auth().access_token(error) : "";
    error.clear();
    if (!omega::yt::shared_client().related(video_id ? video_id : "", continuation ? continuation : "", token, feed, error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, "", "", "", out_len);
}

char* omega_yt_details(const char* video_id) {
    std::string id = video_id ? video_id : "", error;
    std::string token = omega::yt::shared_auth().signed_in() ? omega::yt::shared_auth().access_token(error) : "";
    omega::yt::VideoDetails d;
    if (!omega::yt::shared_client().details(id, token, d, error)) return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_str(r, "channelId", d.channel_id);
    md.add_str(r, "channel", d.channel);
    md.add_str(r, "channelAvatar", d.channel_avatar);
    md.add_str(r, "subscribers", d.subscribers);
    md.add_str(r, "date", d.date);
    md.add_str(r, "likeCount", d.like_count);
    md.add_bool(r, "subscribed", d.subscribed);
    yyjson_mut_val* chapters = md.arr();
    for (const auto& c : d.chapters) {
        yyjson_mut_val* co = md.obj();
        md.add_int(co, "startMs", c.start_ms);
        md.add_str(co, "title", c.title);
        md.arr_append(chapters, co);
    }
    md.add_val(r, "chapters", chapters);
    return md.dump_malloc(r);
}

namespace {

// Runs an account action with a fresh access token: {"ok":true} or {"error"}.
template <typename Fn>
char* account_action(Fn action) {
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return json_error(error.empty() ? "signed out" : error);
    if (!action(token, error)) return json_error(error);
    return json_ok();
}

}  // namespace

char* omega_yt_subscribe(const char* channel_id, int subscribe) {
    std::string id = channel_id ? channel_id : "";
    return account_action([&](const std::string& token, std::string& error) {
        return omega::yt::set_subscribed(id, subscribe != 0, token, error);
    });
}

uint8_t* omega_yt_channel(const char* channel_id, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::Feed feed;
    omega::yt::ChannelInfo header;
    std::string error;
    if (!omega::yt::shared_client().channel(channel_id ? channel_id : "", continuation ? continuation : "", feed, header,
                                            error))
        return bin_error(error, out_len);
    return feed_to_bin(feed, header.title, header.avatar, header.subscribers, out_len);
}

namespace {

yyjson_mut_val* comment_json(omega::yjson::MutDoc& md, const omega::yt::Comment& c) {
    yyjson_mut_val* o = md.obj();
    md.add_str(o, "id", c.id);
    md.add_str(o, "author", c.author);
    md.add_str(o, "avatar", c.avatar);
    md.add_str(o, "text", c.text);
    md.add_str(o, "published", c.published);
    md.add_str(o, "likes", c.likes);
    md.add_str(o, "replies", c.replies);
    md.add_bool(o, "pinned", c.pinned);
    md.add_bool(o, "creator", c.creator);
    md.add_str(o, "replyToken", c.reply_token);
    md.add_bool(o, "liked", c.liked);
    md.add_bool(o, "disliked", c.disliked);
    return o;
}

}  // namespace

uint8_t* omega_yt_comments(const char* video_id, const char* continuation, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    omega::yt::CommentPage page;
    std::string error;
    std::string token = omega::yt::shared_auth().signed_in() ? omega::yt::shared_auth().access_token(error) : "";
    error.clear();  // no token: the comments still load, without the account's votes
    if (!omega::yt::shared_client().comments(video_id ? video_id : "", continuation ? continuation : "", token, page, error))
        return bin_error(error, out_len);
    BinWriter w;
    w.reserve(256 + page.items.size() * 256);
    w.u8(1);
    w.str(page.continuation);
    w.str(page.count);
    w.str(page.sort_top);
    w.str(page.sort_newest);
    w.str(page.create_params);
    w.u8(page.disabled ? 1 : 0);
    w.u32(static_cast<uint32_t>(page.items.size()));
    for (const auto& c : page.items) {
        w.str(c.id);
        w.str(c.author);
        w.str(c.avatar);
        w.str(c.text);
        w.str(c.published);
        w.str(c.likes);
        w.str(c.replies);
        w.str(c.reply_token);
        uint8_t flags = static_cast<uint8_t>((c.pinned ? 1u : 0u) | (c.creator ? 2u : 0u) |
                                             (c.liked ? 4u : 0u) | (c.disliked ? 8u : 0u));
        w.u8(flags);
    }
    return w.release(out_len);
}

char* omega_yt_post_comment(const char* create_params, const char* text) {
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return json_error(error.empty() ? "signed out" : error);
    omega::yt::Comment c;
    if (!omega::yt::post_comment(create_params ? create_params : "", text ? text : "", token, c, error))
        return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_bool(r, "ok", true);
    if (c.id.empty() && c.text.empty()) {
        md.add_null(r, "comment");
    } else {
        md.add_val(r, "comment", comment_json(md, c));
    }
    return md.dump_malloc(r);
}

char* omega_yt_post_reply(const char* video_id, const char* comment_id, const char* text) {
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return json_error(error.empty() ? "signed out" : error);
    omega::yt::Comment c;
    if (!omega::yt::post_reply(video_id ? video_id : "", comment_id ? comment_id : "", text ? text : "", token, c, error))
        return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_bool(r, "ok", true);
    if (c.id.empty() && c.text.empty()) {
        md.add_null(r, "comment");
    } else {
        md.add_val(r, "comment", comment_json(md, c));
    }
    return md.dump_malloc(r);
}

char* omega_yt_comment_action(const char* video_id, const char* comment_id, const char* action) {
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return json_error(error.empty() ? "signed out" : error);
    if (!omega::yt::comment_action(video_id ? video_id : "", comment_id ? comment_id : "", action ? action : "", token, error))
        return json_error(error);
    return json_ok();
}

uint8_t* omega_yt_captions(const char* url, const char* translate_to, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    std::vector<omega::yt::CaptionCue> cues;
    std::string error;
    if (!omega::yt::fetch_captions(url ? url : "", translate_to ? translate_to : "", cues, error))
        return bin_error(error, out_len);
    BinWriter w;
    w.reserve(16 + cues.size() * 48);
    w.u8(1);
    w.u32(static_cast<uint32_t>(cues.size()));
    for (const auto& c : cues) {
        w.i64(c.start_ms);
        w.i64(c.end_ms);
        w.str(c.text);
    }
    return w.release(out_len);
}

char* omega_sb_segments(const char* video_id) {
    std::vector<omega::yt::SkipSegment> segments;
    std::string error;
    if (!omega::yt::sponsor_segments(video_id ? video_id : "", segments, error)) return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    yyjson_mut_val* list = md.arr();
    for (const auto& s : segments) {
        yyjson_mut_val* so = md.obj();
        md.add_str(so, "category", s.category);
        md.add_real(so, "start", s.start_s);
        md.add_real(so, "end", s.end_s);
        md.arr_append(list, so);
    }
    md.add_val(r, "segments", list);
    return md.dump_malloc(r);
}

void omega_init(const char* data_dir) {
    std::string dir = data_dir ? data_dir : "";
    if (!dir.empty() && dir.back() != '/') dir += '/';
    if (!dir.empty()) {
        omega::log::init_file(dir + "omega.log");
        // Purge any legacy disk cache files from prior versions so startup & updates always run clean.
        std::string scan_dir = dir.substr(0, dir.size() - 1);
        if (DIR* d = opendir(scan_dir.c_str())) {
            auto ends_with = [](const std::string& s, std::string_view suf) {
                return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
            };
            while (dirent* ent = readdir(d)) {
                std::string name(ent->d_name);
                const bool keep_player_bc =
                    name.rfind("player-", 0) == 0 &&
                    (ends_with(name, "-qjs0180-ejs080.bc") || ends_with(name, "-qjs0180-ejs080.sts"));
                bool is_cache = (name == "remote-config.json" || name == "remote-config.json.tmp" ||
                                 (name.rfind("player-", 0) == 0 && !keep_player_bc) ||
                                 (name.rfind("feed", 0) == 0 && ends_with(name, ".json")) || ends_with(name, ".tmp"));
                if (is_cache) std::remove((dir + name).c_str());
            }
            closedir(d);
        }
    }
    OLOG("omegacore %s", kVersion);
    omega::cfg::init();
    omega::yt::shared_auth().init(dir + "accounts.json");  // migrates a legacy auth.json
    if (!dir.empty()) omega::yt::shared_decipher().set_cache_dir(dir.substr(0, dir.size() - 1));
    std::thread([] {
        omega::net::warmup();
        if (omega::yt::shared_auth().signed_in()) {
            std::string err;
            (void)omega::yt::shared_auth().access_token(err);
        }
    }).detach();
}

char* omega_config_refresh(void) {
    std::string error;
    if (!omega::cfg::refresh(error)) return json_error(error);
    return json_ok();
}

void omega_set_locale(const char* language, const char* region) {
    omega::cfg::set_locale(language ? language : "", region ? region : "");
}

namespace {
std::string form_escape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            char hex[4];
            snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}
}  // namespace

int omega_report_available(void) { return omega::cfg::str({"reports", "paste"}).empty() ? 0 : 1; }

// reports.paste: the service's URL (ForgeTube's own Worker, your own log paste Worker). reports.field
// empty: the text is the raw body; otherwise a form with the text in that field plus reports.params.
// Either way the service must answer with the paste's https URL.
char* omega_report_upload(const char* text) {
    omega::net::Request req;
    req.method = "POST";
    req.url = omega::cfg::str({"reports", "paste"});
    if (req.url.empty()) return json_error("no log service configured");
    std::string field = omega::cfg::str({"reports", "field"});
    if (field.empty()) {
        req.headers = {{"User-Agent", "forgetube"}, {"Content-Type", "text/plain; charset=utf-8"}};
        req.body = text ? text : "";
    } else {
        req.headers = {{"User-Agent", "forgetube"}, {"Content-Type", "application/x-www-form-urlencoded"}};
        req.body = field + "=" + form_escape(text ? text : "");
        std::string params = omega::cfg::str({"reports", "params"});
        if (!params.empty()) req.body += "&" + params;
    }
    omega::net::Response res = omega::net::fetch(req);
    if (!res.ok()) {
        OLOG("report upload: HTTP %d %s", res.status, res.error.c_str());
        return json_error(res.error.empty() ? "HTTP " + std::to_string(res.status) : res.error);
    }
    std::string url = res.body;
    while (!url.empty() && isspace(static_cast<unsigned char>(url.back()))) url.pop_back();
    if (url.rfind("https://", 0) != 0) return json_error("unexpected answer");
    // 206: some services (paste.rs) keep only the beginning of a text over their size limit.
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_str(r, "url", url);
    md.add_bool(r, "partial", res.status == 206);
    return md.dump_malloc(r);
}

char* omega_auth_status(void) {
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_bool(r, "signedIn", omega::yt::shared_auth().signed_in());
    return md.dump_malloc(r);
}

char* omega_auth_begin(void) {
    omega::yt::DeviceCode code;
    std::string error;
    if (!omega::yt::shared_auth().begin(code, error)) return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_str(r, "deviceCode", code.device_code);
    md.add_str(r, "userCode", code.user_code);
    md.add_str(r, "verificationUrl", code.verification_url);
    md.add_str(r, "qrUrl", omega::yt::prefilled_verification_url(code.verification_url, code.user_code));
    md.add_int(r, "interval", code.interval_s);
    md.add_int(r, "expiresIn", code.expires_in_s);
    return md.dump_malloc(r);
}

char* omega_auth_poll(const char* device_code) {
    omega::yt::DeviceCode code;
    code.device_code = device_code ? device_code : "";
    std::string error;
    static const char* names[] = {"pending", "slow_down", "done", "denied", "expired", "failed"};
    omega::yt::PollResult r = omega::yt::shared_auth().poll(code, error);
    if (r == omega::yt::PollResult::Done) {
        g_auth_gen.fetch_add(1, std::memory_order_acq_rel);
        clear_preload();
        // Cache the new account's profile so the picker can show its name/avatar without another round-trip.
        std::string e;
        std::string token = omega::yt::shared_auth().access_token(e);
        omega::yt::AccountInfo info;
        if (!token.empty() && omega::yt::account_info(token, info, e))
            omega::yt::shared_auth().cache_profile(omega::yt::shared_auth().active_id(), info.name, info.handle, info.photo);
    }
    omega::yjson::MutDoc md;
    yyjson_mut_val* obj = md.obj();
    md.add_str(obj, "status", names[static_cast<int>(r)]);
    md.add_str(obj, "error", error);
    return md.dump_malloc(obj);
}

void omega_auth_sign_out(void) {
    omega::yt::shared_auth().sign_out();
    g_auth_gen.fetch_add(1, std::memory_order_acq_rel);
    clear_preload();
}

char* omega_auth_account(void) {
    std::string error;
    std::string token = omega::yt::shared_auth().access_token(error);
    if (token.empty()) return json_error(error.empty() ? "signed out" : error);
    omega::yt::AccountInfo account;
    if (!omega::yt::account_info(token, account, error)) return json_error(error);
    omega::yt::shared_auth().cache_profile(omega::yt::shared_auth().active_id(), account.name, account.handle, account.photo);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    md.add_str(r, "name", account.name);
    md.add_str(r, "handle", account.handle);
    md.add_str(r, "photo", account.photo);
    return md.dump_malloc(r);
}

// All signed-in accounts for the picker: {"accounts":[{"id","name","handle","photo","active"}]}.
char* omega_auth_accounts(void) {
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    yyjson_mut_val* arr = md.arr();
    std::string active = omega::yt::shared_auth().active_id();
    for (const auto& a : omega::yt::shared_auth().accounts()) {
        yyjson_mut_val* ao = md.obj();
        md.add_str(ao, "id", a.id);
        md.add_str(ao, "name", a.name);
        md.add_str(ao, "handle", a.handle);
        md.add_str(ao, "photo", a.photo);
        md.add_bool(ao, "active", a.id == active);
        md.arr_append(arr, ao);
    }
    md.add_val(r, "accounts", arr);
    return md.dump_malloc(r);
}

// Makes the account with this id active. {"ok":true} or {"error"}.
char* omega_auth_switch(const char* id) {
    if (!omega::yt::shared_auth().switch_to(id ? id : "")) return json_error("no such account");
    g_auth_gen.fetch_add(1, std::memory_order_acq_rel);
    clear_preload();
    return json_ok();
}

char* omega_yt_suggest(const char* query) {
    std::vector<std::string> list;
    std::string error;
    if (!omega::yt::suggest(query ? query : "", list, error)) return json_error(error);
    omega::yjson::MutDoc md;
    yyjson_mut_val* r = md.obj();
    yyjson_mut_val* arr = md.arr();
    for (const auto& s : list) md.arr_append_str(arr, s);
    md.add_val(r, "suggestions", arr);
    return md.dump_malloc(r);
}

void omega_free(void* p) { free(p); }
