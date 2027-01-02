#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMEGA_API __attribute__((visibility("default")))

// App version (repo VERSION file), e.g. "0.4.0".
OMEGA_API const char* omega_version(void);
// Copies a compact summary of the active TLS ciphersuite + HW AES-CE status into buf. Returns length written.
OMEGA_API int omega_tls_info(char* buf, int buf_size);

// Call first. data_dir: app data folder (keeps the cached remote config, the account token and the log
// files omega.log / omega.log.prev for bug reports).
OMEGA_API void omega_init(const char* data_dir);
// Network: fetches the repo's remote-config.json (InnerTube clients, OAuth fallback...). {"ok"} or {"error"}.
OMEGA_API char* omega_config_refresh(void);
// InnerTube hl / gl, e.g. "fr", "FR".
OMEGA_API void omega_set_locale(const char* language, const char* region);
// 1 when remote-config.json names a log service (reports.paste): "Attach the full log" is offered.
OMEGA_API int omega_report_available(void);
// Network: posts a bug report text to the paste service of the remote config: {"url","partial"} or {"error"}
// (partial: the service kept only the beginning).
OMEGA_API char* omega_report_upload(const char* text);

// Mirrors every log line to UDP host:port (dev PC) in addition to the in-memory ring.
OMEGA_API void omega_log_init_udp(const char* host, int port);
// Adds a line from the shell (managed exceptions...) to the core log.
OMEGA_API void omega_log_line(const char* text);
// Copies the last `max_lines` log lines, '\n'-separated, into buf. Returns the length written.
OMEGA_API int omega_log_tail(char* buf, int buf_size, int max_lines);
// Returns a malloc'ed UTF-8 profiling report (native timings, counters, per-thread CPU & RSS). Free with omega_free().
OMEGA_API char* omega_prof_dump(void);

typedef struct omega_player omega_player;

typedef struct {
    int32_t state;  // 0 none, 1 idle, 2 ready, 3 playing, 4 paused
    int32_t eos;
    int64_t position_ms;
    int64_t video_queued_ms;
    int64_t audio_queued_ms;
    int64_t video_submitted_ms;
    int64_t audio_submitted_ms;
    uint32_t stalls;
    uint32_t errors;
    int64_t duration_ms;
    int32_t reconnecting;    // a stream is retrying after a network error
    uint32_t dropped_frames; // video frames dropped by the TV decoder/renderer
    int32_t dsp_bits;        // active PCM DSP depth (32/24/16), or 0 for TV HW passthrough
    int32_t dsp_hf;          // HF band extension: 0 off/bypass, 1 16kHz->20kHz, 2 12kHz SWB->20kHz
    uint32_t video_bitrate_kbps; // rolling 1-second encoded video bitrate (kb/s)
    int32_t seeking;             // 1 while a seek is pending completion
    uint32_t dropped_video_catchup; // video frames dropped by ESPlayer for A/V catch-up
    uint32_t dropped_audio_catchup; // audio frames dropped by ESPlayer for A/V catch-up
} omega_player_stats;

// Resolves a YouTube video id (InnerTube), picks the best video <= max_height + AAC, and starts playing.
// codecs: comma-separated preference among "avc1" (H.264), "vp9", "av01" (AV1); NULL/empty = "avc1,vp9".
// At equal resolution and fps the first listed codec wins; if the TV refuses a codec the next one is tried.
// Blocking (network): call it off the UI thread. Returns NULL on failure; the reason is in the log.
// start_ms > 0 resumes at that position. audio_track: audio track id ("fr.3") or language ("fr") for videos
// with several audio languages; NULL/empty or not offered = the default (original) track.
OMEGA_API omega_player* omega_player_create_youtube(void* ecore_wl2_window, int width, int height, const char* video_id,
                                                    int max_height, const char* codecs, int64_t start_ms,
                                                    const char* audio_track);
// Pre-resolves InnerTube VideoInfo for video_id into a short-lived cache consumed by the next
// omega_player_create_youtube call. Blocking (network): call off the UI thread.
OMEGA_API void omega_yt_preload(const char* video_id);
// Makes every omega_player_create_youtube call started before it give up as soon as possible (returns NULL):
// Back / another video picked while a player is still loading.
OMEGA_API void omega_player_cancel_pending(void);
// Loads (compiling and caching it on the first run) the player JS used to decipher TV client streams.
// Blocking: call off the UI thread, e.g. once the home feed is on screen.
OMEGA_API void omega_yt_prewarm_decipher(void);
OMEGA_API void omega_yt_prewarm_visitor(void);

