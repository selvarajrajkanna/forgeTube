#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OmegaRustUrlView {
    bool tls;
    bool has_explicit_port;
    bool path_needs_leading_slash;
    size_t host_off;
    size_t host_len;
    size_t port_off;
    size_t port_len;
    size_t path_off;
    size_t path_len;
} OmegaRustUrlView;

typedef struct OmegaRustHeader {
    const char* name;
    size_t name_len;
    const char* value;
    size_t value_len;
} OmegaRustHeader;

typedef struct OmegaRustCancel OmegaRustCancel;
typedef struct OmegaRustFetchResult OmegaRustFetchResult;
typedef struct OmegaRustRangeReader OmegaRustRangeReader;
typedef struct OmegaRustLiveReader OmegaRustLiveReader;
typedef struct OmegaRustWatchReporter OmegaRustWatchReporter;
typedef struct OmegaRustYtClient OmegaRustYtClient;
typedef struct OmegaRustDemuxer OmegaRustDemuxer;

typedef void (*OmegaRustLogFn)(const char* msg);
typedef void (*OmegaRustProfUsFn)(const char* metric, int64_t us);
typedef void (*OmegaRustProfCountFn)(const char* metric, uint64_t delta);
typedef void (*OmegaRustStrSinkFn)(void* ctx, const char* data, size_t len);

typedef struct OmegaRustClientConfig {
    const char* id;
    size_t id_len;
    const char* client_name;
    size_t client_name_len;
    const char* client_version;
    size_t client_version_len;
    int32_t client_name_id;
    const char* user_agent;
    size_t user_agent_len;
    const char* context_json;
    size_t context_json_len;
    const char* auth;
    size_t auth_len;
    bool enabled;
    bool decipher;
    bool sts_v8;
} OmegaRustClientConfig;

typedef void (*OmegaRustClientSinkFn)(void* ctx, const OmegaRustClientConfig* cfg);

typedef void (*OmegaRustSkipSegmentSinkFn)(void* ctx, const char* category, size_t category_len,
                                           double start_s, double end_s);

typedef struct OmegaRustDeviceCode {
    const char* device_code;
    size_t device_code_len;
    const char* user_code;
    size_t user_code_len;
    const char* verification_url;
    size_t verification_url_len;
    int32_t interval_s;
    int32_t expires_in_s;
} OmegaRustDeviceCode;

typedef void (*OmegaRustDeviceCodeSinkFn)(void* ctx, const OmegaRustDeviceCode* code);

typedef struct OmegaRustAccount {
    const char* id;
    size_t id_len;
    const char* refresh_token;
    size_t refresh_token_len;
    const char* client_id;
    size_t client_id_len;
    const char* client_secret;
    size_t client_secret_len;
    const char* name;
    size_t name_len;
    const char* handle;
    size_t handle_len;
    const char* photo;
    size_t photo_len;
    const char* access_token;
    size_t access_token_len;
    int64_t access_expires_epoch;
} OmegaRustAccount;

typedef void (*OmegaRustAccountSinkFn)(void* ctx, const OmegaRustAccount* acc);

typedef struct OmegaRustTrackingUrls {
    const char* playback;
    size_t playback_len;
    const char* watchtime;
    size_t watchtime_len;
    const char* client_name;
    size_t client_name_len;
    const char* client_version;
    size_t client_version_len;
    const char* user_agent;
    size_t user_agent_len;
} OmegaRustTrackingUrls;

typedef void (*OmegaRustRefreshSinkFn)(void* sink_ctx, const char* url, size_t url_len,
                                       const OmegaRustHeader* headers, size_t header_count);

typedef struct OmegaRustStreamHooks {
    void* ctx;
    bool (*aborted)(void* ctx);
    void (*refresh_url)(void* ctx, OmegaRustRefreshSinkFn sink, void* sink_ctx);
    void (*on_recovering)(void* ctx, bool on);
    bool (*fast_fail_refusal)(void* ctx);
    int32_t refusal_budget_ms;
    int32_t startup_no_refresh_ms;
    int32_t startup_ad_wait_ms;
    int32_t track_kind;
} OmegaRustStreamHooks;

