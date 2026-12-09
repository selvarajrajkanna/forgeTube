#include "media/webm.h"

#include <algorithm>
#include <bit>
#include <limits>

#include "media/byte_reader.h"

namespace omega::media {
namespace {

// Matroska element IDs (marker bits kept, as written in the file).
constexpr uint32_t kEbml = 0x1A45DFA3;
constexpr uint32_t kSegment = 0x18538067;
constexpr uint32_t kInfo = 0x1549A966;
constexpr uint32_t kTimecodeScale = 0x2AD7B1;
constexpr uint32_t kTracks = 0x1654AE6B;
constexpr uint32_t kTrackEntry = 0xAE;
constexpr uint32_t kTrackNumber = 0xD7;
constexpr uint32_t kTrackType = 0x83;
constexpr uint32_t kCodecId = 0x86;
constexpr uint32_t kCodecPrivate = 0x63A2;
constexpr uint32_t kDefaultDuration = 0x23E383;
constexpr uint32_t kVideo = 0xE0;
constexpr uint32_t kPixelWidth = 0xB0;
constexpr uint32_t kPixelHeight = 0xBA;
constexpr uint32_t kColour = 0x55B0;
constexpr uint32_t kMatrixCoefficients = 0x55B1;
constexpr uint32_t kBitsPerChannel = 0x55B2;
constexpr uint32_t kChromaSitingHorz = 0x55B7;
constexpr uint32_t kChromaSitingVert = 0x55B8;
constexpr uint32_t kRange = 0x55B9;
constexpr uint32_t kTransferCharacteristics = 0x55BA;
constexpr uint32_t kPrimaries = 0x55BB;
constexpr uint32_t kMaxCLL = 0x55BC;
constexpr uint32_t kMaxFALL = 0x55BD;
constexpr uint32_t kMasteringMetadata = 0x55D0;
constexpr uint32_t kPrimaryRChromaticityX = 0x55D1;
constexpr uint32_t kPrimaryRChromaticityY = 0x55D2;
constexpr uint32_t kPrimaryGChromaticityX = 0x55D3;
constexpr uint32_t kPrimaryGChromaticityY = 0x55D4;
constexpr uint32_t kPrimaryBChromaticityX = 0x55D5;
constexpr uint32_t kPrimaryBChromaticityY = 0x55D6;
constexpr uint32_t kWhitePointChromaticityX = 0x55D7;
constexpr uint32_t kWhitePointChromaticityY = 0x55D8;
constexpr uint32_t kLuminanceMax = 0x55D9;
constexpr uint32_t kLuminanceMin = 0x55DA;
constexpr uint32_t kAudio = 0xE1;
constexpr uint32_t kSamplingFrequency = 0xB5;
constexpr uint32_t kChannels = 0x9F;
constexpr uint32_t kCues = 0x1C53BB6B;
constexpr uint32_t kCuePoint = 0xBB;
constexpr uint32_t kCueTime = 0xB3;
constexpr uint32_t kCueTrackPositions = 0xB7;
constexpr uint32_t kCueTrack = 0xF7;
constexpr uint32_t kCueClusterPosition = 0xF1;
constexpr uint32_t kCluster = 0x1F43B675;
constexpr uint32_t kTimecode = 0xE7;
constexpr uint32_t kSimpleBlock = 0xA3;
constexpr uint32_t kBlockGroup = 0xA0;
constexpr uint32_t kBlock = 0xA1;
constexpr uint32_t kReferenceBlock = 0xFB;

uint64_t to_uint(ByteReader c) {
    std::span<const uint8_t> rem = c.remaining();
    uint64_t v = 0;
    for (size_t i = 0; i < rem.size() && i < 8; ++i) v = (v << 8) | rem[i];
    return v;
}

double to_float(ByteReader c) {
    if (c.left() == 4) return std::bit_cast<float>(static_cast<uint32_t>(to_uint(c)));
    if (c.left() == 8) return std::bit_cast<double>(to_uint(c));
    return 0.0;
}

// Iterates the child elements of a master element payload via bounds-checked std::span slices.
template <typename Fn>
void for_each_element(ByteReader c, Fn&& fn) {
    while (c.has(2)) {
        uint64_t id = 0, size = 0;
        bool unknown = false;
        if (!c.read_ebml_vint(id, true) || !c.read_ebml_vint(size, false, &unknown) || unknown || size > c.left())
            return;
        std::span<const uint8_t> payload;
        if (!c.subspan(static_cast<size_t>(size), payload)) return;
        fn(static_cast<uint32_t>(id), ByteReader(payload));
    }
}

constexpr uint64_t kMaxElemBytes = 128ULL << 20;
constexpr uint64_t kMaxMetaElemBytes = 16ULL << 20;
constexpr size_t kReadExactChunk = 64 * 1024;

// Fast-path for YouTube's standard 1 ms WebM TimecodeScale (avoids 64-bit soft division per frame on AArch32).
inline int64_t ticks_to_ms(int64_t ticks, uint64_t scale) {
    if (ticks <= 0 || scale == 0) return 0;
    if (scale == 1000000ull) return ticks;
    const uint64_t u = static_cast<uint64_t>(ticks);
    constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (u <= (std::numeric_limits<uint64_t>::max() - 500000ull) / scale) {
        const uint64_t ms = (u * scale + 500000ull) / 1000000ull;
        return static_cast<int64_t>(std::min<uint64_t>(ms, kMaxI64));
    }
    const uint64_t ms = mul_div_u64(u, scale, 1000000ull);
    return static_cast<int64_t>(std::min<uint64_t>(ms, kMaxI64));
}

}  // namespace

bool WebmReader::read_vint(uint64_t& value, bool keep_marker, bool& unknown) {
    uint8_t b[8];
    if (read_bytes(b, 1) != 1) return false;
    if (b[0] == 0) {
        error_ = "bad EBML vint";
        return false;
    }
    int len = std::countl_zero(b[0]) + 1;
    if (keep_marker && len > 4) {
        error_ = "bad EBML id";
        return false;
    }
    if (len > 1) {
        size_t got = read_bytes(b + 1, static_cast<size_t>(len - 1));
        if (got != static_cast<size_t>(len - 1)) return false;
    }
    ByteReader c(b, static_cast<size_t>(len));
    return c.read_ebml_vint(value, keep_marker, keep_marker ? nullptr : &unknown);
}

bool WebmReader::read_element_header(uint32_t& id, uint64_t& size, bool& unknown) {
    uint64_t raw_id;
    bool ignored;
    if (!read_vint(raw_id, true, ignored)) return false;
    id = static_cast<uint32_t>(raw_id);
    return read_vint(size, false, unknown);
}

bool WebmReader::read_exact(std::vector<uint8_t>& buf, uint64_t n) {
    if (n > kMaxElemBytes) {
        error_ = "element too large";
        return false;
    }
    const size_t target = static_cast<size_t>(n);
    if (target == 0) {
        buf.clear();
        return true;
    }
    // Grow incrementally so a truncated stream with a corrupt multi-MB element header never allocates tens of MB up front.
    size_t got_total = 0;
    buf.resize(std::min<size_t>(target, kReadExactChunk));
    while (got_total < target) {
        if (got_total == buf.size()) {
            buf.resize(std::min<size_t>(target, buf.size() * 2));
        }
        const size_t want = buf.size() - got_total;
        const size_t got = read_bytes(buf.data() + got_total, want);
        got_total += got;
        if (got != want) {
            buf.clear();
            return false;
        }
    }
    return true;
}

bool WebmReader::skip(uint64_t n) { return skip_bytes(n); }

bool WebmReader::read_header() {
    track_.container = Container::WebM;
    std::vector<uint8_t> buf;
    uint32_t id;
    uint64_t size;
    bool unknown;
    if (!read_element_header(id, size, unknown) || id != kEbml || unknown || !skip(size)) {
        if (error_.empty()) error_ = "not an EBML file";
        return false;
    }
    if (!read_element_header(id, size, unknown) || id != kSegment) {
        if (error_.empty()) error_ = "no Segment";
        return false;
    }
    segment_data_ = offset_;
    bool have_tracks = false;
    for (;;) {
        if (!read_element_header(id, size, unknown)) {
            if (!have_tracks && error_.empty()) error_ = "eof before Tracks";
            return have_tracks;  // header-only file
        }
        if (id == kCluster) {
            has_pending_ = true;
            pending_id_ = id;
            break;
        }
        if (unknown) {
            error_ = "unknown-size element in Segment header";
            return false;
        }
        if (id == kInfo || id == kTracks || id == kCues) {
            if (size > kMaxMetaElemBytes || !read_exact(buf, size)) {
                error_ = size > kMaxMetaElemBytes ? "element too large" : "truncated element";
                return false;
            }
            if (id == kInfo && !parse_info(buf)) return false;
            if (id == kTracks) {
                if (!parse_tracks(buf)) return false;
                have_tracks = true;
            }
            if (id == kCues) parse_cues(buf);
        } else if (!skip(size)) {
            error_ = "truncated element";
            return false;
        }
    }
    if (!have_tracks) {
        error_ = "Cluster before Tracks";
        return false;
    }
    return true;
}

bool WebmReader::parse_info(std::span<const uint8_t> info) {
    for_each_element(ByteReader(info), [&](uint32_t id, ByteReader c) {
        if (id == kTimecodeScale) timecode_scale_ = to_uint(c);
    });
    if (timecode_scale_ == 0) {
        error_ = "bad TimecodeScale";
        return false;
    }
    track_.timescale = static_cast<uint32_t>(std::max<uint64_t>(1, 1000000000ull / timecode_scale_));
    return true;
}

bool WebmReader::parse_tracks(std::span<const uint8_t> tracks) {
    for_each_element(ByteReader(tracks), [&](uint32_t id, ByteReader entry) {
        if (id != kTrackEntry || track_.track_number) return;  // keep the first video/audio track
        uint64_t number = 0, type = 0, default_duration_ns = 0;
        std::string codec_id;
        TrackInfo t = track_;
        for_each_element(entry, [&](uint32_t eid, ByteReader c) {
            if (eid == kTrackNumber) number = to_uint(c);
            else if (eid == kTrackType) type = to_uint(c);
            else if (eid == kCodecId) {
                std::span<const uint8_t> rem = c.remaining();
                codec_id.assign(reinterpret_cast<const char*>(rem.data()), rem.size());
            } else if (eid == kCodecPrivate) {
                std::span<const uint8_t> rem = c.remaining();
                t.codec_data.assign(rem.begin(), rem.end());
            } else if (eid == kDefaultDuration) default_duration_ns = to_uint(c);
            else if (eid == kVideo) {
                for_each_element(c, [&](uint32_t vid, ByteReader v) {
                    if (vid == kPixelWidth) t.width = static_cast<uint32_t>(to_uint(v));
                    else if (vid == kPixelHeight) t.height = static_cast<uint32_t>(to_uint(v));
                    else if (vid == kColour) {
                        t.has_color = true;
                        for_each_element(v, [&](uint32_t cid, ByteReader col) {
                            if (cid == kMatrixCoefficients) t.matrix_coefficients = static_cast<uint16_t>(to_uint(col));
                            else if (cid == kBitsPerChannel) t.bits_per_channel = static_cast<uint32_t>(to_uint(col));
                            else if (cid == kChromaSitingHorz) t.chroma_siting_horz = static_cast<uint8_t>(to_uint(col));
                            else if (cid == kChromaSitingVert) t.chroma_siting_vert = static_cast<uint8_t>(to_uint(col));
                            else if (cid == kRange) t.color_range = static_cast<uint8_t>(to_uint(col));
                            else if (cid == kTransferCharacteristics) t.transfer_characteristics = static_cast<uint16_t>(to_uint(col));
                            else if (cid == kPrimaries) t.color_primaries = static_cast<uint16_t>(to_uint(col));
                            else if (cid == kMaxCLL) { t.has_clli = true; t.max_cll = static_cast<uint16_t>(to_uint(col)); }
                            else if (cid == kMaxFALL) { t.has_clli = true; t.max_fall = static_cast<uint16_t>(to_uint(col)); }
                            else if (cid == kMasteringMetadata) {
                                t.has_mdcv = true;
                                for_each_element(col, [&](uint32_t mid, ByteReader m) {
                                    if (mid == kPrimaryRChromaticityX) t.display_primaries_x[2] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kPrimaryRChromaticityY) t.display_primaries_y[2] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kPrimaryGChromaticityX) t.display_primaries_x[0] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kPrimaryGChromaticityY) t.display_primaries_y[0] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kPrimaryBChromaticityX) t.display_primaries_x[1] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kPrimaryBChromaticityY) t.display_primaries_y[1] = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kWhitePointChromaticityX) t.white_point_x = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kWhitePointChromaticityY) t.white_point_y = safe_float_to_u16(to_float(m) * 50000.0 + 0.5);
                                    else if (mid == kLuminanceMax) t.max_luminance = safe_float_to_u32(to_float(m) * 10000.0 + 0.5);
                                    else if (mid == kLuminanceMin) t.min_luminance = safe_float_to_u32(to_float(m) * 10000.0 + 0.5);
                                });
                            }
                        });
                        update_hdr_flag(t);
                    }
                });
            } else if (eid == kAudio) {
                for_each_element(c, [&](uint32_t aid, ByteReader a) {
                    if (aid == kSamplingFrequency) t.sample_rate = safe_float_to_u32(to_float(a));
                    else if (aid == kChannels) t.channels = static_cast<uint32_t>(to_uint(a));
                });
            }
        });
        if (type != 1 && type != 2) return;  // video / audio only
        while (!codec_id.empty() && codec_id.back() == '\0') codec_id.pop_back();
        if (codec_id == "V_VP9") t.codec = Codec::VP9;
        else if (codec_id == "V_AV1") t.codec = Codec::AV1;
        else if (codec_id == "V_MPEG4/ISO/AVC") t.codec = Codec::H264;
        else if (codec_id == "A_AAC") t.codec = Codec::AAC;
        else if (codec_id == "A_OPUS") t.codec = Codec::Opus;
        const uint64_t def_ms = (default_duration_ns <= std::numeric_limits<uint64_t>::max() - 500000ull)
                                    ? (default_duration_ns + 500000ull) / 1000000ull
                                    : default_duration_ns / 1000000ull;
        t.default_duration = static_cast<uint32_t>(std::min<uint64_t>(def_ms, UINT32_MAX));
        if (type == 1 && default_duration_ns > 0) {
            set_track_fps(t, 1000000000ULL, default_duration_ns);
        }
        if (t.codec == Codec::AV1 && t.codec_data.size() >= 4) {
            uint8_t flags = t.codec_data[2];
            if (t.bits_per_channel <= 8) {
                if (flags & 0x40) t.bits_per_channel = 10;
                if (flags & 0x20) t.bits_per_channel = 12;
            }
            if (!t.chroma_siting_horz && !t.chroma_siting_vert) {
                uint8_t csp = flags & 0x03;
                if (csp == 1) {
                    t.chroma_siting_horz = 1;
                    t.chroma_siting_vert = 2;
                } else if (csp == 2) {
                    t.chroma_siting_horz = 1;
                    t.chroma_siting_vert = 1;
                }
            }
            t.codec_data.erase(t.codec_data.begin(), t.codec_data.begin() + 4);
        }
        t.track_number = number;
        track_ = std::move(t);
        if (track_.codec == Codec::Unknown) error_ = "unsupported codec " + codec_id;
    });
    if (!track_.track_number) {
        error_ = "no video/audio track";
        return false;
    }
    return track_.codec != Codec::Unknown;
}

