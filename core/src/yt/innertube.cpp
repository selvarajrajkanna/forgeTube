#include "yt/innertube.h"

#include <algorithm>
#include <cctype>
#include <string_view>

#include "net/http.h"
#include "omega_rust.h"
#include "util/no_destroy.h"
#include "util/remote_config.h"
#include "yt/js_solver.h"

namespace omega::yt {
namespace {

inline std::string to_str(const char* p, size_t len) { return p ? std::string(p, len) : std::string(); }

void str_sink(void* ctx, const char* data, size_t len) {
    if (ctx) static_cast<std::string*>(ctx)->assign(data ? data : "", len);
}

void vec_str_sink(void* ctx, const char* data, size_t len) {
    if (ctx) static_cast<std::vector<std::string>*>(ctx)->emplace_back(data ? data : "", len);
}

const OmegaRustCancel* current_cancel() {
    return net::CancelScope::current() ? net::CancelScope::current()->raw() : nullptr;
}

bool decipher_ensure_cb(bool sts_v8, OmegaRustStrSinkFn err_sink, void* err_ctx) {
    std::string err;
    if (shared_decipher(sts_v8).ensure(err)) return true;
    if (err_sink) err_sink(err_ctx, err.data(), err.size());
    return false;
}

int32_t decipher_sts_cb(bool sts_v8) { return shared_decipher(sts_v8).signature_timestamp(); }

bool decipher_stream_url_cb(bool sts_v8, const char* url, size_t url_len, const char* sig_cipher,
                            size_t sig_cipher_len, OmegaRustStrSinkFn out_sink, void* out_ctx,
                            OmegaRustStrSinkFn err_sink, void* err_ctx) {
    std::string out, err;
    if (shared_decipher(sts_v8).stream_url(to_str(url, url_len), to_str(sig_cipher, sig_cipher_len), out, err)) {
        if (out_sink) out_sink(out_ctx, out.data(), out.size());
        return true;
    }
    if (err_sink) err_sink(err_ctx, err.data(), err.size());
    return false;
}

constexpr OmegaRustDecipherOps kDecipherOps = {&decipher_ensure_cb, &decipher_sts_cb, &decipher_stream_url_cb};

VideoCodec codec_from_i32(int32_t v) {
    switch (v) {
        case 1: return VideoCodec::H264;
        case 2: return VideoCodec::VP9;
        case 3: return VideoCodec::AV1;
        default: return VideoCodec::Unknown;
    }
}

HdrMode hdr_from_i32(int32_t v) {
    switch (v) {
        case 1: return HdrMode::HDR10;
        case 2: return HdrMode::HLG;
        default: return HdrMode::None;
    }
}

void video_info_meta_cb(void* ctx, const OmegaRustVideoInfoMeta* m) {
    if (!ctx || !m) return;
    auto* out = static_cast<VideoInfo*>(ctx);
    out->id = to_str(m->id, m->id_len);
    out->title = to_str(m->title, m->title_len);
    out->author = to_str(m->author, m->author_len);
    out->description = to_str(m->description, m->description_len);
    out->views = to_str(m->views, m->views_len);
    out->channel_id = to_str(m->channel_id, m->channel_id_len);
    out->length_s = m->length_s;
    out->is_live = m->is_live;
    out->has_audio_loudness = m->has_audio_loudness;
    out->audio_loudness_db = m->audio_loudness_db;
    out->user_agent = to_str(m->user_agent, m->user_agent_len);
    out->client = to_str(m->client, m->client_len);
    out->client_id = to_str(m->client_id, m->client_id_len);
    out->client_version = to_str(m->client_version, m->client_version_len);
    out->used_auth = m->used_auth;
    out->deciphered = m->deciphered;
    out->ad_wait_ms = m->ad_wait_ms;
    out->tracking_playback = to_str(m->tracking_playback, m->tracking_playback_len);
    out->tracking_watchtime = to_str(m->tracking_watchtime, m->tracking_watchtime_len);
    out->storyboard_spec = to_str(m->storyboard_spec, m->storyboard_spec_len);
    out->resolved_at = std::chrono::steady_clock::now();
}

void video_info_format_cb(void* ctx, const OmegaRustFormat* f) {
    if (!ctx || !f) return;
    Format fmt;
    fmt.itag = f->itag;
    fmt.url = to_str(f->url, f->url_len);
    fmt.mime = to_str(f->mime, f->mime_len);
    fmt.codecs = to_str(f->codecs, f->codecs_len);
    fmt.width = f->width;
    fmt.height = f->height;
    fmt.fps = f->fps;
    fmt.bitrate = f->bitrate;
    fmt.content_length = f->content_length;
    fmt.audio_sample_rate = f->audio_sample_rate;
    fmt.audio_channels = f->audio_channels;
    fmt.audio_track_id = to_str(f->audio_track_id, f->audio_track_id_len);
    fmt.audio_track_name = to_str(f->audio_track_name, f->audio_track_name_len);
    fmt.audio_default = f->audio_default;
    fmt.audio_original = f->audio_original;
    fmt.audio_auto_dubbed = f->audio_auto_dubbed;
    fmt.audio_descriptive = f->audio_descriptive;
    fmt.codec = codec_from_i32(f->codec);
    fmt.hdr_mode = hdr_from_i32(f->hdr_mode);
    static_cast<VideoInfo*>(ctx)->formats.push_back(std::move(fmt));
}

void video_info_caption_cb(void* ctx, const OmegaRustCaptionTrack* c) {
    if (!ctx || !c) return;
    CaptionTrack tr;
    tr.url = to_str(c->url, c->url_len);
    tr.lang = to_str(c->lang, c->lang_len);
    tr.name = to_str(c->name, c->name_len);
    tr.automatic = c->automatic;
    tr.translatable = c->translatable;
    static_cast<VideoInfo*>(ctx)->captions.push_back(std::move(tr));
}

void video_info_translation_cb(void* ctx, const char* code, size_t code_len, const char* name, size_t name_len) {
    if (!ctx) return;
    static_cast<VideoInfo*>(ctx)->translations.emplace_back(to_str(code, code_len), to_str(name, name_len));
}

FeedItem from_ffi_item(const OmegaRustFeedItem& i) {
    FeedItem out;
    out.video_id = to_str(i.video_id, i.video_id_len);
    out.title = to_str(i.title, i.title_len);
    out.channel = to_str(i.channel, i.channel_len);
    out.channel_avatar = to_str(i.channel_avatar, i.channel_avatar_len);
    out.duration = to_str(i.duration, i.duration_len);
    out.views = to_str(i.views, i.views_len);
    out.published = to_str(i.published, i.published_len);
    out.thumbnail = to_str(i.thumbnail, i.thumbnail_len);
    out.playlist_id = to_str(i.playlist_id, i.playlist_id_len);
    out.kind = to_str(i.kind, i.kind_len);
    out.is_live = i.is_live;
    out.watched_percent = i.watched_percent;
    return out;
}

void feed_item_cb(void* ctx, const OmegaRustFeedItem* i) {
    if (ctx && i) static_cast<Feed*>(ctx)->items.push_back(from_ffi_item(*i));
}

void feed_highlight_cb(void* ctx, const OmegaRustFeedItem* i) {
    if (ctx && i) static_cast<Feed*>(ctx)->highlights.push_back(from_ffi_item(*i));
}

void feed_shelf_begin_cb(void* ctx, const char* title, size_t title_len, const char* cont, size_t cont_len) {
    if (!ctx) return;
    Shelf s;
    s.title = to_str(title, title_len);
    s.continuation = to_str(cont, cont_len);
    static_cast<Feed*>(ctx)->shelves.push_back(std::move(s));
}

void feed_shelf_item_cb(void* ctx, const OmegaRustFeedItem* i) {
    if (!ctx || !i) return;
    auto* f = static_cast<Feed*>(ctx);
    if (!f->shelves.empty()) f->shelves.back().items.push_back(from_ffi_item(*i));
}

void feed_cont_cb(void* ctx, const char* data, size_t len) {
    if (ctx) static_cast<Feed*>(ctx)->continuation.assign(data ? data : "", len);
}

OmegaRustFeedSinks make_feed_sinks(Feed& out) {
    return OmegaRustFeedSinks{&out, &feed_item_cb, &feed_highlight_cb, &feed_shelf_begin_cb, &feed_shelf_item_cb,
                              &feed_cont_cb};
}

void channel_info_cb(void* ctx, const OmegaRustChannelInfo* c) {
    if (!ctx || !c) return;
    auto* out = static_cast<ChannelInfo*>(ctx);
    out->title = to_str(c->title, c->title_len);
    out->avatar = to_str(c->avatar, c->avatar_len);
    out->subscribers = to_str(c->subscribers, c->subscribers_len);
    out->banner = to_str(c->banner, c->banner_len);
}

void channel_about_cb(void* ctx, const OmegaRustChannelAbout* a) {
    if (!ctx || !a) return;
    auto* out = static_cast<ChannelAbout*>(ctx);
    out->name = to_str(a->name, a->name_len);
    out->description = to_str(a->description, a->description_len);
    out->joined_date = to_str(a->joined_date, a->joined_date_len);
    out->view_count = to_str(a->view_count, a->view_count_len);
    out->subscribers = to_str(a->subscribers, a->subscribers_len);
}

void details_meta_cb(void* ctx, const OmegaRustVideoDetailsMeta* m) {
    if (!ctx || !m) return;
    auto* out = static_cast<VideoDetails*>(ctx);
    out->channel_id = to_str(m->channel_id, m->channel_id_len);
    out->channel = to_str(m->channel, m->channel_len);
    out->channel_avatar = to_str(m->channel_avatar, m->channel_avatar_len);
    out->subscribers = to_str(m->subscribers, m->subscribers_len);
    out->date = to_str(m->date, m->date_len);
    out->like_count = to_str(m->like_count, m->like_count_len);
    out->subscribed = m->subscribed;
}

void details_chapter_cb(void* ctx, const OmegaRustChapter* ch) {
    if (!ctx || !ch) return;
    static_cast<VideoDetails*>(ctx)->chapters.push_back({ch->start_ms, to_str(ch->title, ch->title_len)});
}

void details_channel_cb(void* ctx, const OmegaRustChannelBadge* ch) {
    if (!ctx || !ch) return;
    static_cast<VideoDetails*>(ctx)->channels.push_back({to_str(ch->id, ch->id_len), to_str(ch->name, ch->name_len),
                                                         to_str(ch->avatar, ch->avatar_len),
                                                         to_str(ch->subscribers, ch->subscribers_len)});
}

Comment from_ffi_comment(const OmegaRustComment& c) {
    Comment out;
    out.id = to_str(c.id, c.id_len);
    out.author = to_str(c.author, c.author_len);
    out.avatar = to_str(c.avatar, c.avatar_len);
    out.text = to_str(c.text, c.text_len);
    out.published = to_str(c.published, c.published_len);
    out.likes = to_str(c.likes, c.likes_len);
    out.replies = to_str(c.replies, c.replies_len);
    out.pinned = c.pinned;
    out.creator = c.creator;
    out.reply_token = to_str(c.reply_token, c.reply_token_len);
    out.liked = c.liked;
    out.disliked = c.disliked;
    return out;
}

void comment_page_meta_cb(void* ctx, const OmegaRustCommentPageMeta* m) {
    if (!ctx || !m) return;
    auto* out = static_cast<CommentPage*>(ctx);
    out->continuation = to_str(m->continuation, m->continuation_len);
    out->count = to_str(m->count, m->count_len);
    out->sort_top = to_str(m->sort_top, m->sort_top_len);
    out->sort_newest = to_str(m->sort_newest, m->sort_newest_len);
    out->create_params = to_str(m->create_params, m->create_params_len);
    out->disabled = m->disabled;
}

void comment_page_item_cb(void* ctx, const OmegaRustComment* c) {
    if (ctx && c) static_cast<CommentPage*>(ctx)->items.push_back(from_ffi_comment(*c));
}

void single_comment_cb(void* ctx, const OmegaRustComment* c) {
    if (ctx && c) *static_cast<Comment*>(ctx) = from_ffi_comment(*c);
}

void caption_cue_cb(void* ctx, const OmegaRustCaptionCue* c) {
    if (!ctx || !c) return;
    static_cast<std::vector<CaptionCue>*>(ctx)->push_back({c->start_ms, c->end_ms, to_str(c->text, c->text_len)});
}

void account_info_cb(void* ctx, const OmegaRustAccountInfo* a) {
    if (!ctx || !a) return;
    auto* out = static_cast<AccountInfo*>(ctx);
    out->name = to_str(a->name, a->name_len);
    out->handle = to_str(a->handle, a->handle_len);
    out->photo = to_str(a->photo, a->photo_len);
}

VideoCodec classify_video_codec(const std::string& mime, const std::string& codecs) {
    if (mime == "video/mp4" && codecs.compare(0, 4, "avc1") == 0) return VideoCodec::H264;
    if ((mime == "video/webm" || mime == "video/mp4") &&
        (codecs == "vp9" || codecs.compare(0, 5, "vp09.") == 0))
        return VideoCodec::VP9;
    if ((mime == "video/mp4" || mime == "video/webm") && codecs.compare(0, 5, "av01.") == 0) return VideoCodec::AV1;
    return VideoCodec::Unknown;
}

std::string lang_base(std::string_view code) {
    size_t cut = code.find_first_of(".-_");
    if (cut != std::string_view::npos) code = code.substr(0, cut);
    std::string out(code);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

}  // namespace

Client::Client() : raw_(omega_rust_yt_client_new()) {}

Client::~Client() {
    omega_rust_yt_client_free(raw_);
    raw_ = nullptr;
}

void Client::skip_client(const std::string& name) { omega_rust_yt_client_skip(raw_, name.data(), name.size()); }

void Client::set_skipped_clients(std::vector<std::string> names) {
    omega_rust_yt_client_clear_skipped(raw_);
    for (const auto& n : names) omega_rust_yt_client_skip(raw_, n.data(), n.size());
}

net::Headers Client::stream_headers() const { return {{"User-Agent", cfg::str({"innertube", "player", "userAgent"})}}; }

bool Client::player(const std::string& video_id, VideoInfo& out, std::string& error, const std::string& only_client,
                    bool prefer_auth) {
    net::ensure_init();
    out = VideoInfo{};
    error.clear();
    OmegaRustVideoInfoSinks sinks{&out, &video_info_meta_cb, &video_info_format_cb, &video_info_caption_cb,
                                  &video_info_translation_cb};
    return omega_rust_yt_player(raw_, video_id.data(), video_id.size(), only_client.data(), only_client.size(),
                                prefer_auth, &kDecipherOps, current_cancel(), &sinks, &str_sink, &error);
}

bool Client::search(const std::string& query, const std::string& continuation, Feed& out, std::string& error) {
    net::ensure_init();
    out = Feed{};
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_search(raw_, query.data(), query.size(), continuation.data(), continuation.size(),
                                current_cancel(), &sinks, &str_sink, &error);
}

bool Client::playlist(const std::string& video_id, const std::string& playlist_id, Feed& out, std::string& title,
                      std::string& error) {
    net::ensure_init();
    out = Feed{};
    title.clear();
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_playlist(raw_, video_id.data(), video_id.size(), playlist_id.data(), playlist_id.size(),
                                  current_cancel(), &sinks, &str_sink, &title, &str_sink, &error);
}

bool Client::playlist_page(const std::string& playlist_id, const std::string& continuation, Feed& out,
                           std::string& title, std::string& error) {
    net::ensure_init();
    out = Feed{};
    title.clear();
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_playlist_page(raw_, playlist_id.data(), playlist_id.size(), continuation.data(),
                                       continuation.size(), current_cancel(), &sinks, &str_sink, &title, &str_sink,
                                       &error);
}

bool Client::related(const std::string& video_id, const std::string& continuation, const std::string& access_token,
                     Feed& out, std::string& error) {
    net::ensure_init();
    out = Feed{};
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_related(raw_, video_id.data(), video_id.size(), continuation.data(), continuation.size(),
                                 access_token.data(), access_token.size(), current_cancel(), &sinks, &str_sink, &error);
}

bool Client::details(const std::string& video_id, const std::string& access_token, VideoDetails& out,
                     std::string& error) {
    net::ensure_init();
    out = VideoDetails{};
    error.clear();
    return omega_rust_yt_details(raw_, video_id.data(), video_id.size(), access_token.data(), access_token.size(),
                                 current_cancel(), &details_meta_cb, &details_chapter_cb, &details_channel_cb, &out,
                                 &str_sink, &error);
}

bool Client::channel(const std::string& channel_id, const std::string& continuation, Feed& out, ChannelInfo& header,
                     std::string& error) {
    net::ensure_init();
    out = Feed{};
    header = ChannelInfo{};
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_channel(raw_, channel_id.data(), channel_id.size(), continuation.data(), continuation.size(),
                                 current_cancel(), &sinks, &channel_info_cb, &header, &str_sink, &error);
}

bool Client::channel_about(const std::string& channel_id, ChannelAbout& out, std::string& error) {
    net::ensure_init();
    out = ChannelAbout{};
    error.clear();
    return omega_rust_yt_channel_about(raw_, channel_id.data(), channel_id.size(), current_cancel(), &channel_about_cb,
                                       &out, &str_sink, &error);
}

bool Client::comments(const std::string& video_id, const std::string& continuation, const std::string& access_token,
                      CommentPage& out, std::string& error) {
    net::ensure_init();
    out = CommentPage{};
    error.clear();
    return omega_rust_yt_comments(raw_, video_id.data(), video_id.size(), continuation.data(), continuation.size(),
                                  access_token.data(), access_token.size(), current_cancel(), &comment_page_meta_cb,
                                  &comment_page_item_cb, &out, &str_sink, &error);
}

bool Client::browse(const std::string& browse_id, const std::string& continuation, const std::string& access_token,
                    Feed& out, std::string& error) {
    net::ensure_init();
    out = Feed{};
    error.clear();
    OmegaRustFeedSinks sinks = make_feed_sinks(out);
    return omega_rust_yt_browse(raw_, browse_id.data(), browse_id.size(), continuation.data(), continuation.size(),
                                access_token.data(), access_token.size(), current_cancel(), &sinks, &str_sink, &error);
}

bool Client::warm_visitor(std::string& error) {
    net::ensure_init();
    error.clear();
    return omega_rust_yt_client_warm_visitor(raw_, current_cancel(), &str_sink, &error);
}

const Client::Refusal& Client::refusal() const {
    std::lock_guard<std::mutex> lock(cache_mu_);
    omega_rust_yt_client_refusal(raw_, &str_sink, &refusal_.status, &str_sink, &refusal_.reason);
    return refusal_;
}

const std::string& Client::last_response() const {
    std::lock_guard<std::mutex> lock(cache_mu_);
    omega_rust_yt_client_last_response(raw_, &str_sink, &last_response_);
    return last_response_;
}

void Client::set_capture_response(bool v) { omega_rust_yt_client_set_capture(raw_, v); }

Client& shared_client() {
    static omega::NoDestroy<Client> client;
    return *client;
}

bool fetch_captions(const std::string& url, const std::string& translate_to, std::vector<CaptionCue>& out,
                    std::string& error) {
    net::ensure_init();
    out.clear();
    error.clear();
    return omega_rust_yt_fetch_captions(url.data(), url.size(), translate_to.data(), translate_to.size(),
                                        current_cancel(), &caption_cue_cb, &out, &str_sink, &error);
}

bool set_subscribed(const std::string& channel_id, bool subscribe, const std::string& access_token,
                    std::string& error) {
    net::ensure_init();
    error.clear();
    return omega_rust_yt_set_subscribed(channel_id.data(), channel_id.size(), subscribe, access_token.data(),
                                        access_token.size(), current_cancel(), &str_sink, &error);
}

bool post_comment(const std::string& create_params, const std::string& text, const std::string& access_token,
                  Comment& out, std::string& error) {
    net::ensure_init();
    out = Comment{};
    error.clear();
    return omega_rust_yt_post_comment(create_params.data(), create_params.size(), text.data(), text.size(),
                                      access_token.data(), access_token.size(), current_cancel(), &single_comment_cb,
                                      &out, &str_sink, &error);
}

bool post_reply(const std::string& video_id, const std::string& comment_id, const std::string& text,
                const std::string& access_token, Comment& out, std::string& error) {
    net::ensure_init();
    out = Comment{};
    error.clear();
    return omega_rust_yt_post_reply(video_id.data(), video_id.size(), comment_id.data(), comment_id.size(), text.data(),
                                    text.size(), access_token.data(), access_token.size(), current_cancel(),
                                    &single_comment_cb, &out, &str_sink, &error);
}

bool comment_action(const std::string& video_id, const std::string& comment_id, const std::string& action,
                    const std::string& access_token, std::string& error) {
    net::ensure_init();
    error.clear();
    return omega_rust_yt_comment_action(video_id.data(), video_id.size(), comment_id.data(), comment_id.size(),
                                        action.data(), action.size(), access_token.data(), access_token.size(),
                                        current_cancel(), &str_sink, &error);
}

bool account_info(const std::string& access_token, AccountInfo& out, std::string& error) {
    net::ensure_init();
    out = AccountInfo{};
    error.clear();
    return omega_rust_yt_account_info(access_token.data(), access_token.size(), current_cancel(), &account_info_cb,
                                      &out, &str_sink, &error);
}

bool suggest(const std::string& query, std::vector<std::string>& out, std::string& error) {
    net::ensure_init();
    out.clear();
    error.clear();
    return omega_rust_yt_suggest(query.data(), query.size(), current_cancel(), &vec_str_sink, &out, &str_sink, &error);
}

// -----------------------------------------------------------------------------
// In-memory format ranking (operates directly on VideoInfo::formats)
// -----------------------------------------------------------------------------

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
    auto effective_audio_bitrate = [](const Format* f) -> int64_t {
        int64_t weight = (f->codecs == "opus") ? 135 : 100;
        return (f->bitrate * weight) / 100;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Format* a, const Format* b) {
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

}  // namespace omega::yt