// Process-wide initialization & utilities.
void omega_rust_net_init(const char* cacert_pem, size_t cacert_len, OmegaRustLogFn logger,
                         OmegaRustProfUsFn prof_us, OmegaRustProfCountFn prof_count);
void omega_rust_net_warmup(void);
void omega_rust_net_prewarm_url(const char* url, size_t url_len);
size_t omega_rust_net_tls_info(char* dst, size_t dst_cap);
void omega_rust_sha256(const uint8_t* data, size_t len, uint8_t out32[32]);

// RFC 9112 parsing & URL parsing.
bool omega_rust_http_header_has_token_ci(const char* value, size_t value_len,
                                         const char* token, size_t token_len);
bool omega_rust_http_parse_nonneg_i64(const char* s, size_t len, int64_t* out);
bool omega_rust_http_parse_chunk_size_line(const char* s, size_t len, int64_t* out);
bool omega_rust_http_parse_url(const char* url, size_t url_len, OmegaRustUrlView* out);

// Cancellation handles (thread-safe).
OmegaRustCancel* omega_rust_cancel_new(void);
void omega_rust_cancel_abort(const OmegaRustCancel* cancel);
bool omega_rust_cancel_is_aborted(const OmegaRustCancel* cancel);
void omega_rust_cancel_free(OmegaRustCancel* cancel);

// One-shot HTTP/2 + HTTP/1.1 fetch.
OmegaRustFetchResult* omega_rust_http_fetch(const char* method, size_t method_len,
                                            const char* url, size_t url_len,
                                            const OmegaRustHeader* headers, size_t header_count,
                                            const uint8_t* body, size_t body_len,
                                            size_t max_body, const OmegaRustCancel* cancel);
int32_t omega_rust_fetch_status(const OmegaRustFetchResult* res);
const uint8_t* omega_rust_fetch_body(const OmegaRustFetchResult* res, size_t* out_len);
const char* omega_rust_fetch_error(const OmegaRustFetchResult* res, size_t* out_len);
void omega_rust_fetch_result_free(OmegaRustFetchResult* res);

// RangeReader (HTTP/3 QUIC on googlevideo + HTTP/2 / HTTP/1.1 fallback).
OmegaRustRangeReader* omega_rust_range_new(const char* url, size_t url_len,
                                           const OmegaRustHeader* headers, size_t header_count,
                                           uint64_t chunk_size, uint64_t start,
                                           bool large_rcvbuf, uint64_t first_chunk_size);
OmegaRustCancel* omega_rust_range_cancel(const OmegaRustRangeReader* reader);
void omega_rust_range_set_hooks(OmegaRustRangeReader* reader, const OmegaRustStreamHooks* hooks);
size_t omega_rust_range_read(OmegaRustRangeReader* reader, uint8_t* dst, size_t n);
void omega_rust_range_seek_to(OmegaRustRangeReader* reader, uint64_t offset);
void omega_rust_range_set_base_url(OmegaRustRangeReader* reader, const char* url, size_t url_len);
uint64_t omega_rust_range_position(const OmegaRustRangeReader* reader);
int64_t omega_rust_range_total_size(const OmegaRustRangeReader* reader);
const char* omega_rust_range_url(const OmegaRustRangeReader* reader, size_t* out_len);
const char* omega_rust_range_error(const OmegaRustRangeReader* reader, size_t* out_len);
bool omega_rust_range_refused(const OmegaRustRangeReader* reader);
void omega_rust_range_free(OmegaRustRangeReader* reader);

// LiveReader (numbered segments over HTTP/3 + HTTP/2 + HTTP/1.1).
int64_t omega_rust_live_head_sequence(const char* url, size_t url_len,
                                      const OmegaRustHeader* headers, size_t header_count,
                                      const OmegaRustCancel* cancel,
                                      char* err_buf, size_t err_cap);
OmegaRustLiveReader* omega_rust_live_new(const char* url, size_t url_len,
                                         const OmegaRustHeader* headers, size_t header_count,
                                         int64_t first_sequence);
