#pragma once

#include <span>

#include "media/demuxer.h"

namespace omega::media {

// Sequential reader for single-track fragmented MP4 (the layout YouTube serves for DASH):
// ftyp, moov, [sidx], then moof+mdat pairs. Works on a forward-only byte source.
class Fmp4Reader : public Demuxer {
public:
    explicit Fmp4Reader(ReadFn read) : Demuxer(std::move(read), 0) {}
    // Resumes at a segment boundary (after a seek) of a stream whose header was already parsed.
    // YouTube fragments carry no tfdt, so the segment's decode time comes from the sidx.
    Fmp4Reader(ReadFn read, const TrackInfo& track, const Segment& segment)
        : Demuxer(std::move(read), segment.offset), next_dts_(segment.start_dts) {
        track_ = track;
    }

    // Reads up to and including moov (and the sidx index that follows it, when present).
    bool read_header() override;
    bool read_fragment(std::deque<Sample>& out) override;

private:
    struct RunSample {
        uint32_t duration;
        uint32_t size;
        uint32_t flags;
        int32_t cto;
    };
    struct Run {
        uint64_t data_start = 0;  // absolute offset of first sample
        std::vector<RunSample> samples;
    };

    bool read_box_header(uint32_t& type, uint64_t& payload);
    bool read_exact(std::vector<uint8_t>& buf, uint64_t n);
    bool skip(uint64_t n);
    bool parse_moov(std::span<const uint8_t> moov);
    bool parse_moof(std::span<const uint8_t> moof, uint64_t moof_start);
    void parse_sidx(std::span<const uint8_t> sidx, uint64_t sidx_end);

    uint64_t next_dts_ = 0;
    std::vector<Run> runs_;
    size_t active_runs_ = 0;

    // A box read ahead by read_header() (the first moof when there is no sidx).
    bool has_pending_ = false;
    uint32_t pending_type_ = 0;
    uint64_t pending_start_ = 0, pending_payload_start_ = 0;
    std::vector<uint8_t> pending_;
    std::vector<uint8_t> frag_buf_;
};

}  // namespace omega::media
