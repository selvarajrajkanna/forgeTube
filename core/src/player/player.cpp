#include "player/player.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "net/http.h"
#include "util/log.h"
#include "util/prof.h"

namespace omega {
namespace {

using Clock = std::chrono::steady_clock;

const char* stream_name(esp::StreamType t) { return t == esp::STREAM_VIDEO ? "video" : "audio"; }

int64_t ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Enables ARM hardware Flush-to-Zero (FPSCR.FZ / FPCR.FZ, bit 24) on the audio DSP thread so
// decaying EMAs and quiet audio tails (< 1.17e-38, -758 dB) never trigger slow scalar VFP subnormal traps.
void enable_fp_flush_to_zero() {
#if defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= (1ULL << 24);
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__) && defined(__ARM_FP)
    uint32_t fpscr = 0;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr |= (1u << 24);
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr));
#endif
}

bool video_mime(media::Codec c, esp::VideoMime& out) {
    switch (c) {
        case media::Codec::H264: out = esp::VIDEO_H264; return true;
        case media::Codec::VP9: out = esp::VIDEO_VP9; return true;
        case media::Codec::AV1: out = esp::VIDEO_AV1; return true;
        default: return false;
    }
}

bool audio_mime(media::Codec c, esp::AudioMime& out) {
    switch (c) {
        case media::Codec::AAC: out = esp::AUDIO_AAC; return true;
        case media::Codec::Opus: out = esp::AUDIO_OPUS; return true;
        default: return false;
    }
}

esp::AudioMime pcm_mime(int bits) {
    switch (bits) {
        case 32: return esp::AUDIO_PCM_S32LE;
        case 24: return esp::AUDIO_PCM_S24LE;
        default: return esp::AUDIO_PCM_S16LE;
    }
}

// Separate range sizes so audio (~16-20 KB/s) never blasts 4-8 MiB over Wi-Fi while 4K video fetches its first keyframe.
// Audio uses 256 KiB (~16 s of Opus, strictly below max_queue_ms) so RangeReader drains each range in one short burst
// and closes the HTTP stream cleanly instead of holding an idle stream open mid-body while the queue sleeps or is paused.
constexpr uint64_t kVideoRangeBytes = 4 * 1024 * 1024;
constexpr uint64_t kVideoSeekFirstBytes = 2 * 1024 * 1024;
constexpr uint64_t kAudioRangeBytes = 256 * 1024;
constexpr uint64_t kVideoResumeProbeBytes = 256 * 1024;
constexpr uint64_t kAudioResumeProbeBytes = 64 * 1024;

inline uint64_t track_range_bytes(esp::StreamType t) {
    return t == esp::STREAM_VIDEO ? kVideoRangeBytes : kAudioRangeBytes;
}

inline uint64_t track_resume_probe_bytes(esp::StreamType t) {
    return t == esp::STREAM_VIDEO ? kVideoResumeProbeBytes : kAudioResumeProbeBytes;
}

// -1: probe 32->24->16->0 (Off), >0: verified TV PCM bit depth, 0: TV explicitly rejected all PCM modes (HW bypass).
std::atomic<int> g_cached_pcm_bits{-1};

}  // namespace

Player::Player(PlayerConfig cfg) : cfg_(std::move(cfg)) {
    video_.type = esp::STREAM_VIDEO;
    video_.url = cfg_.video_url;
    video_.base_url = cfg_.video_url;
    video_.stream_headers = cfg_.stream_headers;
    audio_.type = esp::STREAM_AUDIO;
    audio_.url = cfg_.audio_url;
    audio_.base_url = cfg_.audio_url;
    audio_.stream_headers = cfg_.stream_headers;
    audio_delay_ms_ = cfg_.audio_delay_ms;
    playback_rate_.store(cfg_.playback_rate > 0.0 ? cfg_.playback_rate : 1.0, std::memory_order_relaxed);
}

void Player::teardown_esp() {
    esp::Handle h = nullptr;
    void* ssi = nullptr;
    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        shutting_down_esp_.store(true, std::memory_order_release);
        h = handle_;
        handle_ = nullptr;
        last_state_ = esp::STATE_NONE;
        ssi = sound_stream_info_;
        sound_stream_info_ = nullptr;
    }
    if (h) {
        api_->stop(h);
        api_->close(h);
        api_->destroy(h);
    }
    if (ssi && api_ && api_->destroy_sound_stream_info) {
        api_->destroy_sound_stream_info(ssi);
    }
    esp::set_display_wake_lock(false);
}

void Player::abort_track_source(Track& t) {
    std::lock_guard<std::mutex> lock(t.source_mu);
    if (t.active_source) t.active_source->abort();
    if (t.refresh_cancel) t.refresh_cancel->abort();
}

// Idempotent. Order matters: the decoder must stop first (< 50 ms) so audio never outlives the screen, even
// when a demux thread is still blocked on a slow socket; those sockets are aborted so they wake at once.
void Player::stop() {
    if (stopped_.exchange(true)) return;
    if (prepared_.load(std::memory_order_relaxed)) {
        const uint32_t drops = dropped_frames_.load(std::memory_order_relaxed);
        const uint32_t st = stalls_.load(std::memory_order_relaxed);
        const uint32_t errs = errors_.load(std::memory_order_relaxed);
        if (drops > 0 || st > 0 || errs > 0) {
            OLOG("player summary: %s %ux%u + %s (PCM%d) pos=%lld/%lld ms drop=%u stalls=%u err=%u",
                 media::codec_name(video_.info.codec), video_.info.width, video_.info.height,
                 media::codec_name(audio_.info.codec), dsp_bits_.load(std::memory_order_relaxed),
                 static_cast<long long>(position_ms_.load(std::memory_order_relaxed)),
                 static_cast<long long>(duration_ms_.load(std::memory_order_relaxed)), drops, st, errs);
        }
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        running_ = false;
    }
    state_cv_.notify_all();
    for (Track* t : {&video_, &audio_}) {
        {
            std::lock_guard<std::mutex> lock(t->mutex);
            t->active = false;
        }
        t->cv.notify_all();
        abort_track_source(*t);
    }
    // Wait for any in-flight seek() to unwind (it sees running_ == false and exits) before joining/destroying.
    std::lock_guard<std::mutex> seek_lock(seek_mutex_);
    if (control_thread_.joinable()) control_thread_.join();
    for (Track* t : {&video_, &audio_}) {
        if (t->feed_thread.joinable()) t->feed_thread.join();
    }
    teardown_esp();
    for (Track* t : {&video_, &audio_}) {
        if (t->demux_thread.joinable()) t->demux_thread.join();
        std::lock_guard<std::mutex> lock(t->mutex);
        t->queue.clear();
        t->queued_ms = 0;
        t->queued_bytes = 0;
        t->pool.reset();
    }
}