OmegaRustCancel* omega_rust_live_cancel(const OmegaRustLiveReader* reader);
void omega_rust_live_set_hooks(OmegaRustLiveReader* reader, const OmegaRustStreamHooks* hooks);
size_t omega_rust_live_read(OmegaRustLiveReader* reader, uint8_t* dst, size_t n);
uint64_t omega_rust_live_position(const OmegaRustLiveReader* reader);
int64_t omega_rust_live_sequence(const OmegaRustLiveReader* reader);
const char* omega_rust_live_url(const OmegaRustLiveReader* reader, size_t* out_len);
const char* omega_rust_live_error(const OmegaRustLiveReader* reader, size_t* out_len);
void omega_rust_live_free(OmegaRustLiveReader* reader);

// Remote config (remote-config.json).
void omega_rust_cfg_init(const char* default_json, size_t len);
bool omega_rust_cfg_refresh(OmegaRustStrSinkFn err_sink, void* err_ctx);
void omega_rust_cfg_str(const char* const* path, size_t path_len,
                        const char* fallback, size_t fallback_len,
                        OmegaRustStrSinkFn out_sink, void* out_ctx);
void omega_rust_cfg_client(const char* role, size_t role_len,
                           OmegaRustClientSinkFn sink, void* ctx);
void omega_rust_cfg_player_clients(bool include_disabled, OmegaRustClientSinkFn sink, void* ctx);
void omega_rust_cfg_set_locale(const char* lang, size_t lang_len,
                               const char* region, size_t region_len);
void omega_rust_cfg_language(OmegaRustStrSinkFn sink, void* ctx);
void omega_rust_cfg_region(OmegaRustStrSinkFn sink, void* ctx);

// SponsorBlock.
bool omega_rust_sponsorblock_fetch(const char* video_id, size_t video_id_len,
                                   const OmegaRustCancel* cancel,
                                   OmegaRustSkipSegmentSinkFn seg_sink, void* seg_ctx,
                                   OmegaRustStrSinkFn err_sink, void* err_ctx);

// OAuth multi-account store.
void omega_rust_auth_init(const char* store_path, size_t len);
bool omega_rust_auth_begin(const OmegaRustCancel* cancel,
                           OmegaRustDeviceCodeSinkFn sink, void* ctx,
                           OmegaRustStrSinkFn err_sink, void* err_ctx);
int32_t omega_rust_auth_poll(const char* device_code, size_t device_code_len,
                             const OmegaRustCancel* cancel,
                             OmegaRustStrSinkFn err_sink, void* err_ctx);