// Scoped cancellation for native calls (page-exit cancellation).
// A token created by omega_cancel_create() is attached to the current thread around a native call via
// omega_cancel_enter(tok) / omega_cancel_leave(), and aborted from any thread via omega_cancel_trigger(tok).
OMEGA_API void* omega_cancel_create(void);
OMEGA_API void omega_cancel_trigger(void* token);
OMEGA_API void omega_cancel_destroy(void* token);
OMEGA_API void omega_cancel_enter(void* token);
OMEGA_API void omega_cancel_leave(void);
// Why the last omega_player_create_youtube returned NULL: {"kind","status","reason","detail","signedIn"}.
// kind: login | age | upcoming | unplayable | unavailable | rate_limited | http | network | formats | player | other;
// status: YouTube's playabilityStatus ("LOGIN_REQUIRED"...) or "HTTP_<code>"; reason: YouTube's own message
// (in the request language), may be empty; detail: technical error. Release with omega_free().
OMEGA_API char* omega_player_last_error(void);
// Video qualities of a YouTube player (best variant per height, same codec preference as at creation):
// {"current":{"width","height","fps","codec"},"available":[{...}, ...],"live":bool,"title"} (highest first),
// codec = "avc1" | "vp9" | "av01". Also "description", "views" (raw count), "channelId",
// "audioTracks":[{"id","name","default"}] (empty for single-track videos), "audioTrack": the playing id,
// "captions":[{"url","lang","name","auto","translatable"}], "translations":[{"code","name"}].
// Release with omega_free(). {"available":[]} for a URL player.
OMEGA_API char* omega_player_formats(omega_player* player);
OMEGA_API void omega_player_toggle_pause(omega_player* player);
// Seeks to position_ms (video decoding restarts from the preceding keyframe). Blocking for a few hundred ms.
OMEGA_API int omega_player_seek(omega_player* player, int64_t position_ms);
// Playback speed (0.5 .. 2.0), audio kept (pitch handled by the TV player).
OMEGA_API int omega_player_set_rate(omega_player* player, double rate);
OMEGA_API void omega_set_default_playback_rate(double rate);
// Audio/Bluetooth/HDMI lip-sync offset in ms (> 0 delays video to match lagged external audio).
OMEGA_API void omega_set_default_audio_delay(int delay_ms);
OMEGA_API void omega_player_set_audio_delay(omega_player* player, int delay_ms);
// Queries BlueZ MediaTransport1.Delay over system D-Bus; returns >0 active BT delay in ms, 0 if no A2DP stream active, or -1 if D-Bus unavailable.
OMEGA_API int omega_bt_audio_delay_ms(void);
OMEGA_API void omega_player_get_stats(omega_player* player, omega_player_stats* out);
// Stops playback and releases the TV decoder immediately without freeing `player`; safe while another call drains.
OMEGA_API void omega_player_stop(omega_player* player);
OMEGA_API void omega_player_destroy(omega_player* player);