Player::~Player() {
    stop();
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

bool Player::start() {
    api_ = esp::api();
    if (!api_) {
        error_ = "libesplusplayer.so unavailable";
        return false;
    }
    auto is_cancelled = [this]() { return cfg_.cancel_check && cfg_.cancel_check(); };
    if (is_cancelled()) {
        error_ = "cancelled";
        return false;
    }

    // Open the HTTP streams and parse their init segments first: ESPlayer needs codec info before prepare.
    struct Source {
        Track* track;
        std::unique_ptr<net::StreamSource> http;
        std::unique_ptr<media::Demuxer> reader;
    };
    std::vector<Source> sources;
    if (cfg_.use_video) sources.push_back({&video_, nullptr, nullptr});
    if (cfg_.use_audio) sources.push_back({&audio_, nullptr, nullptr});
    // Live: both tracks start at the same segment number, a few segments behind the newest one.
    int64_t live_seq = -1;
    if (cfg_.live) {
        std::string err;
        int64_t head = net::LiveReader::head_sequence(cfg_.use_video ? video_.url : audio_.url, cfg_.stream_headers, err);
        if (head < 0) {
            error_ = err;
            return false;
        }
        live_seq = std::max<int64_t>(0, head - cfg_.live_behind_segments);
    }
    std::deque<media::Sample> first_samples[2];  // live: first fragment of each source, read up front
    struct OpenResult {
        bool ok = false;
        bool refused = false;
        std::string error;
    };
    OpenResult results[2];
    auto open_source = [&](size_t idx) {
        Source& src = sources[idx];
        Track& t = *src.track;
        std::string init_url;
        net::Headers init_headers;
        {
            std::lock_guard<std::mutex> lock(t.mutex);
            init_url = t.url;
            init_headers = t.stream_headers;
        }
        if (cfg_.live) src.http = std::make_unique<net::LiveReader>(init_url, init_headers, live_seq);
        else src.http = std::make_unique<net::RangeReader>(init_url, init_headers, track_range_bytes(t.type), 0,
                                                           t.type == esp::STREAM_VIDEO,
                                                           cfg_.start_ms > 0 ? track_resume_probe_bytes(t.type) : 0);
        {
            // Opening: fresh URLs on 403/410, but give up soon if the stream stays refused (the caller then
            // tries another player client); start_track() puts the playback hooks back. Cancellable.
            net::StreamSource::Hooks hooks;
            hooks.aborted = [is_cancelled] { return is_cancelled(); };
            hooks.track_kind = (t.type == esp::STREAM_VIDEO) ? 1 : 2;
            if (!cfg_.live) {
                hooks.refresh_url = [this, &t] { return fresh_url(t); };
                hooks.refusal_budget_ms = cfg_.refusal_budget_ms;
                hooks.startup_no_refresh_ms = cfg_.startup_no_refresh_ms;
                hooks.startup_ad_wait_ms = cfg_.startup_ad_wait_ms;
            }
            src.http->set_hooks(std::move(hooks));
        }
        net::StreamSource* http = src.http.get();
        {
            const auto hdr_t0 = Clock::now();
            src.reader = media::open_demuxer([http](void* dst, size_t n) { return http->read(dst, n); });
            const bool hdr_ok = src.reader->read_header();
            const auto hdr_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - hdr_t0).count();
            if (t.type == esp::STREAM_VIDEO) {
                OMEGA_PROF_US("demux.video.header", hdr_us);
            } else {
                OMEGA_PROF_US("demux.audio.header", hdr_us);
            }
            if (!hdr_ok) {
                results[idx].refused = http->refused();
                results[idx].error = std::string(stream_name(t.type)) + " demux: " + src.reader->error() +
                                     (http->error().empty() ? "" : " / http: " + http->error());
                return;
            }
        }
        t.info = src.reader->track();
        t.segments = src.reader->take_segments();
        if (cfg_.live && !src.reader->read_fragment(first_samples[&t == &video_ ? 0 : 1])) {
            results[idx].error = std::string(stream_name(t.type)) + " live: no first segment (" + src.reader->error() + ")";
            return;
        }
        {
            std::lock_guard<std::mutex> lock(t.mutex);
            if (t.url == init_url) t.url = http->url();  // keep redirected edge URL unless concurrently refreshed
        }
        results[idx].ok = true;
    };
    if (sources.size() > 1) {
        net::CancelToken* parent_cancel = net::CancelScope::current();
        std::thread second([&] {
            net::CancelScope cancel_scope(parent_cancel);
            open_source(1);
        });
        open_source(0);
        second.join();
    } else if (!sources.empty()) {
        open_source(0);
    }
    if (is_cancelled()) {
        error_ = "cancelled";
        return false;
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        if (!results[i].ok) {
            stream_refused_ = results[i].refused;
            error_ = results[i].error;
            return false;
        }
    }
    esp::VideoMime vmime = esp::VIDEO_H264;
    esp::AudioMime amime = esp::AUDIO_AAC;
    if ((cfg_.use_video && !video_mime(video_.info.codec, vmime)) ||
        (cfg_.use_audio && !audio_mime(audio_.info.codec, amime))) {
        error_ = std::string("unsupported codecs: video ") + media::codec_name(video_.info.codec) + ", audio " +
                 media::codec_name(audio_.info.codec) + " (expected H.264/VP9/AV1 + Opus/AAC)";
        return false;
    }

    const int cached = g_cached_pcm_bits.load();
    std::vector<int> audio_candidates = {0};
    std::unique_ptr<audio::Pipeline> dsp;
    if (cfg_.use_audio && cfg_.audio_dsp) {
        if (cached != 0) {
            const int init_bits = cached > 0 ? cached : 32;
            dsp = std::make_unique<audio::Pipeline>();
            OMEGA_PROF("dsp.init");
            if (dsp->init(audio_.info, cfg_.has_audio_loudness, cfg_.audio_loudness_db, init_bits)) {
                if (cached > 0) {
                    audio_candidates = {cached, 0};
                } else {
                    audio_candidates = {32, 24, 16, 0};
                }
            } else {
                OLOG("audio dsp: init failed, falling back to TV HW decoder");
                dsp.reset();
            }
        }
    }
    auto rewind_sources = [&]() -> bool {
        auto attach_open_hooks = [&](Track& t, net::StreamSource& src) {
            net::StreamSource::Hooks hooks;
            hooks.aborted = [is_cancelled] { return is_cancelled(); };
            hooks.track_kind = (t.type == esp::STREAM_VIDEO) ? 1 : 2;
            if (!cfg_.live) {
                hooks.refresh_url = [this, &t] { return fresh_url(t); };
                hooks.refusal_budget_ms = cfg_.refusal_budget_ms;
                hooks.startup_no_refresh_ms = cfg_.startup_no_refresh_ms;
                hooks.startup_ad_wait_ms = cfg_.startup_ad_wait_ms;
            }
            src.set_hooks(std::move(hooks));
        };
        for (size_t i = 0; i < sources.size(); ++i) {
            Track& t = *sources[i].track;
            std::string url;
            net::Headers headers;
            {
                std::lock_guard<std::mutex> lock(t.mutex);
                url = t.url;
                headers = t.stream_headers;
            }
            if (cfg_.live) {
                sources[i].http = std::make_unique<net::LiveReader>(url, headers, live_seq);
                attach_open_hooks(t, *sources[i].http);
            } else if (!t.segments.empty()) {
                const media::Segment& seg = t.segments.front();
                sources[i].http = std::make_unique<net::RangeReader>(url, headers, track_range_bytes(t.type),
                                                                     seg.offset, t.type == esp::STREAM_VIDEO);
                attach_open_hooks(t, *sources[i].http);
                net::StreamSource* http = sources[i].http.get();
                sources[i].reader = media::resume_demuxer(
                    [http](void* dst, size_t n) { return http->read(dst, n); },
                    t.info, seg);
                continue;
            } else {
                sources[i].http = std::make_unique<net::RangeReader>(url, headers, track_range_bytes(t.type), 0,
                                                                     t.type == esp::STREAM_VIDEO);
                attach_open_hooks(t, *sources[i].http);
            }
            net::StreamSource* http = sources[i].http.get();
            sources[i].reader = media::open_demuxer([http](void* dst, size_t n) { return http->read(dst, n); });
            if (!sources[i].reader->read_header()) {
                stream_refused_.store(http->refused(), std::memory_order_relaxed);
                return false;
            }
            if (cfg_.live) {
                auto& dst = first_samples[&t == &video_ ? 0 : 1];
                dst.clear();
                if (!sources[i].reader->read_fragment(dst)) return false;
            }
        }
        return true;
    };

    auto await_prepare = [&](int net_wait_ms, int feed_wait_ms, int esp_wait_ms) -> std::pair<bool, bool> {
        const auto net_deadline = Clock::now() + std::chrono::milliseconds(net_wait_ms);
        Clock::time_point feed_deadline{};
        Clock::time_point esp_deadline{};
        auto tracks_demuxed = [&] {
            return (!cfg_.use_video || video_.demux_ready.load(std::memory_order_relaxed) ||
                    video_.packet_fed.load(std::memory_order_relaxed)) &&
                   (!cfg_.use_audio || audio_.demux_ready.load(std::memory_order_relaxed) ||
                    audio_.packet_fed.load(std::memory_order_relaxed));
        };
        auto tracks_fed = [&] {
            return (!cfg_.use_video || video_.packet_fed.load(std::memory_order_relaxed)) &&
                   (!cfg_.use_audio || audio_.packet_fed.load(std::memory_order_relaxed));
        };
        bool demuxed = false;
        bool fed = false;
        std::unique_lock<std::mutex> lock(state_mutex_);
        for (;;) {
            demuxed = tracks_demuxed();
            fed = tracks_fed();
            if (!running_ || prepared_ || prepare_failed_ || is_cancelled()) break;
            const auto now = Clock::now();
            if (feed_deadline == Clock::time_point{} && demuxed) {
                feed_deadline = now + std::chrono::milliseconds(feed_wait_ms);
            }
            if (esp_deadline == Clock::time_point{} && fed) {
                esp_deadline = now + std::chrono::milliseconds(esp_wait_ms);
            }
            const auto deadline = (esp_deadline != Clock::time_point{})
                                      ? esp_deadline
                                      : ((feed_deadline != Clock::time_point{}) ? feed_deadline : net_deadline);
            if (now >= deadline) break;
            // Wakes every 100 ms to notice a cancellation (Back / another video picked).
            state_cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(100)));
        }
        return {demuxed, fed};
    };

    // Tears the half-started player down after a cancellation.
    auto abort_start = [&]() {
        running_ = false;
        for (Source& src : sources) stop_track(*src.track);
        teardown_esp();
        error_ = "cancelled";
    };

    bool sources_consumed = false;
    // Only latch g_cached_pcm_bits = 0 on initial uncached probing when every PCM mode was explicitly refused;
    // prepare timeouts or a transient glitch after PCM was already proven fall back to HW for this video only.
    bool all_pcm_rejected = (cached < 0);
    bool pcm_fell_back = false;

    for (size_t attempt = 0; attempt < audio_candidates.size(); ++attempt) {
        if (is_cancelled()) {
            error_ = "cancelled";
            return false;
        }
        const int pcm_bits = audio_candidates[attempt];
        const bool has_fallback = (pcm_bits > 0 && attempt + 1 < audio_candidates.size());

        has_color_info_ = false;

        if (sources_consumed) {
            if (!rewind_sources()) {
                error_ = "stream rewind failed after audio DSP fallback";
                return false;
            }
            sources_consumed = false;
        }
        if (pcm_bits > 0 && dsp) {
            dsp->reconfigure_bits(pcm_bits);
            audio_dsp_ = std::move(dsp);
            dsp_bits_.store(audio_dsp_->pcm_bits(), std::memory_order_relaxed);
            dsp_hf_.store(0, std::memory_order_relaxed);
        } else {
            audio_dsp_.reset();
            dsp_bits_.store(0, std::memory_order_relaxed);
            dsp_hf_.store(0, std::memory_order_relaxed);
        }

        shutting_down_esp_.store(false, std::memory_order_release);
        esp::Handle h = api_->create();
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            handle_ = h;
        }
        if (!handle_) {
            error_ = "esplusplayer_create failed";
            return false;
        }
        api_->set_error_cb(handle_, &Player::on_error, this);
        api_->set_buffer_status_cb(handle_, &Player::on_buffer_status, this);
        api_->set_eos_cb(handle_, &Player::on_eos, this);
        api_->set_ready_to_prepare_cb(handle_, &Player::on_ready_to_prepare, this);
        api_->set_prepare_async_done_cb(handle_, &Player::on_prepare_done, this);
        api_->set_resource_conflicted_cb(handle_, &Player::on_resource_conflicted, this);
        api_->set_ready_to_seek_cb(handle_, &Player::on_ready_to_seek, this);
        api_->set_seek_done_cb(handle_, &Player::on_seek_done, this);
        if (api_->set_video_frame_dropped_cb) {
            api_->set_video_frame_dropped_cb(handle_, &Player::on_video_frame_dropped, this);
        }

        int rc = api_->open(handle_);
        if (rc != 0) {
            OLOG("esp open -> %d", rc);
            error_ = "esplusplayer_open failed: " + std::to_string(rc);
            teardown_esp();
            return false;
        }
        if (!cfg_.app_type.empty()) {
            if (api_->set_app_info_ex && !cfg_.app_runtitle.empty()) {
                esp::AppInfoEx app{const_cast<char*>(cfg_.app_id.c_str()), const_cast<char*>(cfg_.app_version.c_str()),
                                   const_cast<char*>(cfg_.app_type.c_str()), const_cast<char*>(cfg_.app_runtitle.c_str())};
                rc = api_->set_app_info_ex(handle_, &app);
                if (rc != 0) OLOG("esp set_app_info_ex -> %d", rc);
            } else {
                esp::AppInfo app{const_cast<char*>(cfg_.app_id.c_str()), const_cast<char*>(cfg_.app_version.c_str()),
                                 const_cast<char*>(cfg_.app_type.c_str())};
                rc = api_->set_app_info(handle_, &app);
                if (rc != 0) OLOG("esp set_app_info -> %d", rc);
            }
        }
        if (cfg_.use_display) {
            rc = api_->set_ecore_display(handle_, esp::DISPLAY_OVERLAY, cfg_.window, 0, 0, cfg_.width, cfg_.height);
            if (rc != 0) OLOG("esp set_ecore_display(%dx%d) -> %d", cfg_.width, cfg_.height, rc);
            rc = api_->set_display_mode(handle_, esp::DISPLAY_MODE_LETTER_BOX);
            if (rc != 0) OLOG("esp set_display_mode -> %d", rc);
        }

        if (cfg_.use_audio) {
            if (api_->create_sound_stream_info && api_->set_sound_stream_info) {
                int s_rc = api_->create_sound_stream_info(
                    0 /* SOUND_STREAM_TYPE_MEDIA */,
                    reinterpret_cast<void*>(&Player::on_sound_focus_changed),
                    this,
                    &sound_stream_info_);
                if (s_rc == 0 && sound_stream_info_) {
                    rc = api_->set_sound_stream_info(handle_, sound_stream_info_);
                    if (rc != 0) OLOG("esp set_sound_stream_info(media) -> %d", rc);
                }
            }
            esp::AudioStreamInfo ai{};
            if (audio_dsp_) {
                ai.mime_type = pcm_mime(pcm_bits);
                ai.channels = static_cast<uint32_t>(audio_dsp_->output_channels());
                ai.sample_rate = static_cast<uint32_t>(audio_dsp_->output_sample_rate());
                ai.bitrate = ai.sample_rate * ai.channels * static_cast<uint32_t>(pcm_bits / 8) * 8u;
                rc = api_->set_audio_stream_info(handle_, &ai);
            } else {
                if (!audio_.info.codec_data.empty()) {
                    ai.codec_data = reinterpret_cast<char*>(audio_.info.codec_data.data());
                    ai.codec_data_length = static_cast<uint32_t>(audio_.info.codec_data.size());
                }
                ai.mime_type = amime;
                ai.bitrate = cfg_.audio_bitrate > 0 ? static_cast<uint32_t>(cfg_.audio_bitrate) : 128000;
                ai.channels = audio_.info.channels;
                ai.sample_rate = audio_.info.sample_rate;
                rc = api_->set_audio_stream_info(handle_, &ai);
            }
            if (rc != 0) {
                if (has_fallback) {
                    OLOG("audio dsp: TV refused PCM_S%dLE (%d), trying fallback", pcm_bits, rc);
                    pcm_fell_back = true;
                    dsp = std::move(audio_dsp_);
                    teardown_esp();
                    continue;
                }
                OLOG("esp set_audio_stream_info(%s %u ch %u Hz) -> %d", media::codec_name(audio_.info.codec),
                     ai.channels, ai.sample_rate, rc);
                error_ = std::string("TV refused audio ") + media::codec_name(audio_.info.codec) + " (" + std::to_string(rc) + ")";
                teardown_esp();
                return false;
            }
        }
        if (cfg_.use_video) {
            if (api_->set_video_scan_type) {
                rc = api_->set_video_scan_type(handle_, esp::VIDEO_SCAN_PROGRESSIVE);
                if (rc != 0) OLOG("esp set_video_scan_type(progressive) -> %d", rc);
            }
            esp::VideoStreamInfo vi{};
            if (!video_.info.codec_data.empty()) {
                vi.codec_data = reinterpret_cast<char*>(video_.info.codec_data.data());
                vi.codec_data_length = static_cast<uint32_t>(video_.info.codec_data.size());
            }
            vi.mime_type = vmime;
            vi.width = video_.info.width ? video_.info.width : static_cast<uint32_t>(std::max(0, cfg_.video_width));
            vi.height = video_.info.height ? video_.info.height : static_cast<uint32_t>(std::max(0, cfg_.video_height));
            vi.max_width = std::max(static_cast<uint32_t>(std::max(0, cfg_.max_width)), vi.width);
            vi.max_height = std::max(static_cast<uint32_t>(std::max(0, cfg_.max_height)), vi.height);
            vi.framerate_num = video_.info.fps_num > 0 ? video_.info.fps_num : static_cast<uint32_t>(cfg_.fps);
            vi.framerate_den = (video_.info.fps_num > 0 && video_.info.fps_den > 0) ? video_.info.fps_den : 1;
            rc = api_->set_video_stream_info(handle_, &vi);
            if (rc != 0) {
                OLOG("esp set_video_stream_info(%s %ux%u max %ux%u @%u/%u) -> %d", media::codec_name(video_.info.codec),
                     vi.width, vi.height, vi.max_width, vi.max_height, vi.framerate_num, vi.framerate_den, rc);
                error_ = std::string("TV refused ") + media::codec_name(video_.info.codec) + " " +
                         std::to_string(vi.width) + "x" + std::to_string(vi.height) + " (" + std::to_string(rc) + ")";
                teardown_esp();
                return false;
            }

            const bool is_hdr = video_.info.has_hdr || cfg_.is_hdr;
            if (is_hdr || video_.info.has_color || video_.info.chroma_siting_horz || video_.info.chroma_siting_vert ||
                vi.height >= 720) {
                has_color_info_ = true;
                color_info_ = esp::ESMatroskaColor{};
                // In ISO/IEC 23091-2 (CICP), both 0 (absent) and 2 (Unspecified) mean no explicit value.
                auto cicp_or = [](uint16_t v, uint32_t def) -> uint32_t { return (v != 0 && v != 2) ? v : def; };
                const uint32_t def_mat = is_hdr ? 9 : 1;
                const uint32_t def_prim = is_hdr ? 9 : 1;
                const uint32_t def_tc = is_hdr ? ((cfg_.hdr_mode == 2) ? 18 : 16) : 1;
                const uint32_t def_bits = is_hdr ? 10 : 8;
                color_info_.matrix_coefficients = cicp_or(video_.info.matrix_coefficients, def_mat);
                color_info_.primaries = cicp_or(video_.info.color_primaries, def_prim);
                color_info_.transfer_characteristics = cicp_or(video_.info.transfer_characteristics, def_tc);
                color_info_.range = video_.info.color_range ? video_.info.color_range : 1;
                uint32_t bits = video_.info.bits_per_channel ? video_.info.bits_per_channel : def_bits;
                if (is_hdr && bits < 10) bits = 10;
                color_info_.bits_per_channel = bits;
                color_info_.chroma_subsampling_horizontal = 1;
                color_info_.chroma_subsampling_vertical = 1;
                color_info_.chroma_siting_horizontal = video_.info.chroma_siting_horz ? video_.info.chroma_siting_horz : 1;
                color_info_.chroma_siting_vertical =
                    video_.info.chroma_siting_vert ? video_.info.chroma_siting_vert : (color_info_.primaries == 9 ? 1 : 2);
                if (is_hdr) {
                    if (video_.info.has_clli && (video_.info.max_cll > 0 || video_.info.max_fall > 0)) {
                        color_info_.max_cll = video_.info.max_cll;
                        color_info_.max_fall = video_.info.max_fall;
                    } else if (color_info_.transfer_characteristics == 16) {
                        color_info_.max_cll = 1000;
                        color_info_.max_fall = 300;
                    }
                    if (video_.info.has_mdcv && video_.info.max_luminance > 0) {
                        color_info_.mastering_metadata.primary_r_chromaticity_x = video_.info.display_primaries_x[2] * 0.00002;
                        color_info_.mastering_metadata.primary_r_chromaticity_y = video_.info.display_primaries_y[2] * 0.00002;
                        color_info_.mastering_metadata.primary_g_chromaticity_x = video_.info.display_primaries_x[0] * 0.00002;
                        color_info_.mastering_metadata.primary_g_chromaticity_y = video_.info.display_primaries_y[0] * 0.00002;
                        color_info_.mastering_metadata.primary_b_chromaticity_x = video_.info.display_primaries_x[1] * 0.00002;
                        color_info_.mastering_metadata.primary_b_chromaticity_y = video_.info.display_primaries_y[1] * 0.00002;
                        color_info_.mastering_metadata.white_point_chromaticity_x = video_.info.white_point_x * 0.00002;
                        color_info_.mastering_metadata.white_point_chromaticity_y = video_.info.white_point_y * 0.00002;
                        color_info_.mastering_metadata.luminance_max = video_.info.max_luminance * 0.0001;
                        color_info_.mastering_metadata.luminance_min = video_.info.min_luminance * 0.0001;
                    } else if (color_info_.transfer_characteristics == 16) {
                        color_info_.mastering_metadata.primary_r_chromaticity_x = 0.708;
                        color_info_.mastering_metadata.primary_r_chromaticity_y = 0.292;
                        color_info_.mastering_metadata.primary_g_chromaticity_x = 0.170;
                        color_info_.mastering_metadata.primary_g_chromaticity_y = 0.797;
                        color_info_.mastering_metadata.primary_b_chromaticity_x = 0.131;
                        color_info_.mastering_metadata.primary_b_chromaticity_y = 0.046;
                        color_info_.mastering_metadata.white_point_chromaticity_x = 0.3127;
                        color_info_.mastering_metadata.white_point_chromaticity_y = 0.3290;
                        color_info_.mastering_metadata.luminance_max = 1000.0;
                        color_info_.mastering_metadata.luminance_min = 0.0001;
                    }
                }
            }
        }

        if (cfg_.live) {
            std::deque<media::Sample>& ref = first_samples[cfg_.use_video ? 0 : 1];
            live_base_ms_ = INT64_MAX;
            for (const auto& s : ref) live_base_ms_ = std::min(live_base_ms_, s.pts_ms);
            if (ref.empty()) live_base_ms_ = 0;
            push_samples(video_, first_samples[0]);
            push_samples(audio_, first_samples[1]);
        }

        duration_ms_ = cfg_.duration_ms;
        if (duration_ms_ == 0 && !video_.segments.empty()) duration_ms_ = video_.segments.back().start_ms;

        prepared_ = false;
        prepare_failed_ = false;
        start_failed_ = false;
        stream_refused_ = false;
        dsp_confirmed_ = false;
        paused_ = false;
        paused_by_focus_ = false;
        buffering_paused_ = false;
        eos_ = false;
        errors_ = 0;
        feed_from_ms_ = 0;
        position_ms_ = 0;
        video_.submitted_ms = 0;
        audio_.submitted_ms = 0;
        running_ = true;

        if (cfg_.start_ms > 0 && !video_.segments.empty()) {
            int64_t target = std::min<int64_t>(cfg_.start_ms, duration_ms_ > 0 ? duration_ms_ - 1000 : cfg_.start_ms);
            rc = api_->seek(handle_, static_cast<uint64_t>(target));
            if (rc != 0) OLOG("esp start position %lld ms -> %d", static_cast<long long>(target), rc);
            feed_from_ms_ = target;
            position_ms_ = target;
            for (Source& src : sources) {
                Track& t = *src.track;
                media::Segment seg{0, 0, 0};
                if (!t.segments.empty()) {
                    auto it = std::upper_bound(t.segments.begin(), t.segments.end(), target,
                                               [](int64_t ms, const media::Segment& s) { return ms < s.start_ms; });
                    seg = (it == t.segments.begin()) ? t.segments.front() : *std::prev(it);
                }
                std::string url = src.http->url();
                net::Headers headers;
                {
                    std::lock_guard<std::mutex> lt(t.mutex);
                    t.url = url;
                    headers = t.stream_headers;
                }
                if (!cfg_.live && src.http) {
                    static_cast<net::RangeReader*>(src.http.get())->seek_to(seg.offset);
                } else {
                    src.http = std::make_unique<net::RangeReader>(url, headers, track_range_bytes(t.type), seg.offset,
                                                                  t.type == esp::STREAM_VIDEO);
                }
                net::StreamSource* http = src.http.get();
                src.reader = media::resume_demuxer(
                    [http](void* dst, size_t n) { return http->read(dst, n); },
                    t.info, seg);
            }
        }
        sources_consumed = true;
        for (Source& src : sources) {
            Track& t = *src.track;
            t.demux_done = false;
            t.demux_ready = (cfg_.live && !t.queue.empty());
            t.ready_to_feed = false;
            t.packet_fed = false;
            start_track(t, src.reader.release(), src.http.release());
        }

        prepare_started_us_.store(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
        rc = api_->prepare_async(handle_);
        if (rc != 0) {
            OLOG("esp prepare_async -> %d", rc);
            running_ = false;
            for (Source& src : sources) stop_track(*src.track);
            teardown_esp();
            if (has_fallback) {
                pcm_fell_back = true;
                dsp = std::move(audio_dsp_);
                dsp->reset();
                continue;
            }
            error_ = "prepare_async failed: " + std::to_string(rc);
            return false;
        }

        if (audio_dsp_) {
            const int feed_wait_ms = (cached < 0 && attempt == 0) ? 4500 : 2500;
            const int esp_wait_ms = (cached > 0) ? 5000 : 4500;
            const auto [demuxed, fed] = await_prepare((cached > 0) ? 5000 : 8000, feed_wait_ms, esp_wait_ms);
            if (is_cancelled()) {
                abort_start();
                return false;
            }
            if (stream_refused_.load(std::memory_order_relaxed)) {
                running_ = false;
                for (Source& src : sources) stop_track(*src.track);
                teardown_esp();
                error_ = "stream refused during prepare";
                return false;
            }
            if (!prepared_) {
                const bool rejected = prepare_failed_.load();
                const bool v_rdy = !cfg_.use_video || video_.ready_to_feed.load(std::memory_order_relaxed);
                const bool a_rdy = !cfg_.use_audio || audio_.ready_to_feed.load(std::memory_order_relaxed);
                const bool v_fed = !cfg_.use_video || video_.packet_fed.load(std::memory_order_relaxed);
                const bool a_fed = !cfg_.use_audio || audio_.packet_fed.load(std::memory_order_relaxed);
                // If no PCM audio packet was ever submitted, PCM itself was never tested or rejected:
                // do not permanently latch HW audio, and skip intermediate 24/16-bit PCM teardown churn.
                if (!rejected && !a_fed) all_pcm_rejected = false;
                if (!rejected && !demuxed && !fed && cached > 0) {
                    // Slow network/resume loading with a known-good PCM mode: keep DSP active and let
                    // control_loop() finish waiting (bounded by its prepare timeout).
                    OLOG("audio dsp: prepare still loading (network), keeping PCM_S%dLE", pcm_bits);
                } else {
                    OLOG("audio dsp: esp prepare %s for PCM_S%dLE (demuxed=%d fed=%d rdy=%d/%d pkt=%d/%d cached=%d)",
                         rejected ? "failed" : "timed out", pcm_bits, demuxed ? 1 : 0, fed ? 1 : 0, v_rdy ? 1 : 0,
                         a_rdy ? 1 : 0, v_fed ? 1 : 0, a_fed ? 1 : 0, cached);
                    running_ = false;
                    for (Source& src : sources) stop_track(*src.track);
                    teardown_esp();
                    if (has_fallback) {
                        if (!rejected && !a_fed && audio_candidates.back() == 0 &&
                            attempt + 1 < audio_candidates.size() - 1) {
                            attempt = audio_candidates.size() - 2;
                        }
                        pcm_fell_back = true;
                        dsp = std::move(audio_dsp_);
                        dsp->reset();
                        continue;
                    }
                    error_ = "prepare failed after audio DSP fallback";
                    return false;
                }
            } else {
                confirm_active_dsp();
            }
        } else {
            const int hw_feed_wait_ms = (cached < 0) ? 4500 : 2500;
            const auto [demuxed, fed] = await_prepare(8000, hw_feed_wait_ms, 4500);
            if (is_cancelled()) {
                abort_start();
                return false;
            }
            if (stream_refused_.load(std::memory_order_relaxed)) {
                running_ = false;
                for (Source& src : sources) stop_track(*src.track);
                teardown_esp();
                error_ = "stream refused during prepare";
                return false;
            }
            if (prepared_) {
                if (pcm_fell_back && cached < 0 && all_pcm_rejected) {
                    g_cached_pcm_bits = 0;
                    OLOG("audio dsp: TV rejected all PCM modes, latching HW decoder");
                }
            } else if (prepare_failed_.load() || demuxed || fed) {
                const bool rejected = prepare_failed_.load();
                const bool v_rdy = !cfg_.use_video || video_.ready_to_feed.load(std::memory_order_relaxed);
                const bool a_rdy = !cfg_.use_audio || audio_.ready_to_feed.load(std::memory_order_relaxed);
                const bool v_fed = !cfg_.use_video || video_.packet_fed.load(std::memory_order_relaxed);
                const bool a_fed = !cfg_.use_audio || audio_.packet_fed.load(std::memory_order_relaxed);
                OLOG("player: esp prepare %s in HW audio mode (demuxed=%d fed=%d rdy=%d/%d pkt=%d/%d)",
                     rejected ? "failed" : "timed out", demuxed ? 1 : 0, fed ? 1 : 0, v_rdy ? 1 : 0, a_rdy ? 1 : 0,
                     v_fed ? 1 : 0, a_fed ? 1 : 0);
                running_ = false;
                for (Source& src : sources) stop_track(*src.track);
                teardown_esp();
                error_ = std::string("TV decoder prepare ") + (rejected ? "failed" : "timed out") + " for " +
                         media::codec_name(video_.info.codec) + " + audio " + media::codec_name(audio_.info.codec);
                return false;
            }
        }

        if (is_cancelled()) {
            abort_start();
            return false;
        }
        control_thread_ = std::thread([this] { control_loop(); });
        return true;
    }
    return false;
}

