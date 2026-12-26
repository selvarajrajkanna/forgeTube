#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "audio/dsp.h"
#include "media/demuxer.h"
#include "net/http.h"
#include "player/esplayer_api.h"

namespace omega {

struct PlayerConfig {
    void* window = nullptr;  // Ecore_Wl2_Window*
    int width = 1920, height = 1080;
    std::string video_url, audio_url;
    net::Headers stream_headers;      // sent with every media request (e.g. YouTube User-Agent)
    int fps = 30;
    int video_width = 0, video_height = 0;  // fallback coded dimensions if container omits them
    int max_width = 3840, max_height = 2160;
    int64_t audio_bitrate = 128000;
    int64_t duration_ms = 0;          // 0: derive from the stream index
    int64_t start_ms = 0;             // resume position (set before prepare: no flash of the beginning)
    // Live broadcast: the URLs are numbered-segment streams (net::LiveReader); no index, no seek.
    bool live = false;
    int live_behind_segments = 3;     // start this many segments (~5 s each) behind the live edge
    // Re-resolves expired stream URLs (YouTube URLs live ~6 h) and their matching stream headers.
    // retry_cooldown_ms sets how long Player::fresh_url() waits before re-refreshing if the new URL is also refused.
    std::function<bool(std::string& video_url, std::string& audio_url, net::Headers& stream_headers,
                       int& retry_cooldown_ms)> refresh_urls;
    std::string app_id, app_version;  // reported to the TV resource manager
    std::string app_type = "MSE";     // empty: skip esplusplayer_set_app_info
    std::string app_runtitle;         // optional runtitle passed via esplusplayer_set_app_info_ex
    bool use_video = true, use_audio = true, use_display = true;
    bool audio_dsp = true;          // decode Opus/AAC to float, sync-resample to 48 kHz, linear loudness -> PCM
    bool has_audio_loudness = false;
    double audio_loudness_db = 0.0; // YouTube audioConfig.loudnessDb relative to -14 LUFS
    int64_t audio_delay_ms = 0;     // initial A/V sync offset applied from Packet 0
    bool is_hdr = false;
    int hdr_mode = 0;               // 0 None, 1 HDR10, 2 HLG
    int64_t max_queue_ms = 60000;   // demuxed read-ahead per stream (~15 MiB at 1080p; capped by max_queue_bytes on 4K)
    size_t max_queue_bytes = 48u << 20;  // ...and its memory cap (~12-18 s of 4K60, full 60 s of 1080p)
    int64_t feed_ahead_ms = 6000;   // how far ahead of the playback clock we submit to ESPlayer
    double playback_rate = 1.0;     // initial playback speed applied right after esplusplayer_start()
    int refusal_budget_ms = 1500;   // startup 403/410 retry budget before switching player client
    int startup_no_refresh_ms = 0;  // minimum byte-0 403 wait before refresh_url()
    int startup_ad_wait_ms = 0;     // known remaining pre-roll ad lock window
    std::function<bool()> cancel_check;  // true: the caller no longer wants this player (aborts start())
};

struct PlayerStats {
    int state;                   // esp::State
    int64_t position_ms;
    int64_t video_queued_ms, audio_queued_ms;
    int64_t video_submitted_ms, audio_submitted_ms;
    uint32_t stalls;             // playback clock stopped advancing while PLAYING
    uint32_t errors;
    int eos;
    int64_t duration_ms;
    int reconnecting;  // a stream is retrying after a network error
    uint32_t dropped_frames;
    int32_t dsp_bits;            // 32/24/16 PCM output, or 0 for TV HW passthrough
    int32_t dsp_hf;              // 0 off/bypass, 1 16 kHz->20 kHz, 2 12 kHz SWB->20 kHz
    uint32_t video_bitrate_kbps; // rolling 1-second encoded video bitrate (kb/s)
    int32_t seeking;             // 1 while a seek is pending completion
    uint32_t dropped_video_catchup; // video frames dropped by ESPlayer for A/V catch-up
    uint32_t dropped_audio_catchup; // audio frames dropped by ESPlayer for A/V catch-up
};

// Plays one DASH video track + one audio track (fragmented MP4 or WebM over HTTP) with ESPlayer.
class Player {
public:
    using Clock = std::chrono::steady_clock;
    explicit Player(PlayerConfig cfg);
    ~Player();

