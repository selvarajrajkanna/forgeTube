#include "media/demuxer.h"

#include <algorithm>
#include <chrono>
#include <cstddef>

#include "omega_rust.h"

namespace omega::media {
namespace {

Codec codec_from_i32(int32_t v) {
    switch (v) {
        case 1: return Codec::H264;
        case 2: return Codec::AAC;
        case 3: return Codec::VP9;
        case 4: return Codec::AV1;
        case 5: return Codec::Opus;
        default: return Codec::Unknown;
    }
}

int32_t codec_to_i32(Codec c) {
    switch (c) {
        case Codec::H264: return 1;
        case Codec::AAC: return 2;
        case Codec::VP9: return 3;
        case Codec::AV1: return 4;
        case Codec::Opus: return 5;
        default: return 0;
    }
}

TrackInfo from_ffi_track(const OmegaRustTrackInfo& t) {
    TrackInfo out;
    out.container = t.container == 1 ? Container::WebM : Container::Mp4;
    out.codec = codec_from_i32(t.codec);
    out.track_number = t.track_number;
    out.timescale = t.timescale;
    out.timecode_scale = t.timecode_scale;
    out.media_time = t.media_time;
    if (t.codec_data && t.codec_data_len > 0) {
        out.codec_data.assign(t.codec_data, t.codec_data + t.codec_data_len);
    }
    out.width = t.width;
    out.height = t.height;
    out.channels = t.channels;
    out.sample_rate = t.sample_rate;
    out.default_duration = t.default_duration;
    out.default_size = t.default_size;
    out.default_flags = t.default_flags;
    out.fps_num = t.fps_num;
    out.fps_den = t.fps_den;
    out.has_color = t.has_color;
    out.has_hdr = t.has_hdr;
    out.color_primaries = t.color_primaries;
    out.transfer_characteristics = t.transfer_characteristics;
    out.matrix_coefficients = t.matrix_coefficients;
    out.color_range = t.color_range;
    out.bits_per_channel = t.bits_per_channel;
    out.chroma_siting_horz = t.chroma_siting_horz;
    out.chroma_siting_vert = t.chroma_siting_vert;
    out.has_mdcv = t.has_mdcv;
    for (int i = 0; i < 3; ++i) {
        out.display_primaries_x[i] = t.display_primaries_x[i];
        out.display_primaries_y[i] = t.display_primaries_y[i];
    }
    out.white_point_x = t.white_point_x;
    out.white_point_y = t.white_point_y;
    out.max_luminance = t.max_luminance;
    out.min_luminance = t.min_luminance;
    out.has_clli = t.has_clli;
    out.max_cll = t.max_cll;
    out.max_fall = t.max_fall;
    return out;
}

OmegaRustTrackInfo to_ffi_track(const TrackInfo& t) {
    OmegaRustTrackInfo out{};
    out.container = t.container == Container::WebM ? 1 : 0;
    out.codec = codec_to_i32(t.codec);
    out.track_number = t.track_number;
    out.timescale = t.timescale;
    out.timecode_scale = t.timecode_scale;
    out.media_time = t.media_time;
    out.codec_data = t.codec_data.empty() ? nullptr : t.codec_data.data();
    out.codec_data_len = t.codec_data.size();
    out.width = t.width;
    out.height = t.height;
    out.channels = t.channels;
    out.sample_rate = t.sample_rate;
    out.default_duration = t.default_duration;
    out.default_size = t.default_size;
    out.default_flags = t.default_flags;
    out.fps_num = t.fps_num;
    out.fps_den = t.fps_den;
    out.has_color = t.has_color;
    out.has_hdr = t.has_hdr;
    out.color_primaries = t.color_primaries;
    out.transfer_characteristics = t.transfer_characteristics;
    out.matrix_coefficients = t.matrix_coefficients;
    out.color_range = t.color_range;
    out.bits_per_channel = t.bits_per_channel;
    out.chroma_siting_horz = t.chroma_siting_horz;
    out.chroma_siting_vert = t.chroma_siting_vert;
    out.has_mdcv = t.has_mdcv;
    for (int i = 0; i < 3; ++i) {
        out.display_primaries_x[i] = t.display_primaries_x[i];
        out.display_primaries_y[i] = t.display_primaries_y[i];
    }
    out.white_point_x = t.white_point_x;
    out.white_point_y = t.white_point_y;
    out.max_luminance = t.max_luminance;
    out.min_luminance = t.min_luminance;
    out.has_clli = t.has_clli;
    out.max_cll = t.max_cll;
    out.max_fall = t.max_fall;
    return out;
}

void track_sink(void* ctx, const OmegaRustTrackInfo* t) {
    if (ctx && t) *static_cast<TrackInfo*>(ctx) = from_ffi_track(*t);
}

void segment_sink(void* ctx, const OmegaRustSegment* s) {
    if (ctx && s) static_cast<std::vector<Segment>*>(ctx)->push_back({s->offset, s->start_ms, s->start_dts});
}

void str_sink(void* ctx, const char* data, size_t len) {
    if (ctx) static_cast<std::string*>(ctx)->assign(data ? data : "", len);
}

struct FragmentSinkCtx {
    std::deque<Sample>* out;
    size_t batch_base;
    SamplePool* pool;
    Demuxer::BatchCb* batch_cb;
    Sample staging;
};

bool sink_has_batch_cb(void* ctx) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    return c && c->batch_cb && static_cast<bool>(*c->batch_cb);
}

uint8_t* sink_alloc_sample(void* ctx, size_t len) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    c->staging = Sample{};
    if (len > 0) c->staging.data.allocate(len, c->pool);
    return c->staging.data.data();
}