void Player::attach_hooks(Track& t, net::StreamSource& source) {
    net::StreamSource::Hooks hooks;
    hooks.aborted = [this, &t] { return !running_ || !t.active; };
    hooks.refresh_url = [this, &t] { return fresh_url(t); };
    hooks.on_recovering = [&t](bool on) { t.reconnecting = on; };
    hooks.fast_fail_refusal = [this] { return !prepared_.load(std::memory_order_relaxed); };
    hooks.refusal_budget_ms = cfg_.refusal_budget_ms;
    hooks.startup_no_refresh_ms = cfg_.startup_no_refresh_ms;
    hooks.startup_ad_wait_ms = cfg_.startup_ad_wait_ms;
    hooks.track_kind = (t.type == esp::STREAM_VIDEO) ? 1 : 2;
    source.set_hooks(std::move(hooks));
}

// Both tracks often expire together: the first caller re-resolves both (updating headers if a fallback client
// was needed) and stamps each updated track so the second reuses the result without a duplicate InnerTube call.
net::StreamSource::RefreshedUrl Player::fresh_url(Track& t) {
    if (!running_.load(std::memory_order_relaxed) || !t.active.load(std::memory_order_relaxed)) return {};
    std::shared_ptr<net::CancelToken> tok;
    {
        std::lock_guard<std::mutex> slock(t.source_mu);
        tok = t.refresh_cancel;
    }
    if (tok && tok->is_aborted()) return {};
    std::lock_guard<std::mutex> lock(refresh_mutex_);
    if (!running_.load(std::memory_order_relaxed) || !t.active.load(std::memory_order_relaxed)) return {};
    if (tok && tok->is_aborted()) return {};
    if (!cfg_.refresh_urls) return {};
    const auto now = Clock::now();
    const bool never_refreshed = (t.last_refresh == Clock::time_point{});
    const bool past_full_cooldown = (now - t.last_refresh > std::chrono::seconds(15));
    // Once this track has already tried the refreshed URL and hit another refusal mid-stream, don't burn
    // the full 15 s cooldown retrying a dead client — honor the client's retry_cooldown_ms (0 ms for direct
    // clients like VISIONOS/ANDROID_VR, ~12 s for signed-in/deciphered clients with an ad-wait gate).
    const bool quick_escalate = prepared_.load(std::memory_order_relaxed) && t.refresh_delivered &&
                                (now - t.last_refresh >= std::chrono::milliseconds(refresh_cooldown_ms_));
    if (never_refreshed || past_full_cooldown || quick_escalate) {
        std::string v, a;
        net::Headers headers;
        int next_cooldown_ms = 15000;
        bool ok = false;
        {
            net::CancelScope cancel_scope(tok.get());
            ok = cfg_.refresh_urls(v, a, headers, next_cooldown_ms);
        }
        if (!running_.load(std::memory_order_relaxed) || !t.active.load(std::memory_order_relaxed)) return {};
        if (tok && tok->is_aborted()) return {};
        if (!ok) {
            OLOG("refresh: stream URLs could not be re-resolved");
            return {};
        }
        refresh_cooldown_ms_ = std::clamp(next_cooldown_ms, 0, 30000);
        const auto stamped = Clock::now();
        std::lock_guard<std::mutex> lv(video_.mutex), la(audio_.mutex);
        if (!v.empty()) {
            video_.url = std::move(v);
            video_.base_url = video_.url;
            if (!headers.empty()) video_.stream_headers = headers;
            video_.last_refresh = stamped;
            video_.refresh_delivered = false;
        }
        if (!a.empty()) {
            audio_.url = std::move(a);
            audio_.base_url = audio_.url;
            if (!headers.empty()) audio_.stream_headers = headers;
            audio_.last_refresh = stamped;
            audio_.refresh_delivered = false;
        }
    }
    if (!running_.load(std::memory_order_relaxed) || !t.active.load(std::memory_order_relaxed)) return {};
    t.refresh_delivered = true;
    std::lock_guard<std::mutex> lt(t.mutex);
    return {t.url, t.stream_headers};
}

