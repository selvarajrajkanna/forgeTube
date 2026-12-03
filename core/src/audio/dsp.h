#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "media/demuxer.h"

namespace omega::audio {

// 64-byte cache-line aligned, uninitialized PCM output buffer: avoids per-frame zero-fill on resize
// and aligns final PCM writes to full Cortex-A72 cache lines for hardware Write-Streaming mode.
class PcmBuffer {
public:
    PcmBuffer() = default;
    ~PcmBuffer() { release(); }
    PcmBuffer(const PcmBuffer&) = delete;
    PcmBuffer& operator=(const PcmBuffer&) = delete;
    PcmBuffer(PcmBuffer&& o) noexcept
        : ptr_(std::exchange(o.ptr_, nullptr)), size_(std::exchange(o.size_, 0)), cap_(std::exchange(o.cap_, 0)) {}
    PcmBuffer& operator=(PcmBuffer&& o) noexcept {
        if (this != &o) {
            release();
            ptr_ = std::exchange(o.ptr_, nullptr);
            size_ = std::exchange(o.size_, 0);
            cap_ = std::exchange(o.cap_, 0);
        }
        return *this;
    }

    uint8_t* data() noexcept { return ptr_; }
    const uint8_t* data() const noexcept { return ptr_; }
    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return cap_; }
    void clear() noexcept { size_ = 0; }

    void resize_uninit(size_t n) {
        if (n > cap_) {
            release();
            const size_t alloc_cap = (n + 63u) & ~size_t{63};
            ptr_ = static_cast<uint8_t*>(::operator new[](alloc_cap, std::align_val_t{64}));
            cap_ = alloc_cap;
        }
        size_ = n;
    }

private:
    void release() noexcept {
        if (ptr_) {
            ::operator delete[](ptr_, std::align_val_t{64});
            ptr_ = nullptr;
            cap_ = 0;
        }
        size_ = 0;
    }

    uint8_t* ptr_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

struct PcmFrame {
    PcmBuffer data;
    int64_t pts_ms = 0;
    int64_t duration_ms = 0;
};

// High-precision floating-point decode, polyphase sinc resampling (44.1 -> 48 kHz), linear
// loudness + ITU-R BS.1770-5 parabolic true-peak auto-headroom scaling, ADAA2 soft-peak guard,
// ISO 226:2023 48 kHz psychoacoustic noise shaping, and fixed-20 ms PCM output pipeline.
// Keeps the source waveform strictly linear without dynamic compression, EQ coloration, or TV DSP effects.
class Pipeline {
public:
    Pipeline();
    ~Pipeline();
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    bool init(const media::TrackInfo& track, bool has_loudness_db, double loudness_db, int pcm_bits);
    bool reconfigure_bits(int pcm_bits);

    // Decodes one compressed audio packet. Set emit_output=false while priming after a seek so
    // MDCT overlap and the FIR resampler state stabilize before playback resumes.
    bool process(const uint8_t* data, size_t size, int64_t pts_ms, bool emit_output, std::vector<PcmFrame>& out);
    void flush(std::vector<PcmFrame>& out);
    void reset();

    int output_sample_rate() const;
    int output_channels() const;
    int source_sample_rate() const;
    int pcm_bits() const;
    int hf_mode() const;  // 0: off/bypass, 1: 16 kHz brickwall -> 20 kHz, 2: 12 kHz SWB -> 20 kHz
    double attenuation_db() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace omega::audio
