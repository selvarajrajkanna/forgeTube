#include "media/mp4.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "media/byte_reader.h"

namespace omega::media {
namespace {

constexpr uint32_t fourcc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) | (uint32_t(uint8_t(s[2])) << 8) |
           uint32_t(uint8_t(s[3]));
}

// Iterates child boxes of a container payload via bounds-checked std::span slices.
template <typename Fn>
void for_each_box(ByteReader c, Fn&& fn) {
    while (c.has(8)) {
        const size_t box_left = c.left();
        uint32_t sz32 = 0, type = 0;
        if (!c.read_u32(sz32) || !c.read_u32(type)) return;
        uint64_t size = sz32;
        uint64_t header = 8;
        if (size == 1) {
            if (!c.read_u64(size)) return;
            header = 16;
        } else if (size == 0) {
            size = static_cast<uint64_t>(box_left);
        }
        if (size < header || size > static_cast<uint64_t>(box_left)) return;
        std::span<const uint8_t> payload;
        if (!c.subspan(static_cast<size_t>(size - header), payload)) return;
        fn(type, ByteReader(payload));
    }
}

// MPEG-4 descriptor length (1-4 bytes, 7 bits each).
uint32_t descriptor_len(ByteReader& c) {
    uint32_t len = 0;
    for (int i = 0; i < 4; ++i) {
        uint8_t b = 0;
        if (!c.read_u8(b)) break;
        len = (len << 7) | (b & 0x7fu);
        if (!(b & 0x80u)) break;
    }
    return len;
}

std::vector<uint8_t> parse_esds_asc(ByteReader c) {
    if (!c.skip(4)) return {};  // version + flags
    while (c.has(2)) {
        uint8_t tag = c.u8();
        uint32_t len = descriptor_len(c);
        if (tag == 0x03) {  // ES_Descriptor
            if (!c.skip(2)) break;
            uint8_t flags = 0;
            if (!c.read_u8(flags)) break;
            if (flags & 0x80u) c.skip(2);
            if (flags & 0x40u) {
                uint8_t url_len = 0;
                if (!c.read_u8(url_len)) break;
                c.skip(url_len);
            }
            if (flags & 0x20u) c.skip(2);
        } else if (tag == 0x04) {  // DecoderConfigDescriptor
            c.skip(13);
        } else if (tag == 0x05) {  // DecoderSpecificInfo = AudioSpecificConfig
            const size_t take = std::min<size_t>(len, c.left());
            std::span<const uint8_t> asc;
            if (!c.subspan(take, asc)) return {};
            return {asc.begin(), asc.end()};
        } else {
            c.skip(len);
        }
    }
    return {};
}

constexpr uint32_t kMaxMoofSamples = 65536;

// Inspects a buffered moof payload without mutating reader state to extract total sample count and duration.
void peek_moof_timing(std::span<const uint8_t> moof, uint32_t default_dur, uint64_t& out_samples,
                      uint64_t& out_duration) {
    out_samples = 0;
    out_duration = 0;
    for_each_box(ByteReader(moof), [&](uint32_t type, ByteReader traf) {
        if (type != fourcc("traf")) return;
        uint32_t def_duration = default_dur;
        for_each_box(traf, [&](uint32_t t, ByteReader c) {
            if (t == fourcc("tfhd")) {
                uint32_t vf = 0, track_id = 0;
                if (!c.read_u32(vf) || !c.read_u32(track_id)) return;
                uint32_t flags = vf & 0xffffffu;
                if ((flags & 0x1u) && !c.skip(8)) return;
                if ((flags & 0x2u) && !c.skip(4)) return;
                if (flags & 0x8u) c.read_u32(def_duration);
            } else if (t == fourcc("trun")) {
                uint32_t vf = 0, count = 0;
                if (!c.read_u32(vf) || !c.read_u32(count)) return;
                uint32_t flags = vf & 0xffffffu;
                if ((flags & 0x1u) && !c.skip(4)) return;
                if ((flags & 0x4u) && !c.skip(4)) return;
                size_t entry_bytes = ((flags & 0x100u) ? 4 : 0) + ((flags & 0x200u) ? 4 : 0) +
                                     ((flags & 0x400u) ? 4 : 0) + ((flags & 0x800u) ? 4 : 0);
                uint32_t budget = out_samples < kMaxMoofSamples ? static_cast<uint32_t>(kMaxMoofSamples - out_samples) : 0;
                uint32_t max_count = entry_bytes ? static_cast<uint32_t>(std::min<size_t>(c.left() / entry_bytes, budget))
                                                 : std::min<uint32_t>(count, budget);
                count = std::min(count, max_count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t d = (flags & 0x100u) ? c.u32() : def_duration;
                    if (flags & 0x200u) c.skip(4);
                    if (flags & 0x400u) c.skip(4);
                    if (flags & 0x800u) c.skip(4);
                    if (d > 0) {
                        uint64_t next_dur = 0;
                        if (!checked_add_u64(out_duration, d, next_dur)) return;
                        ++out_samples;
                        out_duration = next_dur;
                    }
                }
            }
        });
    });
}