void WebmReader::parse_cues(std::span<const uint8_t> cues) {
    segments_.clear();
    for_each_element(ByteReader(cues), [&](uint32_t id, ByteReader point) {
        if (id != kCuePoint) return;
        uint64_t time = 0, position = 0;
        bool have_position = false;
        for_each_element(point, [&](uint32_t pid, ByteReader c) {
            if (pid == kCueTime) {
                time = to_uint(c);
            } else if (pid == kCueTrackPositions && !have_position) {
                uint64_t tnum = 0, pos = 0;
                bool got_pos = false;
                for_each_element(c, [&](uint32_t tid, ByteReader t) {
                    if (tid == kCueTrack) tnum = to_uint(t);
                    else if (tid == kCueClusterPosition) { pos = to_uint(t); got_pos = true; }
                });
                if (got_pos && (!tnum || !track_.track_number || tnum == track_.track_number)) {
                    position = pos;
                    have_position = true;
                }
            }
        });
        if (!have_position) return;
        uint64_t seg_offset = 0;
        if (!checked_add_u64(segment_data_, position, seg_offset)) return;
        constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        int64_t time_i64 = time > kMaxI64 ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(time);
        int64_t ms = ticks_to_ms(time_i64, timecode_scale_);
        segments_.push_back({seg_offset, ms, 0});
    });
}