// ---- YouTube data (blocking network calls: use from a worker thread) ----
// Bulk responses (feeds, comments, captions) return a malloc'ed little-endian binary buffer whose byte length is
// written to *out_len (release with omega_free()):
//   Header byte 0: 0 = error followed by u32 len + UTF-8 error string; 1 = ok followed by payload fields.
//   Strings are u32 byte_len + raw UTF-8 bytes (no NUL terminator).
//   Feed payload:    continuation, title, avatar, subscribers, u32 items_n + FeedItem[], u32 highlights_n + FeedItem[],
//                    u32 shelves_n + {title, continuation, u32 items_n + FeedItem[]}[].
//     FeedItem:      video_id, title, channel, duration, views, published, thumbnail, playlist_id, kind, u8 is_live,
//                    i32 watched_percent.
//   Comment payload: continuation, count, sort_top, sort_newest, create_params, u8 disabled, u32 items_n + Comment[].
//     Comment:       id, author, avatar, text, published, likes, replies, reply_token,
//                    u8 flags (bit0=pinned, bit1=creator, bit2=liked, bit3=disliked).
//   Caption payload: u32 cues_n + {i64 start_ms, i64 end_ms, text}[].
// Smaller endpoints return malloc'ed UTF-8 JSON strings (release with omega_free()).
OMEGA_API uint8_t* omega_yt_search(const char* query, const char* continuation, uint32_t* out_len);
OMEGA_API char* omega_yt_suggest(const char* query);
// Signed-in feed (TV client): browse_id FEwhat_to_watch | FEsubscriptions | FEhistory (binary Feed payload).
OMEGA_API uint8_t* omega_yt_browse(const char* browse_id, const char* continuation, uint32_t* out_len);
// The (up to 25) videos after video_id in playlist_id (playlist or mix): binary Feed payload (with title).
OMEGA_API uint8_t* omega_yt_playlist(const char* video_id, const char* playlist_id, uint32_t* out_len);
// A whole playlist in order (paged): binary Feed payload (with title on the first page).
OMEGA_API uint8_t* omega_yt_playlist_page(const char* playlist_id, const char* continuation, uint32_t* out_len);
// Related videos of video_id (player suggestions): binary Feed payload.
OMEGA_API uint8_t* omega_yt_related(const char* video_id, const char* continuation, uint32_t* out_len);
// Watch-page details: {"channelId","channel","channelAvatar","subscribers","date","likeCount","subscribed":1|0|-1,"chapters":[...],"channels":[{"id","name","avatar","subscribers"}]} or {"error"}.
OMEGA_API char* omega_yt_details(const char* video_id);
// As the signed-in account: (un)subscribe. {"ok":true} or {"error"}.
OMEGA_API char* omega_yt_subscribe(const char* channel_id, int subscribe);
// A channel's videos (newest first): binary Feed payload (with title, avatar, subscribers on the first page).
OMEGA_API uint8_t* omega_yt_channel(const char* channel_id, const char* continuation, uint32_t* out_len);
// A channel's about info: {"name","description","joinedDate","viewCount","subscribers"} or {"error"}.
OMEGA_API char* omega_yt_channel_about(const char* channel_id);
// Comments of a video, continuation NULL/empty = first page (top comments), or an item's replyToken for its replies:
// binary Comment payload.
OMEGA_API uint8_t* omega_yt_comments(const char* video_id, const char* continuation, uint32_t* out_len);
// As the signed-in account: {"ok":true,"comment":{...} or null} or {"error"}.
OMEGA_API char* omega_yt_post_comment(const char* create_params, const char* text);
// A reply in the thread of comment_id (a top-level comment): as omega_yt_post_comment.
OMEGA_API char* omega_yt_post_reply(const char* video_id, const char* comment_id, const char* text);
// action: like, unlike, dislike, undislike. {"ok":true} or {"error"}.
OMEGA_API char* omega_yt_comment_action(const char* video_id, const char* comment_id, const char* action);
// Subtitles: a caption track URL (from omega_player_formats), machine-translated to translate_to when not
// NULL/empty: binary Caption payload.
OMEGA_API uint8_t* omega_yt_captions(const char* url, const char* translate_to, uint32_t* out_len);
// SponsorBlock: {"segments":[{"category","start","end"}]} (seconds) or {"error"}.
OMEGA_API char* omega_sb_segments(const char* video_id);
OMEGA_API void omega_free(void* p);

// ---- Google account (OAuth device flow) ----
// {"signedIn":bool} (whether an active account is signed in)
OMEGA_API char* omega_auth_status(void);
// {"deviceCode","userCode","verificationUrl","qrUrl","interval","expiresIn"} or {"error"}
OMEGA_API char* omega_auth_begin(void);
// {"status":"pending|slow_down|done|denied|expired|failed","error":"..."}; on "done" a new account is added
// and becomes active.
OMEGA_API char* omega_auth_poll(const char* device_code);
// Removes the active account; the next one (if any) becomes active.
OMEGA_API void omega_auth_sign_out(void);
// Network: the active account {"name","handle","photo"} or {"error"}.
OMEGA_API char* omega_auth_account(void);
// All signed-in accounts for the picker: {"accounts":[{"id","name","handle","photo","active"}]}.
OMEGA_API char* omega_auth_accounts(void);
// Makes the account with this id active: {"ok":true} or {"error"}.
OMEGA_API char* omega_auth_switch(const char* id);

// ---- Thumbnail HTTP/2 fetcher + LRU disk cache ----
// Initializes the bounded LRU thumbnail cache under `<cache_dir>/thumbs`.
OMEGA_API void omega_thumb_init(const char* cache_dir);
// Fast O(1) in-memory lookup: writes NUL-terminated local path into `buf` and returns byte length, or 0 on miss.
OMEGA_API int omega_thumb_try_cached(const char* url, char* buf, int buf_size);
// Fetches `url` over the shared HTTP/2 pool (coalescing concurrent calls), caches it, and writes local path into `buf`.
OMEGA_API int omega_thumb_fetch(const char* url, char* buf, int buf_size);
// Fire-and-forget background prefetch over the shared HTTP/2 pool.
OMEGA_API void omega_thumb_prefetch(const char* url);

// ---- Direct Wayland subsurface HUD (Stats for Nerds) ----
OMEGA_API void omega_hud_update(void* ecore_window, const char* text, float opacity);
OMEGA_API void omega_hud_hide(void);
OMEGA_API void omega_hud_destroy(void);

#ifdef __cplusplus
}
#endif