constexpr uint64_t kMaxBoxBytes = 128ULL << 20;
constexpr uint64_t kMaxMetaBoxBytes = 16ULL << 20;
constexpr size_t kReadExactChunk = 64 * 1024;

// Integer (ticks * 1000 + timescale/2) / timescale: uses 32-bit hardware UDIV on AArch32 when in range,
// avoiding __aeabi_l2d / __aeabi_d2lz soft-float conversions per sample.
inline int64_t scale_ticks_to_ms(int64_t ticks, uint32_t timescale) {
    if (ticks <= 0 || timescale == 0) return 0;
    if (timescale == 1000u) return ticks;
    const uint64_t u = static_cast<uint64_t>(ticks);
    const uint32_t half = timescale >> 1;
    if (u <= (UINT32_MAX - half) / 1000u) {
        return static_cast<int64_t>((static_cast<uint32_t>(u) * 1000u + half) / timescale);
    }
    if (u <= (UINT64_MAX - half) / 1000u) {
        const uint64_t ms = (u * 1000ull + half) / timescale;
        return static_cast<int64_t>(std::min<uint64_t>(ms, static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
    }
    const uint64_t ms = mul_div_u64(u, 1000ull, timescale);
    return static_cast<int64_t>(std::min<uint64_t>(ms, static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
}

inline int64_t compute_sample_pts(uint64_t dts, int32_t cto, int64_t media_time) {
    constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const int64_t dts_i64 = dts > kMaxI64 ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(dts);
    return saturating_sub_i64(saturating_add_i64(dts_i64, static_cast<int64_t>(cto)), media_time);
}

}  // namespace

bool Fmp4Reader::read_exact(std::vector<uint8_t>& buf, uint64_t n) {
    if (n > kMaxBoxBytes) {
        error_ = "box too large";
        return false;
    }
    const size_t target = static_cast<size_t>(n);
    if (target == 0) {
        buf.clear();
        return true;
    }
    // Grow incrementally so a truncated stream with a corrupt multi-MB box header never allocates tens of MB up front.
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

bool Fmp4Reader::skip(uint64_t n) { return skip_bytes(n); }

bool Fmp4Reader::read_box_header(uint32_t& type, uint64_t& payload) {
    uint8_t h[16];
    if (read_bytes(h, 8) != 8) return false;
    uint64_t size = (uint32_t(h[0]) << 24) | (uint32_t(h[1]) << 16) | (uint32_t(h[2]) << 8) | h[3];
    type = (uint32_t(h[4]) << 24) | (uint32_t(h[5]) << 16) | (uint32_t(h[6]) << 8) | h[7];
    uint64_t header = 8;
    if (size == 1) {
        if (read_bytes(h + 8, 8) != 8) return false;
        size = 0;
        for (int i = 8; i < 16; ++i) size = size << 8 | h[i];
        header = 16;
    }
    if (size < header) {
        error_ = "bad box size";
        return false;
    }
    payload = size - header;
    return true;
}

bool Fmp4Reader::read_header() {
    std::vector<uint8_t> buf;
    for (;;) {
        uint32_t type;
        uint64_t payload;
        if (!read_box_header(type, payload)) {
            if (error_.empty()) error_ = "eof before moov";
            return false;
        }
        if (type == fourcc("moov")) {
            if (payload > kMaxMetaBoxBytes || !read_exact(buf, payload)) {
                error_ = payload > kMaxMetaBoxBytes ? "box too large" : "truncated box";
                return false;
            }
            if (!parse_moov(buf)) return false;
            break;
        }
        if (!skip(payload)) {
            error_ = "truncated box";
            return false;
        }
    }
    const bool is_video =
        (track_.codec == Codec::H264 || track_.codec == Codec::VP9 || track_.codec == Codec::AV1);
    if (is_video && track_.default_duration > 0) {
        set_track_fps(track_, track_.timescale, track_.default_duration);
    }
    // Peek at the next box: YouTube (and ffmpeg's global_sidx) put the segment index right here.
    uint64_t start = offset_;
    uint32_t type;
    uint64_t payload;
    if (!read_box_header(type, payload)) return true;  // header-only file
    uint64_t payload_start = offset_;
    if (payload > kMaxMetaBoxBytes || !read_exact(buf, payload)) return true;
    if (type == fourcc("sidx")) {
        parse_sidx(buf, offset_);
        // If trex had no default duration, peek the first moof once (kept in pending_ for read_fragment).
        if (is_video && track_.fps_num == 0) {
            uint64_t next_start = offset_;
            uint32_t next_type = 0;
            uint64_t next_payload = 0;
            if (read_box_header(next_type, next_payload)) {
                uint64_t next_payload_start = offset_;
                if (next_payload <= kMaxMetaBoxBytes && read_exact(buf, next_payload)) {
                    has_pending_ = true;
                    pending_type_ = next_type;
                    pending_start_ = next_start;
                    pending_payload_start_ = next_payload_start;
                    pending_.swap(buf);
                }
            }
        }
    } else {
        has_pending_ = true;
        pending_type_ = type;
        pending_start_ = start;
        pending_payload_start_ = payload_start;
        pending_.swap(buf);
    }
    if (is_video && track_.fps_num == 0 && has_pending_ && pending_type_ == fourcc("moof")) {
        uint64_t samples = 0, total_dur = 0;
        peek_moof_timing(pending_, track_.default_duration, samples, total_dur);
        if (samples > 0 && total_dur > 0 &&
            samples <= std::numeric_limits<uint64_t>::max() / std::max<uint64_t>(1, track_.timescale)) {
            set_track_fps(track_, static_cast<uint64_t>(track_.timescale) * samples, total_dur);
        }
    }
    return true;
}

void Fmp4Reader::parse_sidx(std::span<const uint8_t> sidx, uint64_t sidx_end) {
    ByteReader c(sidx);
    uint8_t version = 0;
    if (!c.read_u8(version) || !c.skip(3 + 4)) return;  // flags, reference_ID
    uint32_t timescale = 0;
    if (!c.read_u32(timescale) || timescale == 0) return;
    uint64_t earliest = 0, first_offset = 0;
    if (version == 0) {
        uint32_t e32 = 0, f32 = 0;
        if (!c.read_u32(e32) || !c.read_u32(f32)) return;
        earliest = e32;
        first_offset = f32;
    } else {
        if (!c.read_u64(earliest) || !c.read_u64(first_offset)) return;
    }
    uint16_t count = 0;
    if (!c.skip(2) || !c.read_u16(count)) return;
    const size_t max_entries = c.left() / 12;
    const size_t n = std::min<size_t>(count, max_entries);
    if (n == 0) return;
    segments_.reserve(segments_.size() + n);
    uint64_t offset = 0;
    if (!checked_add_u64(sidx_end, first_offset, offset)) return;
    uint64_t time = earliest;
    constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    for (size_t i = 0; i < n; ++i) {
        uint32_t ref = 0, duration = 0;
        if (!c.read_u32(ref) || !c.read_u32(duration) || !c.skip(4)) break;  // SAP info
        uint32_t size = ref & 0x7fffffffu;
        int64_t media_shift = mul_div_i64(track_.media_time, timescale, track_.timescale);
        int64_t time_i64 = time > kMaxI64 ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(time);
        int64_t start_ticks = saturating_sub_i64(time_i64, media_shift);
        uint64_t dts = mul_div_u64(time, track_.timescale, timescale);
        uint64_t start_ms_u =
            mul_div_u64(static_cast<uint64_t>(std::max<int64_t>(start_ticks, 0)), 1000ULL, timescale);
        int64_t start_ms =
            start_ms_u > kMaxI64 ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(start_ms_u);
        segments_.push_back({offset, start_ms, dts});
        if (!checked_add_u64(offset, size, offset) || !checked_add_u64(time, duration, time)) break;
    }
}

bool Fmp4Reader::parse_moov(std::span<const uint8_t> moov) {
    for_each_box(ByteReader(moov), [&](uint32_t type, ByteReader c) {
        if (type == fourcc("mvex")) {
            for_each_box(c, [&](uint32_t t, ByteReader e) {
                if (t != fourcc("trex")) return;
                if (!e.skip(4 + 4 + 4)) return;  // version/flags, track_ID, default_sample_description_index
                e.read_u32(track_.default_duration);
                e.read_u32(track_.default_size);
                e.read_u32(track_.default_flags);
            });
        } else if (type == fourcc("trak")) {
            for_each_box(c, [&](uint32_t t, ByteReader trak) {
                if (t == fourcc("edts")) {
                    for_each_box(trak, [&](uint32_t et, ByteReader e) {
                        if (et != fourcc("elst")) return;
                        uint8_t version = 0;
                        uint32_t count = 0;
                        if (!e.read_u8(version) || !e.skip(3) || !e.read_u32(count)) return;
                        const size_t entry_size = (version == 1) ? 20u : 12u;
                        const size_t n = std::min<size_t>(count, e.left() / entry_size);
                        for (size_t i = 0; i < n; ++i) {
                            int64_t media_time = -1;
                            if (version == 1) {
                                uint64_t mt = 0;
                                if (!e.skip(8) || !e.read_u64(mt)) break;
                                media_time = static_cast<int64_t>(mt);
                            } else {
                                uint32_t mt = 0;
                                if (!e.skip(4) || !e.read_u32(mt)) break;
                                media_time = static_cast<int32_t>(mt);
                            }
                            if (!e.skip(4)) break;
                            if (media_time >= 0) {
                                track_.media_time = media_time;
                                break;
                            }
                        }
                    });
                } else if (t == fourcc("mdia")) {
                    for_each_box(trak, [&](uint32_t mt, ByteReader mdia) {
                        if (mt == fourcc("mdhd")) {
                            uint8_t version = 0;
                            if (!mdia.read_u8(version) || !mdia.skip(3 + (version == 1 ? 16 : 8))) return;
                            mdia.read_u32(track_.timescale);
                        } else if (mt == fourcc("minf")) {
                            for_each_box(mdia, [&](uint32_t it, ByteReader minf) {
                                if (it != fourcc("stbl")) return;
                                for_each_box(minf, [&](uint32_t st, ByteReader stbl) {
                                    if (st != fourcc("stsd")) return;
                                    if (!stbl.skip(8)) return;  // version/flags + entry_count
                                    for_each_box(stbl, [&](uint32_t entry, ByteReader se) {
                                        uint32_t config = 0;  // codec configuration box of a video entry
                                        if (entry == fourcc("avc1") || entry == fourcc("avc3")) {
                                            track_.codec = Codec::H264;
                                            config = fourcc("avcC");
                                        } else if (entry == fourcc("av01")) {
                                            track_.codec = Codec::AV1;
                                            config = fourcc("av1C");
                                        } else if (entry == fourcc("vp09")) {
                                            track_.codec = Codec::VP9;
                                            config = fourcc("vpcC");
                                        }
                                        if (config) {
                                            uint16_t w = 0, h = 0;
                                            if (!se.skip(24) || !se.read_u16(w) || !se.read_u16(h) || !se.skip(50))
                                                return;
                                            track_.width = w;
                                            track_.height = h;
                                            for_each_box(se, [&](uint32_t ct, ByteReader cc) {
                                                if (ct == config) {
                                                    if (config == fourcc("av1C")) {
                                                        std::span<const uint8_t> rem = cc.remaining();
                                                        if (rem.size() >= 4) {
                                                            uint8_t flags = rem[2];
                                                            if (flags & 0x40u) track_.bits_per_channel = 10;
                                                            if (flags & 0x20u) track_.bits_per_channel = 12;
                                                            uint8_t csp = flags & 0x03u;  // chroma_sample_position: 1=vertical (left,half), 2=colocated (left,top)
                                                            if (csp == 1) {
                                                                track_.chroma_siting_horz = 1;
                                                                track_.chroma_siting_vert = 2;
                                                            } else if (csp == 2) {
                                                                track_.chroma_siting_horz = 1;
                                                                track_.chroma_siting_vert = 1;
                                                            }
                                                            cc.skip(4);
                                                        }
                                                        std::span<const uint8_t> tail = cc.remaining();
                                                        track_.codec_data.assign(tail.begin(), tail.end());
                                                    } else if (config == fourcc("vpcC")) {
                                                        // ISO/IEC 14496-15 VPCodecConfigurationBox (FullBox v1: 4B version/flags + 8B record).
                                                        std::span<const uint8_t> rem = cc.remaining();
                                                        if (rem.size() >= 12 && rem[0] == 1) {
                                                            uint8_t depth = rem[6] >> 4;
                                                            if (depth == 8 || depth == 10 || depth == 12) track_.bits_per_channel = depth;
                                                            uint8_t sub = (rem[6] >> 1) & 0x07u;  // 0=4:2:0 vertical (left,half), 1=4:2:0 colocated (left,top)
                                                            if (sub == 0) {
                                                                track_.chroma_siting_horz = 1;
                                                                track_.chroma_siting_vert = 2;
                                                            } else if (sub == 1) {
                                                                track_.chroma_siting_horz = 1;
                                                                track_.chroma_siting_vert = 1;
                                                            }
                                                            if (!track_.has_color) {
                                                                uint8_t prim = rem[7], tc = rem[8], mat = rem[9];
                                                                if (prim != 2 || tc != 2) {
                                                                    track_.has_color = true;
                                                                    track_.color_primaries = prim;
                                                                    track_.transfer_characteristics = tc;
                                                                    track_.matrix_coefficients = mat;
                                                                    track_.color_range = (rem[6] & 0x01u) ? 2 : 1;
                                                                }
                                                            }
                                                        }
                                                    } else {
                                                        std::span<const uint8_t> tail = cc.remaining();
                                                        track_.codec_data.assign(tail.begin(), tail.end());
                                                    }
                                                } else if (ct == fourcc("colr")) {
                                                    if (cc.has(11)) {
                                                        uint32_t colr_type = cc.u32();
                                                        if (colr_type == fourcc("nclx")) {
                                                            track_.has_color = true;
                                                            track_.color_primaries = cc.u16();
                                                            track_.transfer_characteristics = cc.u16();
                                                            track_.matrix_coefficients = cc.u16();
                                                            // ISO BMFF nclx full_range_flag (0=limited, 1=full) -> Matroska Range (1=limited, 2=full).
                                                            track_.color_range = (cc.u8() >> 7) ? 2 : 1;
                                                        }
                                                    }
                                                } else if (ct == fourcc("mdcv")) {
                                                    if (cc.has(24)) {
                                                        track_.has_mdcv = true;
                                                        for (int i = 0; i < 3; ++i) {
                                                            track_.display_primaries_x[i] = cc.u16();
                                                            track_.display_primaries_y[i] = cc.u16();
                                                        }
                                                        track_.white_point_x = cc.u16();
                                                        track_.white_point_y = cc.u16();
                                                        track_.max_luminance = cc.u32();
                                                        track_.min_luminance = cc.u32();
                                                    }
                                                } else if (ct == fourcc("clli")) {
                                                    if (cc.has(4)) {
                                                        track_.has_clli = true;
                                                        track_.max_cll = cc.u16();
                                                        track_.max_fall = cc.u16();
                                                    }
                                                }
                                            });
                                            update_hdr_flag(track_);
                                        } else if (entry == fourcc("mp4a")) {
                                            uint16_t ch = 0;
                                            uint32_t sr = 0;
                                            if (!se.skip(16) || !se.read_u16(ch) || !se.skip(6) || !se.read_u32(sr))
                                                return;
                                            track_.codec = Codec::AAC;
                                            track_.channels = ch;
                                            track_.sample_rate = sr >> 16;
                                            for_each_box(se, [&](uint32_t ct, ByteReader cc) {
                                                if (ct == fourcc("esds")) track_.codec_data = parse_esds_asc(cc);
                                            });
                                        }
                                    });
                                });
                            });
                        }
                    });
                }
            });
        }
    });
    // VP9 and AV1 (with empty configOBUs) decoders need no configuration record (frame headers carry sequence OBUs).
    if (track_.codec == Codec::Unknown || track_.timescale == 0 ||
        (track_.codec_data.empty() && track_.codec != Codec::VP9 && track_.codec != Codec::AV1)) {
        error_ = "unsupported or incomplete moov";
        return false;
    }
    return true;
}

bool Fmp4Reader::parse_moof(std::span<const uint8_t> moof, uint64_t moof_start) {
    active_runs_ = 0;
    uint32_t total_samples = 0;
    for_each_box(ByteReader(moof), [&](uint32_t type, ByteReader traf) {
        if (type != fourcc("traf")) return;
        uint64_t base = moof_start;
        uint64_t next_data_pos = moof_start;
        bool has_prev_run = false;
        uint32_t def_duration = track_.default_duration, def_size = track_.default_size, def_flags = track_.default_flags;
        for_each_box(traf, [&](uint32_t t, ByteReader c) {
            if (t == fourcc("tfhd")) {
                uint32_t vf = 0, track_id = 0;
                if (!c.read_u32(vf) || !c.read_u32(track_id)) return;
                uint32_t flags = vf & 0xffffffu;
                if (flags & 0x1u) {
                    if (!c.read_u64(base)) return;
                    next_data_pos = base;
                }
                if ((flags & 0x2u) && !c.skip(4)) return;
                if ((flags & 0x8u) && !c.read_u32(def_duration)) return;
                if ((flags & 0x10u) && !c.read_u32(def_size)) return;
                if (flags & 0x20u) c.read_u32(def_flags);
            } else if (t == fourcc("tfdt")) {
                uint8_t version = 0;
                if (!c.read_u8(version) || !c.skip(3)) return;
                if (version == 1) {
                    uint64_t dts = 0;
                    if (c.read_u64(dts)) next_dts_ = dts;
                } else {
                    uint32_t dts = 0;
                    if (c.read_u32(dts)) next_dts_ = dts;
                }
            } else if (t == fourcc("trun")) {
                if (total_samples >= kMaxMoofSamples) return;
                uint32_t vf = 0, count = 0;
                if (!c.read_u32(vf) || !c.read_u32(count)) return;
                uint8_t version = uint8_t(vf >> 24);
                uint32_t flags = vf & 0xffffffu;
                uint64_t data_start = has_prev_run ? next_data_pos : base;
                if (flags & 0x1u) {
                    uint32_t off_raw = 0;
                    if (!c.read_u32(off_raw)) return;
                    int64_t data_offset = static_cast<int64_t>(static_cast<int32_t>(off_raw));
                    if (data_offset < 0) {
                        uint64_t neg = static_cast<uint64_t>(-data_offset);
                        if (neg > base) return;  // invalid negative offset before file start
                        data_start = base - neg;
                    } else if (!checked_add_u64(base, static_cast<uint64_t>(data_offset), data_start)) {
                        return;
                    }
                }
                uint32_t first_flags = def_flags;
                if ((flags & 0x4u) && !c.read_u32(first_flags)) return;
                size_t entry_bytes = ((flags & 0x100u) ? 4 : 0) + ((flags & 0x200u) ? 4 : 0) +
                                     ((flags & 0x400u) ? 4 : 0) + ((flags & 0x800u) ? 4 : 0);
                uint32_t budget = kMaxMoofSamples - total_samples;
                uint32_t max_count = entry_bytes ? static_cast<uint32_t>(std::min<size_t>(c.left() / entry_bytes, budget))
                                                 : std::min<uint32_t>(count, budget);
                count = std::min(count, max_count);
                if (active_runs_ == runs_.size()) runs_.emplace_back();
                Run& run = runs_[active_runs_++];
                run.data_start = data_start;
                run.samples.clear();
                run.samples.reserve(count);
                uint64_t run_bytes = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t dur = (flags & 0x100u) ? c.u32() : def_duration;
                    const uint32_t sz = (flags & 0x200u) ? c.u32() : def_size;
                    if (!checked_add_u64(run_bytes, sz, run_bytes)) break;
                    const uint32_t sf = (flags & 0x400u) ? c.u32() : (i == 0 && (flags & 0x4u) ? first_flags : def_flags);
                    const uint32_t cto_raw = (flags & 0x800u) ? c.u32() : 0;
                    const int32_t cto = version == 0 ? static_cast<int32_t>(std::min<uint32_t>(cto_raw, INT32_MAX))
                                                     : static_cast<int32_t>(cto_raw);
                    run.samples.push_back(RunSample{dur, sz, sf, cto});
                }
                total_samples += static_cast<uint32_t>(run.samples.size());
                if (!checked_add_u64(run.data_start, run_bytes, next_data_pos)) {
                    next_data_pos = std::numeric_limits<uint64_t>::max();
                }
                has_prev_run = true;
            }
        });
    });
    return active_runs_ > 0;
}

bool Fmp4Reader::read_fragment(std::deque<Sample>& out) {
    auto& buf = frag_buf_;
    for (;;) {
        uint64_t box_start = 0, payload_start = 0, payload = 0;
        uint32_t type = 0;
        bool from_pending = false;
        if (has_pending_) {
            has_pending_ = false;
            from_pending = true;
            type = pending_type_;
            box_start = pending_start_;
            payload_start = pending_payload_start_;
            buf.swap(pending_);
            payload = buf.size();
        } else {
            box_start = offset_;
            if (!read_box_header(type, payload)) return false;
            payload_start = offset_;
        }

        if (type == fourcc("moof")) {
            if (!from_pending && (payload > kMaxMetaBoxBytes || !read_exact(buf, payload))) {
                error_ = payload > kMaxMetaBoxBytes ? "box too large" : "truncated box";
                return false;
            }
            if (!parse_moof(buf, box_start)) {
                error_ = "moof without trun";
                return false;
            }
        } else if (type == fourcc("mdat") && active_runs_ > 0) {
            uint64_t mdat_end = 0;
            if (payload > kMaxBoxBytes || !checked_add_u64(payload_start, payload, mdat_end)) {
                error_ = "box too large";
                return false;
            }
            const size_t initial_out = out.size();
            const uint64_t initial_dts = next_dts_;
            const std::span<const Run> runs(runs_.data(), active_runs_);

            // Fast zero-copy path (100% of YouTube DASH fMP4): verify runs are monotonic inside mdat
            // and stream each sample straight into Sample::data without retaining a multi-MB frag_buf_.
            bool can_stream = !from_pending;
            if (can_stream) {
                uint64_t cursor = payload_start;
                for (const Run& run : runs) {
                    uint64_t at = run.data_start;
                    if (at < cursor || at > mdat_end) {
                        can_stream = false;
                        break;
                    }
                    for (const RunSample& rs : run.samples) {
                        if (rs.size > mdat_end - at) {
                            can_stream = false;
                            break;
                        }
                        at += rs.size;
                    }
                    if (!can_stream) break;
                    cursor = at;
                }
            }

            if (can_stream) {
                constexpr size_t kStreamBatch = 12;
                bool streamed_any = false;
                auto rollback_if_unflushed = [&] {
                    if (!streamed_any) {
                        out.resize(initial_out);
                        next_dts_ = initial_dts;
                    }
                };
                for (const Run& run : runs) {
                    if (run.data_start > offset_ && !skip(run.data_start - offset_)) {
                        rollback_if_unflushed();
                        error_ = "truncated box";
                        return false;
                    }
                    for (const RunSample& rs : run.samples) {
                        Sample s;
                        if (rs.size > 0) {
                            s.data.allocate(rs.size, pool_.get());
                            if (read_bytes(s.data.data(), rs.size) != rs.size) {
                                rollback_if_unflushed();
                                error_ = "truncated box";
                                return false;
                            }
                        }
                        const int64_t pts = compute_sample_pts(next_dts_, rs.cto, track_.media_time);
                        s.pts_ms = scale_ticks_to_ms(pts, track_.timescale);
                        s.duration_ms = scale_ticks_to_ms(rs.duration, track_.timescale);
                        s.key = !(rs.flags & 0x10000);
                        out.push_back(std::move(s));
                        next_dts_ += rs.duration;
                        if (batch_cb_ && out.size() >= kStreamBatch) {
                            streamed_any = true;
                            if (!batch_cb_(out)) {
                                active_runs_ = 0;
                                return false;
                            }
                        }
                    }
                }
                if (mdat_end > offset_ && !skip(mdat_end - offset_)) {
                    rollback_if_unflushed();
                    error_ = "truncated box";
                    return false;
                }
                active_runs_ = 0;
                return true;
            }

            // Fallback for non-monotonic runs or pre-buffered mdat.
            if (!from_pending && !read_exact(buf, payload)) {
                error_ = "truncated box";
                return false;
            }
            uint64_t buf_end = 0;
            if (!checked_add_u64(payload_start, buf.size(), buf_end)) {
                error_ = "sample outside mdat";
                return false;
            }
            for (const Run& run : runs) {
                uint64_t at = run.data_start;
                for (const RunSample& rs : run.samples) {
                    if (at < payload_start || at > buf_end || rs.size > buf_end - at) {
                        out.resize(initial_out);
                        next_dts_ = initial_dts;
                        error_ = "sample outside mdat";
                        return false;
                    }
                    Sample s;
                    const uint8_t* src = buf.data() + (at - payload_start);
                    s.data.assign(src, src + rs.size, pool_.get());
                    const int64_t pts = compute_sample_pts(next_dts_, rs.cto, track_.media_time);
                    s.pts_ms = scale_ticks_to_ms(pts, track_.timescale);
                    s.duration_ms = scale_ticks_to_ms(rs.duration, track_.timescale);
                    s.key = !(rs.flags & 0x10000);
                    out.push_back(std::move(s));
                    next_dts_ += rs.duration;
                    at += rs.size;
                }
            }
            active_runs_ = 0;
            if (frag_buf_.capacity() > 256 * 1024) std::vector<uint8_t>().swap(frag_buf_);
            return true;
        } else if (!from_pending) {
            if (!skip(payload)) {
                error_ = "truncated box";
                return false;
            }
        }
    }
}

}  // namespace omega::media