void Player::start_track(Track& t, media::Demuxer* reader, net::StreamSource* source) {
    t.reconnecting.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(t.source_mu);
        t.refresh_cancel = std::make_shared<net::CancelToken>();
    }
    attach_hooks(t, *source);
    t.active = true;
    t.demux_thread = std::thread([this, &t, reader, source] { demux_loop(t, reader, source); });
    t.feed_thread = std::thread([this, &t] { feed_loop(t); });
}

void Player::notify_track(Track& t) {
    {
        std::lock_guard<std::mutex> lock(t.mutex);
    }
    t.cv.notify_all();
}

void Player::mark_track_demuxed(Track& t) {
    if (t.demux_ready.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        t.demux_ready.store(true, std::memory_order_relaxed);
    }
    state_cv_.notify_all();
}

void Player::mark_track_fed(Track& t) {
    if (t.packet_fed.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        t.packet_fed.store(true, std::memory_order_relaxed);
    }
    state_cv_.notify_all();
}

void Player::confirm_active_dsp() {
    if (!audio_dsp_ || dsp_confirmed_.exchange(true)) return;
    g_cached_pcm_bits = audio_dsp_->pcm_bits();
}

void Player::stop_track(Track& t) {
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        t.active = false;
    }
    t.cv.notify_all();
    abort_track_source(t);
    if (t.feed_thread.joinable()) t.feed_thread.join();
    if (t.demux_thread.joinable()) t.demux_thread.join();
    t.reconnecting.store(false, std::memory_order_relaxed);
    size_t freed_bytes = 0;
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        freed_bytes = t.queued_bytes;
        t.queue.clear();
        t.queued_ms = 0;
        t.queued_bytes = 0;
        t.demux_done = false;
        t.demux_ready = false;
    }
    if (t.pool) t.pool->reset_active();
#if defined(__GLIBC__)
    if (freed_bytes >= (4u << 20)) malloc_trim(0);
#else
    (void)freed_bytes;
#endif
}

