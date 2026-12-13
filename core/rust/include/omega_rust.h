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
} OmegaRustStreamHooks;

// Process-wide initialization & utilities.
void omega_rust_net_init(const char* cacert_pem, size_t cacert_len, OmegaRustLogFn logger,
                         OmegaRustProfUsFn prof_us, OmegaRustProfCountFn prof_count);
void omega_rust_net_warmup(void);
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
uint64_t omega_rust_range_position(const OmegaRustRangeReader* reader);
int64_t omega_rust_range_total_size(const OmegaRustRangeReader* reader);
const char* omega_rust_range_url(const OmegaRustRangeReader* reader, size_t* out_len);
const char* omega_rust_range_error(const OmegaRustRangeReader* reader, size_t* out_len);
bool omega_rust_range_refused(const OmegaRustRangeReader* reader);
void omega_rust_range_free(OmegaRustRangeReader* reader);

// LiveReader (numbered segments over HTTP/3 + HTTP/2 + HTTP/1.1).
int64_t omega_rust_live_head_sequence(const char* url, size_t url_len,
                                      const OmegaRustHeader* headers, size_t header_count,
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

#ifdef __cplusplus
}
#endif