void omega_rust_auth_access_token(const OmegaRustCancel* cancel,
                                  OmegaRustStrSinkFn tok_sink, void* tok_ctx,
                                  OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_auth_signed_in(void);
void omega_rust_auth_sign_out(void);
void omega_rust_auth_accounts(OmegaRustAccountSinkFn sink, void* ctx);
void omega_rust_auth_active_id(OmegaRustStrSinkFn sink, void* ctx);
bool omega_rust_auth_switch_to(const char* id, size_t id_len);
void omega_rust_auth_cache_profile(const char* id, size_t id_len,
                                   const char* name, size_t name_len,
                                   const char* handle, size_t handle_len,
                                   const char* photo, size_t photo_len);
void omega_rust_auth_prefilled_url(const char* verification_url, size_t verification_url_len,
                                   const char* user_code, size_t user_code_len,
                                   OmegaRustStrSinkFn sink, void* ctx);

// Watch history reporter.
OmegaRustWatchReporter* omega_rust_watch_start(const char* video_id, size_t video_id_len,
                                               int64_t length_ms,
                                               const OmegaRustTrackingUrls* initial,
                                               void* cb_ctx,
                                               int64_t (*position_cb)(void*),
                                               int32_t (*sts_cb)(void*));
void omega_rust_watch_free(OmegaRustWatchReporter* reporter);

// InnerTube (Phase 4).
typedef struct OmegaRustDecipherOps {
    bool (*ensure)(bool sts_v8, OmegaRustStrSinkFn err_sink, void* err_ctx);
    int32_t (*signature_timestamp)(bool sts_v8);
    bool (*stream_url)(bool sts_v8, const char* url, size_t url_len, const char* sig_cipher,
                       size_t sig_cipher_len, OmegaRustStrSinkFn out_sink, void* out_ctx,
                       OmegaRustStrSinkFn err_sink, void* err_ctx);
} OmegaRustDecipherOps;

typedef struct OmegaRustFormat {
    int32_t itag;
    const char* url;
    size_t url_len;
    const char* mime;
    size_t mime_len;
    const char* codecs;
    size_t codecs_len;
    int32_t width;
    int32_t height;
    int32_t fps;
    int64_t bitrate;
    int64_t content_length;
    int32_t audio_sample_rate;
    int32_t audio_channels;
    const char* audio_track_id;
    size_t audio_track_id_len;
    const char* audio_track_name;
    size_t audio_track_name_len;
    bool audio_default;
    bool audio_original;
    bool audio_auto_dubbed;
    bool audio_descriptive;
    int32_t codec;
    int32_t hdr_mode;
} OmegaRustFormat;

typedef struct OmegaRustCaptionTrack {
    const char* url;
    size_t url_len;
    const char* lang;
    size_t lang_len;
    const char* name;
    size_t name_len;
    bool automatic;
    bool translatable;
} OmegaRustCaptionTrack;

typedef struct OmegaRustVideoInfoMeta {
    const char* id;
    size_t id_len;
    const char* title;
    size_t title_len;
    const char* author;
    size_t author_len;
    const char* description;
    size_t description_len;
    const char* views;
    size_t views_len;
    const char* channel_id;
    size_t channel_id_len;
    int64_t length_s;
    bool is_live;
    bool has_audio_loudness;
    double audio_loudness_db;
    const char* user_agent;
    size_t user_agent_len;
    const char* client;
    size_t client_len;
    const char* client_id;
    size_t client_id_len;
    const char* client_version;
    size_t client_version_len;
    bool used_auth;
    bool deciphered;
    int32_t ad_wait_ms;
    const char* tracking_playback;
    size_t tracking_playback_len;
    const char* tracking_watchtime;
    size_t tracking_watchtime_len;
    const char* storyboard_spec;
    size_t storyboard_spec_len;
} OmegaRustVideoInfoMeta;

typedef struct OmegaRustVideoInfoSinks {
    void* ctx;
    void (*on_meta)(void* ctx, const OmegaRustVideoInfoMeta* meta);
    void (*on_format)(void* ctx, const OmegaRustFormat* fmt);
    void (*on_caption)(void* ctx, const OmegaRustCaptionTrack* cap);
    void (*on_translation)(void* ctx, const char* code, size_t code_len, const char* name, size_t name_len);
} OmegaRustVideoInfoSinks;

typedef struct OmegaRustFeedItem {
    const char* video_id;
    size_t video_id_len;
    const char* title;
    size_t title_len;
    const char* channel;
    size_t channel_len;
    const char* channel_avatar;
    size_t channel_avatar_len;
    const char* duration;
    size_t duration_len;
    const char* views;
    size_t views_len;
    const char* published;
    size_t published_len;
    const char* thumbnail;
    size_t thumbnail_len;
    const char* playlist_id;
    size_t playlist_id_len;
    const char* kind;
    size_t kind_len;
    bool is_live;
    int32_t watched_percent;
} OmegaRustFeedItem;

typedef struct OmegaRustFeedSinks {
    void* ctx;
    void (*on_item)(void* ctx, const OmegaRustFeedItem* item);
    void (*on_highlight)(void* ctx, const OmegaRustFeedItem* item);
    void (*on_shelf_begin)(void* ctx, const char* title, size_t title_len, const char* cont, size_t cont_len);
    void (*on_shelf_item)(void* ctx, const OmegaRustFeedItem* item);
    OmegaRustStrSinkFn on_continuation;
} OmegaRustFeedSinks;

typedef struct OmegaRustVideoDetailsMeta {
    const char* channel_id;
    size_t channel_id_len;
    const char* channel;
    size_t channel_len;
    const char* channel_avatar;
    size_t channel_avatar_len;
    const char* subscribers;
    size_t subscribers_len;
    const char* date;
    size_t date_len;
    const char* like_count;
    size_t like_count_len;
    int32_t subscribed;
} OmegaRustVideoDetailsMeta;

typedef struct OmegaRustChapter {
    int64_t start_ms;
    const char* title;
    size_t title_len;
} OmegaRustChapter;

typedef struct OmegaRustChannelBadge {
    const char* id;
    size_t id_len;
    const char* name;
    size_t name_len;
    const char* avatar;
    size_t avatar_len;
    const char* subscribers;
    size_t subscribers_len;
} OmegaRustChannelBadge;

typedef struct OmegaRustChannelInfo {
    const char* title;
    size_t title_len;
    const char* avatar;
    size_t avatar_len;
    const char* subscribers;
    size_t subscribers_len;
    const char* banner;
    size_t banner_len;
} OmegaRustChannelInfo;

typedef struct OmegaRustChannelAbout {
    const char* name;
    size_t name_len;
    const char* description;
    size_t description_len;
    const char* joined_date;
    size_t joined_date_len;
    const char* view_count;
    size_t view_count_len;
    const char* subscribers;
    size_t subscribers_len;
} OmegaRustChannelAbout;

typedef struct OmegaRustComment {
    const char* id;
    size_t id_len;
    const char* author;
    size_t author_len;
    const char* avatar;
    size_t avatar_len;
    const char* text;
    size_t text_len;
    const char* published;
    size_t published_len;
    const char* likes;
    size_t likes_len;
    const char* replies;
    size_t replies_len;
    bool pinned;
    bool creator;
    const char* reply_token;
    size_t reply_token_len;
    bool liked;
    bool disliked;
} OmegaRustComment;

typedef struct OmegaRustCommentPageMeta {
    const char* continuation;
    size_t continuation_len;
    const char* count;
    size_t count_len;
    const char* sort_top;
    size_t sort_top_len;
    const char* sort_newest;
    size_t sort_newest_len;
    const char* create_params;
    size_t create_params_len;
    bool disabled;
} OmegaRustCommentPageMeta;

typedef struct OmegaRustCaptionCue {
    int64_t start_ms;
    int64_t end_ms;
    const char* text;
    size_t text_len;
} OmegaRustCaptionCue;

typedef struct OmegaRustAccountInfo {
    const char* name;
    size_t name_len;
    const char* handle;
    size_t handle_len;
    const char* photo;
    size_t photo_len;
} OmegaRustAccountInfo;

OmegaRustYtClient* omega_rust_yt_client_new(void);
void omega_rust_yt_client_free(OmegaRustYtClient* client);
void omega_rust_yt_client_skip(const OmegaRustYtClient* client, const char* name, size_t name_len);
void omega_rust_yt_client_clear_skipped(const OmegaRustYtClient* client);
void omega_rust_yt_client_set_capture(const OmegaRustYtClient* client, bool v);
void omega_rust_yt_client_set_quiet(const OmegaRustYtClient* client, bool v);
void omega_rust_yt_client_last_response(const OmegaRustYtClient* client, OmegaRustStrSinkFn sink, void* ctx);
void omega_rust_yt_client_refusal(const OmegaRustYtClient* client, OmegaRustStrSinkFn status_sink,
                                  void* status_ctx, OmegaRustStrSinkFn reason_sink, void* reason_ctx);
bool omega_rust_yt_client_warm_visitor(const OmegaRustYtClient* client, const OmegaRustCancel* cancel,
                                       OmegaRustStrSinkFn err_sink, void* err_ctx);

bool omega_rust_yt_player(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                          const char* only_client, size_t only_client_len, bool prefer_auth,
                          const OmegaRustDecipherOps* decipher_ops, const OmegaRustCancel* cancel,
                          const OmegaRustVideoInfoSinks* sinks, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_search(const OmegaRustYtClient* client, const char* query, size_t query_len,
                          const char* continuation, size_t continuation_len, const OmegaRustCancel* cancel,
                          const OmegaRustFeedSinks* sinks, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_playlist(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                            const char* playlist_id, size_t playlist_id_len, const OmegaRustCancel* cancel,
                            const OmegaRustFeedSinks* sinks, OmegaRustStrSinkFn title_sink, void* title_ctx,
                            OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_playlist_page(const OmegaRustYtClient* client, const char* playlist_id,
                                 size_t playlist_id_len, const char* continuation, size_t continuation_len,
                                 const OmegaRustCancel* cancel, const OmegaRustFeedSinks* sinks,
                                 OmegaRustStrSinkFn title_sink, void* title_ctx,
                                 OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_related(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                           const char* continuation, size_t continuation_len, const char* access_token,
                           size_t access_token_len, const OmegaRustCancel* cancel,
                           const OmegaRustFeedSinks* sinks, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_channel(const OmegaRustYtClient* client, const char* channel_id, size_t channel_id_len,
                           const char* continuation, size_t continuation_len, const OmegaRustCancel* cancel,
                           const OmegaRustFeedSinks* sinks,
                           void (*header_sink)(void*, const OmegaRustChannelInfo*), void* header_ctx,
                           OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_channel_about(const OmegaRustYtClient* client, const char* channel_id, size_t channel_id_len,
                                 const OmegaRustCancel* cancel,
                                 void (*about_sink)(void*, const OmegaRustChannelAbout*), void* about_ctx,
                                 OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_browse(const OmegaRustYtClient* client, const char* browse_id, size_t browse_id_len,
                          const char* continuation, size_t continuation_len, const char* access_token,
                          size_t access_token_len, const OmegaRustCancel* cancel,
                          const OmegaRustFeedSinks* sinks, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_details(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                           const char* access_token, size_t access_token_len, const OmegaRustCancel* cancel,
                           void (*meta_sink)(void*, const OmegaRustVideoDetailsMeta*),
                           void (*chapter_sink)(void*, const OmegaRustChapter*),
                           void (*channel_sink)(void*, const OmegaRustChannelBadge*), void* ctx,
                           OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_comments(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                            const char* continuation, size_t continuation_len, const char* access_token,
                            size_t access_token_len, const OmegaRustCancel* cancel,
                            void (*meta_sink)(void*, const OmegaRustCommentPageMeta*),
                            void (*item_sink)(void*, const OmegaRustComment*), void* ctx,
                            OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_fetch_captions(const char* url, size_t url_len, const char* translate_to,
                                  size_t translate_to_len, const OmegaRustCancel* cancel,
                                  void (*cue_sink)(void*, const OmegaRustCaptionCue*), void* ctx,
                                  OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_set_subscribed(const char* channel_id, size_t channel_id_len, bool subscribe,
                                  const char* access_token, size_t access_token_len,
                                  const OmegaRustCancel* cancel, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_post_comment(const char* create_params, size_t create_params_len, const char* text,
                                size_t text_len, const char* access_token, size_t access_token_len,
                                const OmegaRustCancel* cancel,
                                void (*comment_sink)(void*, const OmegaRustComment*), void* ctx,
                                OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_post_reply(const char* video_id, size_t video_id_len, const char* comment_id,
                              size_t comment_id_len, const char* text, size_t text_len,
                              const char* access_token, size_t access_token_len,
                              const OmegaRustCancel* cancel,
                              void (*comment_sink)(void*, const OmegaRustComment*), void* ctx,
                              OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_comment_action(const char* video_id, size_t video_id_len, const char* comment_id,
                                  size_t comment_id_len, const char* action, size_t action_len,
                                  const char* access_token, size_t access_token_len,
                                  const OmegaRustCancel* cancel, OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_account_info(const char* access_token, size_t access_token_len,
                                const OmegaRustCancel* cancel,
                                void (*info_sink)(void*, const OmegaRustAccountInfo*), void* ctx,
                                OmegaRustStrSinkFn err_sink, void* err_ctx);
bool omega_rust_yt_suggest(const char* query, size_t query_len, const OmegaRustCancel* cancel,
                           OmegaRustStrSinkFn str_sink, void* ctx,
                           OmegaRustStrSinkFn err_sink, void* err_ctx);

// Direct binary-encoded InnerTube responses (malloc-allocated buffer, caller frees with free()).
uint8_t* omega_rust_yt_search_bin(const OmegaRustYtClient* client, const char* query, size_t query_len,
                                  const char* continuation, size_t continuation_len,
                                  const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_browse_bin(const OmegaRustYtClient* client, const char* browse_id, size_t browse_id_len,
                                  const char* continuation, size_t continuation_len, const char* access_token,
                                  size_t access_token_len, const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_playlist_bin(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                                    const char* playlist_id, size_t playlist_id_len,
                                    const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_playlist_page_bin(const OmegaRustYtClient* client, const char* playlist_id,
                                         size_t playlist_id_len, const char* continuation,
                                         size_t continuation_len, const OmegaRustCancel* cancel,
                                         uint32_t* out_len);
uint8_t* omega_rust_yt_related_bin(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                                   const char* continuation, size_t continuation_len, const char* access_token,
                                   size_t access_token_len, const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_channel_bin(const OmegaRustYtClient* client, const char* channel_id,
                                   size_t channel_id_len, const char* continuation, size_t continuation_len,
                                   const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_comments_bin(const OmegaRustYtClient* client, const char* video_id, size_t video_id_len,
                                    const char* continuation, size_t continuation_len, const char* access_token,
                                    size_t access_token_len, const OmegaRustCancel* cancel, uint32_t* out_len);
uint8_t* omega_rust_yt_fetch_captions_bin(const char* url, size_t url_len, const char* translate_to,
                                          size_t translate_to_len, const OmegaRustCancel* cancel,
                                          uint32_t* out_len);

// Media demuxers (fMP4 + WebM).
typedef struct OmegaRustTrackInfo {
    int32_t container;
    int32_t codec;
    uint64_t track_number;
    uint32_t timescale;
    uint64_t timecode_scale;
    int64_t media_time;
    const uint8_t* codec_data;
    size_t codec_data_len;
    uint32_t width;
    uint32_t height;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t default_duration;
    uint32_t default_size;
    uint32_t default_flags;
    uint32_t fps_num;
    uint32_t fps_den;
    bool has_color;
    bool has_hdr;
    uint16_t color_primaries;
    uint16_t transfer_characteristics;
    uint16_t matrix_coefficients;
    uint8_t color_range;
    uint32_t bits_per_channel;
    uint8_t chroma_siting_horz;
    uint8_t chroma_siting_vert;
    bool has_mdcv;
    uint16_t display_primaries_x[3];
    uint16_t display_primaries_y[3];
    uint16_t white_point_x;
    uint16_t white_point_y;
    uint32_t max_luminance;
    uint32_t min_luminance;
    bool has_clli;
    uint16_t max_cll;
    uint16_t max_fall;
} OmegaRustTrackInfo;

typedef struct OmegaRustSegment {
    uint64_t offset;
    int64_t start_ms;
    uint64_t start_dts;
} OmegaRustSegment;

typedef struct OmegaRustSampleSink {
    void* ctx;
    bool (*has_batch_cb)(void* ctx);
    uint8_t* (*alloc_sample)(void* ctx, size_t len);
    void (*commit_sample)(void* ctx, int64_t pts_ms, int64_t duration_ms, bool key);
    void (*set_duration)(void* ctx, size_t rel_idx, int64_t duration_ms);
    bool (*flush_batch)(void* ctx, size_t count);
    void (*rollback)(void* ctx);
} OmegaRustSampleSink;

typedef size_t (*OmegaRustReadRawFn)(void* ctx, uint8_t* dst, size_t n);

OmegaRustDemuxer* omega_rust_demuxer_open(void* read_ctx, OmegaRustReadRawFn read_fn);
OmegaRustDemuxer* omega_rust_demuxer_resume(void* read_ctx, OmegaRustReadRawFn read_fn,
                                            const OmegaRustTrackInfo* track,
                                            const OmegaRustSegment* segment);
bool omega_rust_demuxer_read_header(OmegaRustDemuxer* demuxer);
bool omega_rust_demuxer_read_fragment(OmegaRustDemuxer* demuxer, const OmegaRustSampleSink* sink);
void omega_rust_demuxer_track(const OmegaRustDemuxer* demuxer,
                              void (*sink)(void*, const OmegaRustTrackInfo*), void* ctx);
void omega_rust_demuxer_segments(const OmegaRustDemuxer* demuxer,
                                 void (*sink)(void*, const OmegaRustSegment*), void* ctx);
void omega_rust_demuxer_error(const OmegaRustDemuxer* demuxer, OmegaRustStrSinkFn sink, void* ctx);
void omega_rust_demuxer_free(OmegaRustDemuxer* demuxer);

void omega_rust_thumb_init(const char* cache_dir, size_t cache_dir_len);
int32_t omega_rust_thumb_try_cached(const char* url, size_t url_len, char* out_buf, int32_t out_cap);
int32_t omega_rust_thumb_fetch(const char* url, size_t url_len, const OmegaRustCancel* cancel,
                               char* out_buf, int32_t out_cap);
void omega_rust_thumb_prefetch(const char* url, size_t url_len);

#ifdef __cplusplus
}
#endif