bool Player::seek(int64_t ms) {
    OMEGA_PROF("play.seek");
    std::lock_guard<std::mutex> lock(seek_mutex_);
    if (!running_.load() || stopped_.load() || !prepared_ || video_.segments.empty()) return false;
    ms = std::max<int64_t>(0, std::min<int64_t>(ms, duration_ms_ > 0 ? duration_ms_ - 1000 : ms));
    // Exact seek: ESPlayer is told the exact target; video is fed from the keyframe segment at or before it
    // (the decoder needs it) and audio from the target. Precision matters for SponsorBlock skips.
    int64_t target = ms;

    Track* tracks[] = {&video_, &audio_};
    bool use[] = {cfg_.use_video, cfg_.use_audio};
    // Signal both video and audio tracks to stop and abort both sockets/refreshes simultaneously
    // so their demux/feed threads unwind in parallel across cores.
    for (int i = 0; i < 2; ++i) {
        if (!use[i]) continue;
        {
            std::lock_guard<std::mutex> lt(tracks[i]->mutex);
            tracks[i]->active = false;
        }
        tracks[i]->cv.notify_all();
        abort_track_source(*tracks[i]);
    }
    for (int i = 0; i < 2; ++i)
        if (use[i]) stop_track(*tracks[i]);
    if (!running_.load() || stopped_.load()) return false;
    if (audio_dsp_) audio_dsp_->reset();

    for (Track* t : tracks) {
        t->ready_to_feed = false;
        t->packet_fed = false;
        t->submitted_ms.store(target, std::memory_order_relaxed);
        t->wake_pos_ms.store(INT64_MAX, std::memory_order_relaxed);
    }
    feed_from_ms_ = target;
    eos_ = false;
    position_ms_ = target;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    const int64_t started_ms = started_at_ms_.load();
    stall_grace_until_ms_ = (started_ms > 0 ? (now_ms - started_ms) : 0) + 3000;
    int rc = -1;
    bool resume_after_seek = false;
    {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (!handle_ || !running_.load() || stopped_.load()) {
            seek_pending_ = false;
            return false;
        }
        if (buffering_paused_.exchange(false, std::memory_order_relaxed) && !paused_) {
            resume_after_seek = true;
        }
        seek_pending_ = true;
        seek_started_us_.store(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(),
            std::memory_order_relaxed);
        rc = api_->seek(handle_, static_cast<uint64_t>(target));
        if (rc == 0 && resume_after_seek) {
            api_->resume(handle_);
        }
    }
    if (rc != 0 && running_.load() && !stopped_.load()) {
        sleep_ms(50);
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (!handle_ || !running_.load() || stopped_.load()) {
            seek_pending_ = false;
            return false;
        }
        rc = api_->seek(handle_, static_cast<uint64_t>(target));
        if (rc == 0 && resume_after_seek) {
            api_->resume(handle_);
        }
    }
    int64_t resume_pos = target;
    bool seek_ok = (rc == 0);
    if (!seek_ok) {
        seek_pending_ = false;
        uint64_t esp_pos = 0;
        bool got_pos = false;
        {
            std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
            if (handle_ && resume_after_seek && !paused_) {
                api_->resume(handle_);
            }
            if (handle_ && api_->get_playing_time && api_->get_playing_time(handle_, &esp_pos) == 0) {
                got_pos = true;
            }
        }
        resume_pos = got_pos ? static_cast<int64_t>(esp_pos) : target;
        feed_from_ms_ = resume_pos;
        position_ms_ = resume_pos;
        for (Track* t : tracks) {
            t->submitted_ms.store(resume_pos, std::memory_order_relaxed);
            t->ready_to_feed = true;
        }
        OLOG("seek %lld ms failed (esp %d), resuming tracks at %lld ms", static_cast<long long>(target), rc,
             static_cast<long long>(resume_pos));
    }

    for (int i = 0; i < 2; ++i) {
        if (!use[i]) continue;
        Track& t = *tracks[i];
        media::Segment seg{0, 0, 0};
        if (!t.segments.empty()) {
            auto it = std::upper_bound(t.segments.begin(), t.segments.end(), resume_pos,
                                       [](int64_t ms, const media::Segment& s) { return ms < s.start_ms; });
            seg = (it == t.segments.begin()) ? t.segments.front() : *std::prev(it);
        }
        std::string url;
        std::string base_url;
        net::Headers headers;
        {
            std::lock_guard<std::mutex> lt(t.mutex);
            url = t.url;
            base_url = t.base_url;
            headers = t.stream_headers;
        }
        auto* http = new net::RangeReader(url, headers, track_range_bytes(t.type), seg.offset,
                                          t.type == esp::STREAM_VIDEO,
                                          t.type == esp::STREAM_VIDEO ? kVideoSeekFirstBytes : 0);
        if (!base_url.empty()) http->set_base_url(base_url);
        auto reader = media::resume_demuxer(
            [http](void* dst, size_t n) { return http->read(dst, n); },
            t.info, seg);
        start_track(t, reader.release(), http);
    }
    return seek_ok;
}

// Rebases (live) and queues demuxed samples for the feeder.
void Player::push_samples(Track& t, std::deque<media::Sample>& samples) {
    if (samples.empty()) return;
    int64_t ms = 0;
    size_t bytes = 0;
    for (auto& s : samples) {
        s.pts_ms -= live_base_ms_;
        ms += s.duration_ms;
        bytes += s.data.size();
    }
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        for (auto& s : samples) t.queue.push_back(std::move(s));
        t.queued_ms += ms;
        t.queued_bytes += bytes;
        t.cv.notify_all();
    }
    mark_track_demuxed(t);
}

void Player::demux_loop(Track& t, media::Demuxer* reader_raw, net::StreamSource* source_raw) {
    std::unique_ptr<media::Demuxer> reader(reader_raw);
    std::unique_ptr<net::StreamSource> source(source_raw);
    // Published so stop_track()/stop() can shutdown(2) the socket under a blocked read.
    {
        std::lock_guard<std::mutex> lock(t.source_mu);
        t.active_source = source.get();
    }
    struct SourceGuard {
        Track& t;
        ~SourceGuard() {
            t.reconnecting.store(false, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(t.source_mu);
            t.active_source = nullptr;
        }
    } source_guard{t};
    if (!running_ || !t.active) source->abort();
    if (!t.pool) {
        const bool is_video = (t.type == esp::STREAM_VIDEO);
        t.pool = std::make_shared<media::SamplePool>(is_video ? (512u << 10) : (64u << 10), is_video ? 12 : 8);
    }
    reader->set_sample_pool(t.pool);
    const std::string initial_url = source->url();
    int64_t batch_wait_us = 0;
    int64_t skip_audio_before_ms = -1;
    int mid_recoveries = 0;
    auto filter_and_push = [&](std::deque<media::Sample>& samples) {
        if (samples.empty()) return;
        if (t.type == esp::STREAM_AUDIO && skip_audio_before_ms >= 0) {
            while (!samples.empty() && samples.front().pts_ms - live_base_ms_ < skip_audio_before_ms) {
                samples.pop_front();
            }
            if (!samples.empty()) skip_audio_before_ms = -1;
        }
        if (!samples.empty()) {
            if (mid_recoveries > 0) {
                mid_recoveries = 0;
                t.reconnecting.store(false, std::memory_order_relaxed);
            }
            push_samples(t, samples);
        }
    };
    media::Demuxer::BatchCb batch_cb = [this, &t, &batch_wait_us, &filter_and_push](std::deque<media::Sample>& batch) {
        if (!running_ || !t.active) return false;
        if (!batch.empty()) {
            filter_and_push(batch);
            batch.clear();
        }
        // Enforce queue backpressure mid-fragment so large 4K60 fragments never overshoot max_queue_bytes.
        const auto wait_t0 = Clock::now();
        std::unique_lock<std::mutex> lock(t.mutex);
        t.cv.wait(lock, [&] {
            return !running_ || !t.active ||
                   (t.queued_ms < cfg_.max_queue_ms && t.queued_bytes < cfg_.max_queue_bytes);
        });
        batch_wait_us += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - wait_t0).count();
        return running_ && t.active;
    };
    reader->set_batch_cb(batch_cb);
    std::deque<media::Sample> fragment;
    while (running_) {
        {
            std::unique_lock<std::mutex> lock(t.mutex);
            t.cv.wait(lock, [&] {
                return !running_ || !t.active || (t.queued_ms < cfg_.max_queue_ms && t.queued_bytes < cfg_.max_queue_bytes);
            });
        }
        if (!running_ || !t.active) break;
        fragment.clear();
        bool got_frag = false;
        {
            batch_wait_us = 0;
            const auto frag_t0 = Clock::now();
            got_frag = reader->read_fragment(fragment);
            const auto frag_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - frag_t0).count();
            const int64_t io_us = reader->last_io_wait_us();
            const int64_t active_us = std::max<int64_t>(0, frag_us - batch_wait_us - io_us);
            if (t.type == esp::STREAM_VIDEO) {
                OMEGA_PROF_US("demux.video.frag", active_us);
                OMEGA_PROF_US("net.video.frag_io", io_us);
            } else {
                OMEGA_PROF_US("demux.audio.frag", active_us);
                OMEGA_PROF_US("net.audio.frag_io", io_us);
            }
        }
        if (!got_frag) {
            if (!running_ || !t.active) break;
            const bool had_error = !reader->error().empty() || !source->error().empty();
            const bool ended_early =
                (source->total_size() > 0 && source->position() + 4096 < static_cast<uint64_t>(source->total_size()));
            if (had_error) {
                OLOG("%s demux error at byte %llu/%lld (%s%s%s)", stream_name(t.type),
                     static_cast<unsigned long long>(source->position()), static_cast<long long>(source->total_size()),
                     reader->error().c_str(), source->error().empty() ? "" : ", http: ", source->error().c_str());
            } else if (ended_early) {
                OLOG("%s demux ended early at byte %llu/%lld", stream_name(t.type),
                     static_cast<unsigned long long>(source->position()), static_cast<long long>(source->total_size()));
            }
            // Self-heal mid-stream VOD failures instead of permanently killing the track until manual seek.
            if ((had_error || ended_early) && !cfg_.live && !t.segments.empty() &&
                prepared_.load(std::memory_order_relaxed) && mid_recoveries < 5) {
                ++mid_recoveries;
                t.reconnecting.store(true, std::memory_order_relaxed);
                int64_t resume_ms = std::max(position_ms_.load(std::memory_order_relaxed),
                                             t.submitted_ms.load(std::memory_order_relaxed));
                {
                    std::lock_guard<std::mutex> lock(t.mutex);
                    if (!t.queue.empty()) {
                        resume_ms = std::max(resume_ms, t.queue.back().pts_ms + t.queue.back().duration_ms);
                    }
                }
                auto it = std::upper_bound(t.segments.begin(), t.segments.end(), resume_ms,
                                           [](int64_t ms, const media::Segment& s) { return ms < s.start_ms; });
                const media::Segment seg = (it == t.segments.begin()) ? t.segments.front() : *std::prev(it);
                OLOG("%s demux: self-healing #%d from %lld ms (seg %lld ms, off=%llu)", stream_name(t.type),
                     mid_recoveries, static_cast<long long>(resume_ms), static_cast<long long>(seg.start_ms),
                     static_cast<unsigned long long>(seg.offset));
                auto refreshed = fresh_url(t);
                std::string url = refreshed.url;
                std::string base_url;
                net::Headers headers = refreshed.headers;
                {
                    std::lock_guard<std::mutex> lock(t.mutex);
                    base_url = t.base_url;
                    if (url.empty()) {
                        url = t.url;
                        headers = t.stream_headers;
                    }
                }
                if (!running_ || !t.active) break;
                auto next_source = std::make_unique<net::RangeReader>(url, headers, track_range_bytes(t.type),
                                                                      seg.offset, t.type == esp::STREAM_VIDEO);
                if (!base_url.empty()) next_source->set_base_url(base_url);
                attach_hooks(t, *next_source);
                net::StreamSource* next_http = next_source.get();
                auto next_reader = media::resume_demuxer(
                    [next_http](void* dst, size_t n) { return next_http->read(dst, n); },
                    t.info, seg);
                next_reader->set_sample_pool(t.pool);
                next_reader->set_batch_cb(batch_cb);
                {
                    std::lock_guard<std::mutex> lock(t.source_mu);
                    t.active_source = next_source.get();
                }
                // Destroy old reader before old source so its read callback never dangles.
                reader = std::move(next_reader);
                source = std::move(next_source);
                skip_audio_before_ms = resume_ms;
                if (!running_ || !t.active) {
                    source->abort();
                    break;
                }
                continue;
            }
            if (source->refused() && !prepared_.load(std::memory_order_relaxed)) {
                stream_refused_.store(true, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> slock(state_mutex_);
                    prepare_failed_ = true;
                }
                state_cv_.notify_all();
            }
            break;
        }
        if (mid_recoveries > 0) {
            mid_recoveries = 0;
            t.reconnecting.store(false, std::memory_order_relaxed);
        }
        if (!fragment.empty()) filter_and_push(fragment);
    }
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        if (source->url() != initial_url && t.url == initial_url) {
            t.url = source->url();  // keep redirected edge URL without overwriting a concurrent fresh_url()
        }
        t.demux_done = true;
        t.cv.notify_all();
    }
    mark_track_demuxed(t);
}