bool WebmReader::parse_block(const uint8_t* p, size_t n, bool has_reference,
                             std::deque<Sample>& out) {
    ByteReader c(p, n);
    uint64_t track = 0;
    if (!c.read_ebml_vint(track, false) || !c.has(3)) {
        error_ = "bad block header";
        return false;
    }
    if (track != track_.track_number) return true;
    uint16_t rel_u = 0;
    uint8_t flags = 0;
    if (!c.read_u16(rel_u) || !c.read_u8(flags)) {
        error_ = "bad block header";
        return false;
    }
    int16_t rel = static_cast<int16_t>(rel_u);
    if (flags & 0x06u) {
        error_ = "laced blocks are not supported";
        return false;
    }
    std::span<const uint8_t> payload = c.remaining();
    Sample s;
    s.data.assign(payload.data(), payload.data() + payload.size(), pool_.get());
    s.pts_ms = ticks_to_ms(saturating_add_i64(cluster_time_, rel), timecode_scale_);
    s.key = !has_reference;
    out.push_back(std::move(s));
    return true;
}

// Blocks carry no duration: derive it from the next frame's timestamp, or the last known delta.
void WebmReader::finish_cluster(std::deque<Sample>& out, size_t first) {
    for (size_t i = first; i < out.size(); ++i) {
        if (i + 1 < out.size() && out[i + 1].pts_ms > out[i].pts_ms) {
            out[i].duration_ms = out[i + 1].pts_ms - out[i].pts_ms;
            last_delta_ms_ = out[i].duration_ms;
        } else {
            out[i].duration_ms = track_.default_duration ? track_.default_duration : last_delta_ms_;
        }
    }
}