    bool start();
    // Stops playback and releases the TV decoder at once (audio ends immediately); idempotent, also run by ~Player().
    void stop();
    void toggle_pause();
    // Jumps to the keyframe segment at or before `ms`. Returns false if not seekable (yet).
    bool seek(int64_t ms);
    bool set_rate(double rate);
    void set_audio_delay_ms(int64_t ms) { audio_delay_ms_ = ms; }
    PlayerStats stats();
    const media::TrackInfo& video_info() const { return video_.info; }
    const std::string& error() const { return error_; }
    // start() failed because YouTube kept refusing a stream (403/410), not a network or codec issue.
    bool stream_refused() const { return stream_refused_.load(std::memory_order_relaxed); }

private:
    struct alignas(64) Track {
        esp::StreamType type;
        std::string url;
        std::string base_url;
        net::Headers stream_headers;
        Clock::time_point last_refresh{};
        bool refresh_delivered = false;  // guarded by refresh_mutex_; true once this track has received last_refresh
        media::TrackInfo info;
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<media::Sample> queue;
        std::atomic<int64_t> queued_ms{0};
        size_t queued_bytes = 0;
        std::atomic<uint64_t> buffer_wake_seq{0};
        bool demux_done = false;
        std::atomic<bool> demux_ready{false};
        std::atomic<bool> ready_to_feed{false};
        std::atomic<bool> packet_fed{false};
        std::atomic<int64_t> wake_pos_ms{INT64_MAX};  // feed_loop is blocked until position_ms_ >= wake_pos_ms
        std::atomic<bool> active{true};  // cleared to stop this track's threads (seek)
        std::atomic<bool> reconnecting{false};
        std::vector<media::Segment> segments;
        std::shared_ptr<media::SamplePool> pool;
        std::atomic<int64_t> submitted_ms{0};
        std::mutex source_mu;
        net::StreamSource* active_source = nullptr;  // owned by demux_loop; guarded by source_mu
        std::shared_ptr<net::CancelToken> refresh_cancel;  // guarded by source_mu
        std::thread demux_thread, feed_thread;
    };

    void abort_track_source(Track& t);
    void demux_loop(Track& t, media::Demuxer* reader, net::StreamSource* source);
    void start_track(Track& t, media::Demuxer* reader, net::StreamSource* source);
    void stop_track(Track& t);
    void attach_hooks(Track& t, net::StreamSource& source);
    void push_samples(Track& t, std::deque<media::Sample>& samples);
    net::StreamSource::RefreshedUrl fresh_url(Track& t);
    bool submit_es_packet(Track& t, esp::StreamType type, const uint8_t* data, size_t size, int64_t pts_ms,
                          int64_t duration_ms);
    void teardown_esp();
    void feed_loop(Track& t);
    void control_loop();
    void notify_track(Track& t);
    void mark_track_demuxed(Track& t);
    void mark_track_fed(Track& t);
    void confirm_active_dsp();

    static void on_error(int err, void* self);
    static void on_buffer_status(esp::StreamType type, esp::BufferStatus status, void* self);
    static void on_eos(void* self);
    static void on_ready_to_prepare(esp::StreamType type, void* self);
    static void on_prepare_done(bool ok, void* self);
    static void on_resource_conflicted(void* self);
    static void on_ready_to_seek(esp::StreamType type, uint64_t time_ms, void* self);
    static void on_seek_done(void* self);
    static void on_video_frame_dropped(uint64_t count, void* self);
    static void on_sound_focus_changed(void* stream_info, int focus_mask, int focus_state,
                                       int reason, int sound_behavior, const char* extra_info, void* self);

    PlayerConfig cfg_;
    const esp::Api* api_ = nullptr;
    std::mutex ctrl_mutex_;  // serializes handle_ access (start/pause/rate/seek/get_playing_time/teardown)
    esp::Handle handle_ = nullptr;
    esp::State last_state_ = esp::STATE_NONE;
    void* sound_stream_info_ = nullptr;
    std::string error_;
    std::atomic<bool> stream_refused_{false};

    bool has_color_info_ = false;
    esp::ESMatroskaColor color_info_{};
    std::unique_ptr<audio::Pipeline> audio_dsp_;

    Track video_, audio_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopped_{false};
    std::atomic<bool> shutting_down_esp_{false};
    std::atomic<double> playback_rate_{1.0};
    std::atomic<int32_t> dsp_bits_{0}, dsp_hf_{0};
    std::atomic<bool> prepared_{false}, prepare_failed_{false}, start_failed_{false}, runtime_failed_{false},
                      paused_{false}, eos_{false}, dsp_confirmed_{false}, paused_by_focus_{false},
                      buffering_paused_{false};
    std::mutex state_mutex_;
    std::condition_variable state_cv_;
    std::atomic<uint32_t> errors_{0}, stalls_{0}, dropped_frames_{0}, video_bitrate_kbps_{0};
    alignas(64) std::atomic<int64_t> position_ms_{0};
    std::thread control_thread_;
    std::mutex seek_mutex_;
    std::atomic<int64_t> feed_from_ms_{0};  // audio samples before this are dropped after a seek
    std::atomic<int64_t> duration_ms_{0};
    int64_t live_base_ms_ = 0;  // live: absolute broadcast time of our playback position 0
    std::atomic<int64_t> stall_grace_until_ms_{0};
    std::atomic<bool> seek_pending_{false};
    std::atomic<int64_t> audio_delay_ms_{0};
    std::mutex refresh_mutex_;
    int refresh_cooldown_ms_ = 15000;  // guarded by refresh_mutex_
    std::atomic<int64_t> started_at_ms_{0};
    std::atomic<int64_t> prepare_started_us_{0};
    std::atomic<int64_t> seek_started_us_{0};
};

}  // namespace omega