bool Player::submit_es_packet(Track& t, esp::StreamType type, const uint8_t* data, size_t size, int64_t pts_ms,
                              int64_t duration_ms) {
    if (size == 0 || !data) return true;
    esp::EsPacket pkt{};
    pkt.type = type;
    pkt.buffer = reinterpret_cast<char*>(const_cast<uint8_t*>(data));
    pkt.buffer_size = static_cast<uint32_t>(size);
    const int64_t delay = audio_delay_ms_.load();
    int64_t pts = pts_ms;
    if (type == esp::STREAM_VIDEO && delay > 0) pts += delay;
    else if (type == esp::STREAM_AUDIO && delay < 0) pts += -delay;
    pkt.pts = static_cast<uint64_t>(pts);
    pkt.duration = static_cast<uint64_t>(std::max<int64_t>(0, duration_ms));
    if (type == esp::STREAM_VIDEO && has_color_info_) {
        pkt.matroska_color_info = &color_info_;
    }
    int wait_ms = 10;
    int oom_retries = 0;
    int transient_retries = 0;
    for (;;) {
        const uint64_t seq_before = t.buffer_wake_seq.load(std::memory_order_acquire);
        const int st = api_->submit_packet(handle_, &pkt);
        if (st == esp::SUBMIT_SUCCESS) {
            t.submitted_ms.store(pts_ms + duration_ms, std::memory_order_relaxed);
            mark_track_fed(t);
            return true;
        }
        const bool transient =
            (st != esp::SUBMIT_INVALID_PACKET && prepared_.load(std::memory_order_relaxed) && transient_retries < 5);
        if (st == esp::SUBMIT_FULL || st == esp::SUBMIT_NOT_PREPARED || st == esp::SUBMIT_OUT_OF_MEMORY || transient) {
            if (st == esp::SUBMIT_OUT_OF_MEMORY && ++oom_retries == 10) {
                OLOG("%s feed: ESPlayer OOM at pts=%lld size=%u, waiting for decoder headroom", stream_name(type),
                     static_cast<long long>(pts_ms), pkt.buffer_size);
            } else if (transient && st != esp::SUBMIT_FULL && st != esp::SUBMIT_NOT_PREPARED &&
                       st != esp::SUBMIT_OUT_OF_MEMORY) {
                ++transient_retries;
            }
            bool woken = false;
            {
                std::unique_lock<std::mutex> lock(t.mutex);
                woken = t.cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
                    return !running_ || !t.active || t.buffer_wake_seq.load(std::memory_order_relaxed) != seq_before;
                });
            }
            if (!running_ || !t.active) return false;
            wait_ms = woken ? 10 : std::min(wait_ms * 2, 40);
            continue;
        }
        ++errors_;
        OLOG("%s feed: submit dropped status=%d at pts=%lld size=%u (retries=%d)", stream_name(type), st,
             static_cast<long long>(pts_ms), pkt.buffer_size, transient_retries);
        if (!prepared_.load(std::memory_order_relaxed)) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                prepare_failed_ = true;
            }
            state_cv_.notify_all();
            return false;
        }
        return true;
    }
}

void Player::feed_loop(Track& t) {
    if (t.type == esp::STREAM_AUDIO) {
        enable_fp_flush_to_zero();
    }
    {
        std::unique_lock<std::mutex> lock(t.mutex);
        t.cv.wait(lock, [&] { return !running_ || !t.active || t.ready_to_feed.load(); });
    }
    if (!running_ || !t.active) return;
    std::vector<audio::PcmFrame> pcm_out;
    uint64_t br_bytes = 0;
    int64_t br_dur_ms = 0;
    int64_t prev_pts_ms = -1;
    int skipped_stale = 0;
    bool need_dsp_reset = false;
    while (running_ && t.active) {
        media::Sample s;
        {
            std::unique_lock<std::mutex> lock(t.mutex);
            if (t.type == esp::STREAM_AUDIO && t.queue.empty() && !t.demux_done &&
                prepared_.load(std::memory_order_relaxed) && !seek_pending_.load(std::memory_order_relaxed)) {
                const auto starve_t0 = Clock::now();
                const int64_t pos_at = position_ms_.load(std::memory_order_relaxed);
                const int64_t sub_at = t.submitted_ms.load(std::memory_order_relaxed);
                t.cv.wait(lock, [&] { return !running_ || !t.active || !t.queue.empty() || t.demux_done; });
                const int64_t starve_ms = ms_since(starve_t0);
                if (running_ && t.active && starve_ms >= 250) {
                    OLOG("audio feed: queue starved %lld ms at pos=%lld ms (a_sub=%lld ms, demux_done=%d)",
                         static_cast<long long>(starve_ms), static_cast<long long>(pos_at),
                         static_cast<long long>(sub_at), t.demux_done ? 1 : 0);
                }
            } else {
                t.cv.wait(lock, [&] { return !running_ || !t.active || !t.queue.empty() || t.demux_done; });
            }
            if (!running_ || !t.active) break;
            if (t.queue.empty()) {
                lock.unlock();
                if (t.type == esp::STREAM_AUDIO && audio_dsp_) {
                    audio_dsp_->flush(pcm_out);
                    for (const auto& f : pcm_out) {
                        if (!running_ || !t.active) return;
                        if (!submit_es_packet(t, t.type, f.data.data(), f.data.size(), f.pts_ms, f.duration_ms)) return;
                    }
                }
                api_->submit_eos_packet(handle_, t.type);
                mark_track_fed(t);
                break;
            }
            const bool was_full = (t.queued_ms >= cfg_.max_queue_ms || t.queued_bytes >= cfg_.max_queue_bytes);
            s = std::move(t.queue.front());
            t.queue.pop_front();
            t.queued_ms -= s.duration_ms;
            t.queued_bytes -= s.data.size();
            const bool now_room = (t.queued_ms < cfg_.max_queue_ms && t.queued_bytes < cfg_.max_queue_bytes);
            lock.unlock();
            if (was_full && now_room) t.cv.notify_all();
        }

        // Pace submission on the playback clock so ESPlayer never holds more than feed_ahead_ms
        // (keeps memory bounded and makes seeks / quality switches cheap). Use 500 ms hysteresis so
        // feeder threads wake ~2 Hz instead of ~20 Hz (lets Cortex-A72 cores sleep in idle C-states).
        if (s.pts_ms > position_ms_.load(std::memory_order_relaxed) + cfg_.feed_ahead_ms) {
            constexpr int64_t kFeedHysteresisMs = 500;
            const int64_t need_pos = s.pts_ms - std::max<int64_t>(0, cfg_.feed_ahead_ms - kFeedHysteresisMs);
            std::unique_lock<std::mutex> lock(t.mutex);
            t.wake_pos_ms.store(need_pos, std::memory_order_seq_cst);
            t.cv.wait(lock, [&] {
                return !running_ || !t.active ||
                       position_ms_.load(std::memory_order_seq_cst) >= need_pos;
            });
            t.wake_pos_ms.store(INT64_MAX, std::memory_order_relaxed);
        }
        if (!running_ || !t.active) break;
        if (s.pts_ms < 0) continue;
        // If audio fell far behind the running video clock (e.g. after an audio-only network recovery),
        // fast-forward past stale packets and re-prime the decoder cleanly at the live position.
        if (t.type == esp::STREAM_AUDIO && prepared_.load(std::memory_order_relaxed) &&
            !seek_pending_.load(std::memory_order_relaxed)) {
            const int64_t delay = audio_delay_ms_.load(std::memory_order_relaxed);
            const int64_t effective_pts = s.pts_ms + (delay < 0 ? -delay : 0);
            const int64_t pos_now = position_ms_.load(std::memory_order_relaxed);
            if (s.pts_ms >= feed_from_ms_.load(std::memory_order_relaxed) && pos_now > 1000 &&
                effective_pts + (skipped_stale > 0 ? 120 : 1000) < pos_now) {
                ++skipped_stale;
                need_dsp_reset = true;
                prev_pts_ms = s.pts_ms;
                continue;
            }
            if (skipped_stale > 0) {
                if (audio_dsp_ && need_dsp_reset) {
                    audio_dsp_->reset();
                    need_dsp_reset = false;
                }
                if (effective_pts < pos_now) {
                    if (audio_dsp_) {
                        OMEGA_PROF("dsp.process");
                        audio_dsp_->process(s.data.data(), s.data.size(), s.pts_ms, false, pcm_out);
                    }
                    prev_pts_ms = s.pts_ms;
                    continue;
                }
                OLOG("audio feed: caught up after skipping %d stale packets (pts=%lld pos=%lld ms)", skipped_stale,
                     static_cast<long long>(s.pts_ms), static_cast<long long>(pos_now));
                skipped_stale = 0;
            }
        }
        if (prev_pts_ms >= 0 && s.pts_ms - prev_pts_ms > 500) {
            OLOG("%s feed: pts gap %lld -> %lld ms (+%lld ms)", stream_name(t.type),
                 static_cast<long long>(prev_pts_ms), static_cast<long long>(s.pts_ms),
                 static_cast<long long>(s.pts_ms - prev_pts_ms));
        }
        prev_pts_ms = s.pts_ms;

        if (t.type == esp::STREAM_AUDIO && audio_dsp_) {
            const int64_t from_ms = feed_from_ms_.load();
            if (s.pts_ms + 120 < from_ms) continue;
            const bool emit = (s.pts_ms >= from_ms);
            bool dsp_ok = false;
            {
                OMEGA_PROF("dsp.process");
                dsp_ok = audio_dsp_->process(s.data.data(), s.data.size(), s.pts_ms, emit, pcm_out);
            }
            if (!dsp_ok) {
                OLOG("audio dsp: frame error at pts=%lld", static_cast<long long>(s.pts_ms));
                continue;
            }
            dsp_hf_.store(audio_dsp_->hf_mode(), std::memory_order_relaxed);
            for (const auto& f : pcm_out) {
                if (!running_ || !t.active) return;
                if (!submit_es_packet(t, t.type, f.data.data(), f.data.size(), f.pts_ms, f.duration_ms)) return;
            }
            continue;
        }

        // After a seek (or a live start) the audio segment starts a bit before the video keyframe.
        if (t.type == esp::STREAM_AUDIO && s.pts_ms < feed_from_ms_) continue;
        if (!submit_es_packet(t, t.type, s.data.data(), s.data.size(), s.pts_ms, s.duration_ms)) return;
        if (t.type == esp::STREAM_VIDEO) {
            br_bytes += s.data.size();
            br_dur_ms += std::max<int64_t>(1, s.duration_ms);
            if (br_dur_ms >= 1000) {
                video_bitrate_kbps_.store(
                    static_cast<uint32_t>((br_bytes * 8ULL) / static_cast<uint64_t>(br_dur_ms)),
                    std::memory_order_relaxed);
                br_bytes = 0;
                br_dur_ms = 0;
            }
        }
    }
}