void sink_commit_sample(void* ctx, int64_t pts_ms, int64_t duration_ms, bool key) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    c->staging.pts_ms = pts_ms;
    c->staging.duration_ms = duration_ms;
    c->staging.key = key;
    c->out->push_back(std::move(c->staging));
}

void sink_set_duration(void* ctx, size_t rel_idx, int64_t duration_ms) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    const size_t idx = c->batch_base + rel_idx;
    if (idx < c->out->size()) (*c->out)[idx].duration_ms = duration_ms;
}

bool sink_flush_batch(void* ctx, size_t count) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    if (!c->batch_cb || !*c->batch_cb) return true;
    if (c->out->size() <= c->batch_base) return true;
    const size_t avail = c->out->size() - c->batch_base;
    const size_t take = std::min(count, avail);
    if (c->batch_base == 0 && take == c->out->size()) {
        std::deque<Sample> batch;
        batch.swap(*c->out);
        return (*c->batch_cb)(batch);
    }
    std::deque<Sample> batch;
    for (size_t i = 0; i < take; ++i) {
        batch.push_back(std::move((*c->out)[c->batch_base + i]));
    }
    c->out->erase(c->out->begin() + static_cast<std::ptrdiff_t>(c->batch_base),
                  c->out->begin() + static_cast<std::ptrdiff_t>(c->batch_base + take));
    return (*c->batch_cb)(batch);
}

void sink_rollback(void* ctx) {
    auto* c = static_cast<FragmentSinkCtx*>(ctx);
    c->staging = Sample{};
    if (c->out->size() > c->batch_base) c->out->resize(c->batch_base);
}

class RustDemuxerWrapper final : public Demuxer {
public:
    explicit RustDemuxerWrapper(ReadFn read) : read_(std::move(read)) {
        raw_ = omega_rust_demuxer_open(this, &RustDemuxerWrapper::read_trampoline);
        sync_track();
    }

    RustDemuxerWrapper(ReadFn read, const TrackInfo& track, const Segment& segment) : read_(std::move(read)) {
        track_ = track;
        OmegaRustTrackInfo ffi_track = to_ffi_track(track);
        OmegaRustSegment ffi_seg{segment.offset, segment.start_ms, segment.start_dts};
        raw_ = omega_rust_demuxer_resume(this, &RustDemuxerWrapper::read_trampoline, &ffi_track, &ffi_seg);
    }

    ~RustDemuxerWrapper() override {
        omega_rust_demuxer_free(raw_);
        raw_ = nullptr;
    }

    bool read_header() override {
        io_wait_us_ = 0;
        bool ok = omega_rust_demuxer_read_header(raw_);
        sync_track();
        segments_.clear();
        omega_rust_demuxer_segments(raw_, &segment_sink, &segments_);
        sync_error();
        return ok;
    }

    bool read_fragment(std::deque<Sample>& out) override {
        io_wait_us_ = 0;
        FragmentSinkCtx ctx{&out, out.size(), pool_.get(), &batch_cb_, Sample{}};
        OmegaRustSampleSink sink{&ctx, &sink_has_batch_cb, &sink_alloc_sample, &sink_commit_sample,
                                 &sink_set_duration, &sink_flush_batch, &sink_rollback};
        bool ok = omega_rust_demuxer_read_fragment(raw_, &sink);
        if (!ok) sync_error();
        return ok;
    }

    int64_t last_io_wait_us() const override { return io_wait_us_; }

private:
    static size_t read_trampoline(void* ctx, uint8_t* dst, size_t n) {
        auto* self = static_cast<RustDemuxerWrapper*>(ctx);
        if (!self || !self->read_) return 0;
        const auto t0 = std::chrono::steady_clock::now();
        const size_t got = self->read_(dst, n);
        self->io_wait_us_ += std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
        return got;
    }

    void sync_track() { omega_rust_demuxer_track(raw_, &track_sink, &track_); }
    void sync_error() { omega_rust_demuxer_error(raw_, &str_sink, &error_); }

    ReadFn read_;
    int64_t io_wait_us_ = 0;
    OmegaRustDemuxer* raw_ = nullptr;
};

}  // namespace

const char* codec_name(Codec c) {
    switch (c) {
        case Codec::H264: return "H.264";
        case Codec::AAC: return "AAC";
        case Codec::VP9: return "VP9";
        case Codec::AV1: return "AV1";
        case Codec::Opus: return "Opus";
        default: return "unknown";
    }
}

std::unique_ptr<Demuxer> open_demuxer(Demuxer::ReadFn read) {
    return std::make_unique<RustDemuxerWrapper>(std::move(read));
}

std::unique_ptr<Demuxer> resume_demuxer(Demuxer::ReadFn read, const TrackInfo& track, const Segment& segment) {
    return std::make_unique<RustDemuxerWrapper>(std::move(read), track, segment);
}

}  // namespace omega::media