bool WebmReader::read_fragment(std::deque<Sample>& out) {
    auto& buf = frag_buf_;
    const size_t first = out.size();
    bool in_cluster = false;
    bool streamed_any = false;
    constexpr size_t kStreamBatch = 12;
    auto rollback_if_unflushed = [&] {
        if (!streamed_any) out.resize(first);
    };
    auto flush_ready_batch = [&]() -> bool {
        // Keep the newest frame in `out` as 1-frame lookahead so every flushed frame gets its exact duration_ms.
        if (!batch_cb_ || out.size() <= first + kStreamBatch) return true;
        const size_t ready = out.size() - 1;
        std::deque<Sample> batch;
        for (size_t i = first; i < ready; ++i) {
            if (out[i + 1].pts_ms > out[i].pts_ms) {
                out[i].duration_ms = out[i + 1].pts_ms - out[i].pts_ms;
                last_delta_ms_ = out[i].duration_ms;
            } else {
                out[i].duration_ms = track_.default_duration ? track_.default_duration : last_delta_ms_;
            }
            batch.push_back(std::move(out[i]));
        }
        Sample tail = std::move(out.back());
        out.resize(first);
        out.push_back(std::move(tail));
        streamed_any = true;
        return batch_cb_(batch);
    };
    for (;;) {
        uint32_t id;
        uint64_t size = 0;
        bool unknown = false;
        if (has_pending_) {
            has_pending_ = false;
            id = pending_id_;
        } else if (!read_element_header(id, size, unknown)) {
            if (out.size() > first || streamed_any) {
                finish_cluster(out, first);
                return true;
            }
            return false;
        }
        if (id == kCluster) {
            // Descend without reading the payload: the children follow as if they were siblings.
            if (in_cluster) {
                has_pending_ = true;
                pending_id_ = id;
                finish_cluster(out, first);
                return true;
            }
            in_cluster = true;
            cluster_time_ = 0;
            continue;
        }
        if (unknown) {
            rollback_if_unflushed();
            error_ = "unknown-size element";
            return false;
        }
        if (id == kSimpleBlock) {
            uint64_t elem_end = 0;
            if (size > kMaxElemBytes || !checked_add_u64(offset_, size, elem_end)) {
                rollback_if_unflushed();
                error_ = "element too large";
                return false;
            }
            uint64_t track = 0;
            bool ignored = false;
            if (!read_vint(track, false, ignored) || offset_ > elem_end || elem_end - offset_ < 3) {
                rollback_if_unflushed();
                if (error_.empty()) error_ = "bad block header";
                return false;
            }
            uint8_t hdr[3];
            if (read_bytes(hdr, 3) != 3) {
                rollback_if_unflushed();
                error_ = "truncated element";
                return false;
            }
            const uint64_t payload_len = elem_end - offset_;
            if (track != track_.track_number) {
                if (!skip(payload_len)) {
                    rollback_if_unflushed();
                    error_ = "truncated element";
                    return false;
                }
                continue;
            }
            const int16_t rel = static_cast<int16_t>(static_cast<uint16_t>(hdr[0]) << 8 | hdr[1]);
            const uint8_t flags = hdr[2];
            if (flags & 0x06u) {
                rollback_if_unflushed();
                error_ = "laced blocks are not supported";
                return false;
            }
            Sample s;
            if (payload_len > 0) {
                s.data.allocate(static_cast<size_t>(payload_len), pool_.get());
                if (read_bytes(s.data.data(), s.data.size()) != s.data.size()) {
                    rollback_if_unflushed();
                    error_ = "truncated element";
                    return false;
                }
            }
            s.pts_ms = ticks_to_ms(saturating_add_i64(cluster_time_, rel), timecode_scale_);
            s.key = (flags & 0x80u) != 0;
            out.push_back(std::move(s));
            if (!flush_ready_batch()) return false;
        } else if (id == kTimecode || id == kBlockGroup) {
            if (size > kMaxMetaElemBytes || !read_exact(buf, size)) {
                rollback_if_unflushed();
                error_ = size > kMaxMetaElemBytes ? "element too large" : "truncated element";
                return false;
            }
            if (id == kTimecode) {
                const uint64_t raw_tc = to_uint(ByteReader(buf));
                constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
                cluster_time_ = raw_tc > kMaxI64 ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(raw_tc);
            } else {
                std::span<const uint8_t> block;
                bool has_block = false;
                bool has_reference = false;
                for_each_element(ByteReader(buf), [&](uint32_t gid, ByteReader c) {
                    if (gid == kBlock) {
                        block = c.remaining();
                        has_block = true;
                    } else if (gid == kReferenceBlock) {
                        has_reference = true;
                    }
                });
                if (has_block && !parse_block(block.data(), block.size(), has_reference, out)) {
                    rollback_if_unflushed();
                    return false;
                }
                if (has_block && !flush_ready_batch()) return false;
            }
        } else if (!skip(size)) {  // Cues / Tags / Void / CRC-32 ...
            rollback_if_unflushed();
            error_ = "truncated element";
            return false;
        }
    }
}

}  // namespace omega::media