void Player::control_loop() {
    {
        std::unique_lock<std::mutex> lock(state_mutex_);
        state_cv_.wait_for(lock, std::chrono::seconds(20), [&] { return !running_ || prepared_ || prepare_failed_; });
    }
    if (!running_) return;
    if (prepare_failed_ || !prepared_) {
        OLOG("control_loop: prepare %s", prepare_failed_ ? "failed" : "timed out");
        error_ = prepare_failed_ ? "player prepare failed" : "player prepare timed out";
        start_failed_ = true;
        running_ = false;
        return;
    }
    confirm_active_dsp();
    int rc = -1;
    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        if (!handle_ || !running_) return;
        rc = api_->start(handle_);
        if (rc == 0) OMEGA_PROF_COUNT("play.started", 1);
        const double init_rate = playback_rate_.load(std::memory_order_relaxed);
        if (rc == 0 && init_rate > 0.0 && init_rate != 1.0) {
            int rate_rc = api_->set_playback_rate(handle_, init_rate, false);
            if (rate_rc != 0) OLOG("esp initial set_playback_rate(%.2f) -> %d", init_rate, rate_rc);
        }
    }
    if (rc != 0) {
        OLOG("esp start -> %d", rc);
        error_ = "esp start failed: " + std::to_string(rc);
        start_failed_ = true;
        running_ = false;
        return;
    }
    esp::set_display_wake_lock(true);
    const auto started_at = Clock::now();
    started_at_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(started_at.time_since_epoch()).count(),
                         std::memory_order_release);

    // Stall & clock-jump detector: the playback clock must advance smoothly with wall time while PLAYING.
    uint64_t last_pos = 0;
    auto last_advance = Clock::now();
    auto last_poll = Clock::now();
    auto buffering_started = Clock::now();
    uint64_t prev_poll_pos = 0;
    uint64_t seek_prev_pos = 0;
    int seek_advances = 0;
    bool have_poll_pos = false;
    bool in_stall = false;
    while (running_) {
        sleep_ms(paused_.load(std::memory_order_relaxed) ? 250 : 100);
        if (!running_) break;
        uint64_t pos = 0;
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            if (!handle_ || !running_) break;
            api_->get_playing_time(handle_, &pos);
        }
        const auto now = Clock::now();
        const int64_t poll_dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_poll).count();
        last_poll = now;
        // Until seek_done the player still reports the old position: keep the target so feeding
        // (paced on position_ms_) is not throttled against a stale clock.
        if (!seek_pending_) {
            seek_prev_pos = 0;
            seek_advances = 0;
            int64_t new_pos = static_cast<int64_t>(pos);
            if (new_pos != position_ms_.exchange(new_pos, std::memory_order_seq_cst)) {
                for (Track* t : {&video_, &audio_}) {
                    if (new_pos >= t->wake_pos_ms.load(std::memory_order_seq_cst)) notify_track(*t);
                }
            }
            if (!paused_ && !buffering_paused_ && !eos_ && have_poll_pos) {
                const double rate = std::max(1.0, playback_rate_.load(std::memory_order_relaxed));
                const uint64_t max_expected =
                    std::max<uint64_t>(750, static_cast<uint64_t>(std::max<int64_t>(50, poll_dt_ms) * rate * 3.0));
                if (pos > prev_poll_pos + max_expected || pos + 250 < prev_poll_pos) {
                    OLOG("clock jump: %llu -> %llu ms (wall=%lld ms, v_sub=%lld a_sub=%lld vq=%lld aq=%lld drop=%u)",
                         static_cast<unsigned long long>(prev_poll_pos), static_cast<unsigned long long>(pos),
                         static_cast<long long>(poll_dt_ms),
                         static_cast<long long>(video_.submitted_ms.load(std::memory_order_relaxed)),
                         static_cast<long long>(audio_.submitted_ms.load(std::memory_order_relaxed)),
                         static_cast<long long>(video_.queued_ms.load(std::memory_order_relaxed)),
                         static_cast<long long>(audio_.queued_ms.load(std::memory_order_relaxed)),
                         dropped_frames_.load(std::memory_order_relaxed));
                }
            }
            prev_poll_pos = pos;
            have_poll_pos = !paused_ && !buffering_paused_ && !eos_;

            // Pause ESPlayer cleanly when video starves so audio does not run ahead of a frozen frame
            // and trigger a post-recovery catch-up burst; resume once 3 s of video has refilled.
            if (cfg_.use_video && !paused_ && !eos_) {
                const int64_t v_sub = video_.submitted_ms.load(std::memory_order_relaxed);
                const int64_t v_q = video_.queued_ms.load(std::memory_order_relaxed);
                bool v_done = false;
                {
                    std::lock_guard<std::mutex> vlock(video_.mutex);
                    v_done = video_.demux_done;
                }
                const int64_t v_ahead = std::max<int64_t>(0, v_sub - new_pos) + v_q;
                if (!buffering_paused_.load(std::memory_order_relaxed)) {
                    if (!v_done && v_q == 0 && v_sub <= new_pos + 250 &&
                        ms_since(started_at) >= stall_grace_until_ms_) {
                        bool paused_now = false;
                        {
                            std::lock_guard<std::mutex> lock(ctrl_mutex_);
                            if (handle_ && running_ && !paused_ && !eos_ && !seek_pending_ &&
                                !buffering_paused_.load(std::memory_order_relaxed)) {
                                const int prc = api_->pause(handle_);
                                if (prc == 0) {
                                    buffering_paused_.store(true, std::memory_order_relaxed);
                                    paused_now = true;
                                }
                            }
                        }
                        if (paused_now) {
                            ++stalls_;
                            OMEGA_PROF_COUNT("play.stalls", 1);
                            in_stall = false;
                            buffering_started = now;
                            last_advance = now;
                            OLOG("video starved -> pausing for rebuffer at %lld ms (v_sub=%lld a_sub=%lld vq=%lld aq=%lld)",
                                 static_cast<long long>(new_pos), static_cast<long long>(v_sub),
                                 static_cast<long long>(audio_.submitted_ms.load(std::memory_order_relaxed)),
                                 static_cast<long long>(v_q),
                                 static_cast<long long>(audio_.queued_ms.load(std::memory_order_relaxed)));
                        }
                    }
                } else if (v_done || v_ahead >= 3000) {
                    bool resumed_now = false;
                    {
                        std::lock_guard<std::mutex> lock(ctrl_mutex_);
                        if (handle_ && running_ && !paused_ && !eos_ &&
                            buffering_paused_.load(std::memory_order_relaxed)) {
                            const int rrc = api_->resume(handle_);
                            buffering_paused_.store(false, std::memory_order_relaxed);
                            resumed_now = (rrc == 0);
                            if (rrc != 0) OLOG("video refilled -> esp resume failed (%d)", rrc);
                        }
                    }
                    if (resumed_now) {
                        last_pos = pos;
                        last_advance = now;
                        OLOG("video refilled -> resuming after %lld ms (v_ahead=%lld ms, done=%d)",
                             static_cast<long long>(ms_since(buffering_started)),
                             static_cast<long long>(v_ahead), v_done ? 1 : 0);
                    }
                }
            }
        } else {
            have_poll_pos = false;
            if (!eos_) {
                const int64_t target = position_ms_.load(std::memory_order_relaxed);
                bool clear_stuck = false;
                if (!paused_) {
                    if (seek_prev_pos > 0 && pos > seek_prev_pos &&
                        std::abs(static_cast<int64_t>(pos) - target) < 10000) {
                        clear_stuck = (++seek_advances >= 2);
                    } else if (pos != seek_prev_pos) {
                        seek_advances = 0;
                    }
                    seek_prev_pos = pos;
                } else {
                    const int64_t t0 = seek_started_us_.load(std::memory_order_relaxed);
                    const int64_t now_us =
                        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
                    if (t0 > 0 && now_us - t0 >= 5000000 &&
                        std::abs(static_cast<int64_t>(pos) - target) < 2000) {
                        clear_stuck = true;
                    }
                }
                if (clear_stuck) {
                    OLOG("control_loop: clearing stuck seek_pending at %llu ms", static_cast<unsigned long long>(pos));
                    seek_started_us_.store(0, std::memory_order_relaxed);
                    seek_pending_ = false;
                    seek_advances = 0;
                    for (Track* t : {&video_, &audio_}) {
                        {
                            std::lock_guard<std::mutex> lock(t->mutex);
                            t->ready_to_feed = true;
                            ++t->buffer_wake_seq;
                        }
                        t->cv.notify_all();
                    }
                }
            }
        }
        if (paused_ || buffering_paused_ || eos_ || ms_since(started_at) < stall_grace_until_ms_) {
            last_advance = Clock::now();
            continue;
        }
        if (pos != last_pos) {
            if (in_stall) {
                int64_t dur = ms_since(last_advance);
                OLOG("stall ended after %lld ms at %llu ms", static_cast<long long>(dur),
                     static_cast<unsigned long long>(pos));
                in_stall = false;
            }
            last_pos = pos;
            last_advance = Clock::now();
        } else if (!in_stall && ms_since(last_advance) > 150 && ms_since(started_at) > 1000) {
            in_stall = true;
            ++stalls_;
            OMEGA_PROF_COUNT("play.stalls", 1);
            const int64_t vq = video_.queued_ms.load(std::memory_order_relaxed);
            const int64_t aq = audio_.queued_ms.load(std::memory_order_relaxed);
            OLOG("stall started at %llu ms (vq=%lld aq=%lld)", static_cast<unsigned long long>(pos),
                 static_cast<long long>(vq), static_cast<long long>(aq));
        }
    }
}

void Player::toggle_pause() {
    bool is_paused = false;
    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        if (!handle_ || !prepared_) return;
        paused_by_focus_ = false;
        if (buffering_paused_.exchange(false, std::memory_order_relaxed)) {
            paused_ = true;
            is_paused = true;
        } else {
            paused_ = !paused_;
            is_paused = paused_;
            int rc = is_paused ? api_->pause(handle_) : api_->resume(handle_);
            if (rc != 0) OLOG("esp %s -> %d", is_paused ? "pause" : "resume", rc);
        }
    }
    esp::set_display_wake_lock(!is_paused);
}

bool Player::set_rate(double rate) {
    playback_rate_.store(rate, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    if (!handle_ || !prepared_) return true;  // applied by control_loop() once prepared + started
    int rc = api_->set_playback_rate(handle_, rate, false);
    if (rc != 0) OLOG("esp set_playback_rate(%.2f) -> %d", rate, rc);
    return rc == 0;
}

void Player::set_audio_delay_ms(int64_t ms) {
    const int64_t prev = audio_delay_ms_.exchange(ms, std::memory_order_acq_rel);
    if (ms == prev) return;
    OLOG("audio delay: %lld -> %lld ms", static_cast<long long>(prev), static_cast<long long>(ms));
    // Minor AVDTP DelayReport jitter (< 25 ms) applies smoothly to upcoming packets without interrupting decode.
    // Larger route switches (e.g. Bluetooth +180 ms <-> TV speaker 0 ms) flush ESPlayer's 6 s pre-submitted
    // packet queue via an in-place seek so A/V sync realigns at once and video PTS never steps backwards.
    if (std::abs(ms - prev) < 25) return;
    if (cfg_.live || !running_.load(std::memory_order_relaxed) || stopped_.load(std::memory_order_relaxed) ||
        start_failed_.load(std::memory_order_relaxed) || runtime_failed_.load(std::memory_order_acquire) ||
        !prepared_.load(std::memory_order_acquire) || started_at_ms_.load(std::memory_order_acquire) <= 0 ||
        eos_.load(std::memory_order_relaxed) || seek_pending_.load(std::memory_order_relaxed) ||
        video_.segments.empty()) {
        return;
    }
    int64_t pos = position_ms_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        if (!handle_ || !running_.load(std::memory_order_relaxed) || stopped_.load(std::memory_order_relaxed)) {
            return;
        }
        uint64_t esp_pos = 0;
        if (api_->get_playing_time && api_->get_playing_time(handle_, &esp_pos) == 0) {
            pos = static_cast<int64_t>(esp_pos);
        }
    }
    seek(pos);
}

PlayerStats Player::stats() {
    PlayerStats s{};
    s.position_ms = position_ms_.load(std::memory_order_relaxed);
    s.video_queued_ms = video_.queued_ms.load(std::memory_order_relaxed);
    s.audio_queued_ms = audio_.queued_ms.load(std::memory_order_relaxed);
    s.video_submitted_ms = video_.submitted_ms.load(std::memory_order_relaxed);
    s.audio_submitted_ms = audio_.submitted_ms.load(std::memory_order_relaxed);
    s.stalls = stalls_;
    s.errors = errors_;
    s.eos = eos_ ? 1 : 0;
    s.duration_ms = duration_ms_;
    const bool buf_paused = buffering_paused_.load(std::memory_order_relaxed);
    s.reconnecting = (video_.reconnecting || audio_.reconnecting || buf_paused) ? 1 : 0;
    s.dropped_frames = dropped_frames_;
    s.dsp_bits = dsp_bits_.load(std::memory_order_relaxed);
    s.dsp_hf = dsp_hf_.load(std::memory_order_relaxed);
    s.video_bitrate_kbps = video_bitrate_kbps_.load(std::memory_order_relaxed);
    s.seeking = seek_pending_.load(std::memory_order_relaxed) ? 1 : 0;
    if (start_failed_.load(std::memory_order_relaxed) || runtime_failed_.load(std::memory_order_acquire)) {
        s.state = -1;
        return s;
    }
    std::unique_lock<std::mutex> lock(ctrl_mutex_, std::try_to_lock);
    if (lock.owns_lock() && handle_) {
        last_state_ = static_cast<esp::State>(api_->get_state(handle_));
        s.state = (buf_paused && last_state_ == esp::STATE_PAUSED) ? esp::STATE_PLAYING : last_state_;
        if (prepared_ && s.state >= esp::STATE_READY && api_->get_adaptive_info) {
            uint64_t adaptive_drops = 0;
            if (api_->get_adaptive_info(handle_, &adaptive_drops, esp::ADAPT_DROPPED_FRAMES) == 0) {
                s.dropped_frames = static_cast<uint32_t>(std::min<uint64_t>(adaptive_drops, UINT32_MAX));
            }
            uint64_t cu_video = 0;
            if (api_->get_adaptive_info(handle_, &cu_video, esp::ADAPT_DROPPED_VIDEO_FOR_CATCHUP) == 0) {
                s.dropped_video_catchup = static_cast<uint32_t>(std::min<uint64_t>(cu_video, UINT32_MAX));
            }
            uint64_t cu_audio = 0;
            if (api_->get_adaptive_info(handle_, &cu_audio, esp::ADAPT_DROPPED_AUDIO_FOR_CATCHUP) == 0) {
                s.dropped_audio_catchup = static_cast<uint32_t>(std::min<uint64_t>(cu_audio, UINT32_MAX));
            }
        }
    } else {
        s.state = (buf_paused && last_state_ == esp::STATE_PAUSED) ? esp::STATE_PLAYING : last_state_;
    }
    return s;
}

void Player::on_error(int err, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    ++p->errors_;
    OLOG("esp error 0x%x (%s)", err, p->api_->get_error_string(err));
    if (!p->prepared_.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lock(p->state_mutex_);
            p->prepare_failed_ = true;
        }
        p->state_cv_.notify_all();
    }
}

void Player::on_buffer_status(esp::StreamType type, esp::BufferStatus status, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    if (status != esp::BUFFER_OVERRUN) {
        Track& t = type == esp::STREAM_VIDEO ? p->video_ : p->audio_;
        {
            std::lock_guard<std::mutex> lock(t.mutex);
            ++t.buffer_wake_seq;
        }
        t.cv.notify_all();
    }
}

void Player::on_eos(void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    p->eos_ = true;
}

void Player::on_ready_to_prepare(esp::StreamType type, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    Track& t = (type == esp::STREAM_VIDEO ? p->video_ : p->audio_);
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        t.ready_to_feed = true;
        ++t.buffer_wake_seq;
    }
    t.cv.notify_all();
}

void Player::on_prepare_done(bool ok, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    if (ok) {
        const int64_t t0 = p->prepare_started_us_.exchange(0, std::memory_order_relaxed);
        if (t0 > 0) {
            const int64_t now_us =
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
            OMEGA_PROF_US("play.esp_prepare", now_us - t0);
        }
    } else {
        OLOG("esp prepare_done ok=0");
    }
    {
        std::lock_guard<std::mutex> lock(p->state_mutex_);
        (ok ? p->prepared_ : p->prepare_failed_) = true;
    }
    p->state_cv_.notify_all();
}

void Player::on_ready_to_seek(esp::StreamType type, uint64_t, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    Track& t = (type == esp::STREAM_VIDEO ? p->video_ : p->audio_);
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        t.ready_to_feed = true;
        ++t.buffer_wake_seq;
    }
    t.cv.notify_all();
}

void Player::on_seek_done(void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    const int64_t t0 = p->seek_started_us_.exchange(0, std::memory_order_relaxed);
    if (t0 > 0) {
        const int64_t now_us =
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        OMEGA_PROF_US("play.seek_to_done", now_us - t0);
    }
    p->seek_pending_ = false;
    for (Track* t : {&p->video_, &p->audio_}) {
        {
            std::lock_guard<std::mutex> lock(t->mutex);
            ++t->buffer_wake_seq;
        }
        t->cv.notify_all();
    }
}

void Player::on_resource_conflicted(void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    ++p->errors_;
    OLOG("esp resource conflicted");
    if (!p->prepared_.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lock(p->state_mutex_);
            p->prepare_failed_ = true;
        }
        p->state_cv_.notify_all();
    } else if (!p->runtime_failed_.load(std::memory_order_relaxed)) {
        // Post-prepare resource conflict means the TV revoked the HW decoder: stop feeding into a dead
        // pipeline and surface state=-1 so PlayerScreen shows the error/retry overlay instead of freezing.
        {
            std::lock_guard<std::mutex> lock(p->state_mutex_);
            if (p->error_.empty()) p->error_ = "TV media resource conflicted";
        }
        p->runtime_failed_.store(true, std::memory_order_release);
        p->running_.store(false, std::memory_order_release);
        for (Track* t : {&p->video_, &p->audio_}) {
            {
                std::lock_guard<std::mutex> lt(t->mutex);
                t->active = false;
            }
            t->cv.notify_all();
        }
    }
}

void Player::on_video_frame_dropped(uint64_t count, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    const uint32_t cur = static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
    const uint32_t prev = p->dropped_frames_.exchange(cur, std::memory_order_relaxed);
    if (cur > prev && (prev == 0 || (cur / 30) > (prev / 30))) {
        OLOG("video frames dropped: total=%u at pos=%lld ms", cur,
             static_cast<long long>(p->position_ms_.load(std::memory_order_relaxed)));
    }
}

void Player::on_sound_focus_changed(void*, int focus_mask, int focus_state,
                                    int reason, int, const char*, void* self) {
    auto* p = static_cast<Player*>(self);
    if (!p || p->shutting_down_esp_.load(std::memory_order_acquire)) return;
    if (!p->prepared_.load(std::memory_order_acquire) || (focus_mask & 1 /* SOUND_STREAM_FOCUS_FOR_PLAYBACK */) == 0) {
        return;
    }
    int wake_action = -1;
    {
        std::lock_guard<std::mutex> lock(p->ctrl_mutex_);
        if (!p->handle_ || !p->running_.load(std::memory_order_relaxed) || p->stopped_.load(std::memory_order_relaxed)) {
            return;
        }
        if (focus_state == 0 /* SOUND_STREAM_FOCUS_STATE_RELEASED */) {
            if (!p->paused_) {
                p->paused_ = true;
                p->paused_by_focus_ = true;
                const bool was_buf_paused = p->buffering_paused_.exchange(false, std::memory_order_relaxed);
                const int rc = was_buf_paused ? 0 : p->api_->pause(p->handle_);
                OLOG("esp audio focus released (reason=%d) -> pause (%d)", reason, rc);
                wake_action = 0;
            }
        } else if (focus_state == 1 /* SOUND_STREAM_FOCUS_STATE_ACQUIRED */) {
            if (p->paused_by_focus_ && p->paused_) {
                p->paused_ = false;
                p->paused_by_focus_ = false;
                const int rc = p->api_->resume(p->handle_);
                OLOG("esp audio focus acquired (reason=%d) -> resume (%d)", reason, rc);
                wake_action = 1;
            }
        }
    }
    if (wake_action >= 0) esp::set_display_wake_lock(wake_action == 1);
}

}  // namespace omega
