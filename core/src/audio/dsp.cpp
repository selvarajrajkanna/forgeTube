#include "audio/dsp.h"

#include <opus.h>
#include <opus_multistream.h>
#include <neaacdec.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <utility>

#include "util/log.h"

namespace omega::audio {
namespace {

constexpr int kTargetRate = 48000;
constexpr int kTargetChannels = 2;
constexpr int kFrameSamples = 960;        // 20 ms exact at 48 kHz
constexpr int kHalfTaps = 80;             // 160-tap Kaiser sinc (~125 dB stopband, flat to 20 kHz)
constexpr int kTaps = kHalfTaps * 2;
static_assert(kTaps % 8 == 0, "kTaps must be a multiple of 8 for 2x4-wide NEON MAC");
constexpr double kKaiserBeta = 12.6;
constexpr double kSincCutoff = 0.479;
constexpr double kPi = 3.14159265358979323846;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
inline float32x4_t neon_fma(float32x4_t acc, float32x4_t a, float32x4_t b) {
#if defined(__ARM_FEATURE_FMA)
    return vfmaq_f32(acc, a, b);
#else
    return vmlaq_f32(acc, a, b);
#endif
}

inline float32x4_t neon_fnma(float32x4_t acc, float32x4_t a, float32x4_t b) {
#if defined(__ARM_FEATURE_FMA)
    return vfmsq_f32(acc, a, b);
#else
    return vmlsq_f32(acc, a, b);
#endif
}

// 32-bit ARMv8 + AArch64 compatible horizontal sum (avoids AArch64-only vaddvq_f32).
inline float neon_hsum(float32x4_t v) {
    float32x2_t pair = vadd_f32(vget_low_f32(v), vget_high_f32(v));
    pair = vpadd_f32(pair, pair);
    return vget_lane_f32(pair, 0);
}

// 32-bit ARMv8 + AArch64 compatible horizontal max (avoids AArch64-only vmaxvq_f32).
inline float neon_hmax(float32x4_t v) {
    float32x2_t pair = vmax_f32(vget_low_f32(v), vget_high_f32(v));
    pair = vpmax_f32(pair, pair);
    return vget_lane_f32(pair, 0);
}

inline float32x4_t neon_rev4(float32x4_t v) {
    const float32x4_t r = vrev64q_f32(v);
    return vcombine_f32(vget_high_f32(r), vget_low_f32(r));
}

// Hardware ARMv8-A round-to-nearest-even float32x4 -> int32x4 (1 instruction instead of 4).
// GCC 12's 32-bit <arm_neon.h> omits the vcvtnq_s32_f32 intrinsic even on -march=armv8-a, though
// its backend and GAS natively support vcvtn.s32.f32 on Q-registers.
inline int32x4_t neon_cvtn_s32(float32x4_t v) {
#if defined(__aarch64__)
    return vcvtnq_s32_f32(v);
#elif defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 8)
    int32x4_t out;
    __asm__("vcvtn.s32.f32\t%q0, %q1" : "=w"(out) : "w"(v));
    return out;
#else
    const float32x4_t b = vbslq_f32(vcltq_f32(v, vdupq_n_f32(0.0f)), vdupq_n_f32(-0.5f), vdupq_n_f32(0.5f));
    return vcvtq_s32_f32(vaddq_f32(v, b));
#endif
}

// Full IEEE float32 precision (~23.8-bit, <= 1 ULP) reciprocal square root via NEON estimate + 2 NR steps.
// Uses (x * y) * y ordering inside vrsqrtsq_f32 so normal inputs down to 1e-24 never overflow y*y.
inline float32x4_t neon_rsqrt(float32x4_t x) {
    float32x4_t y = vrsqrteq_f32(x);
    y = vmulq_f32(y, vrsqrtsq_f32(vmulq_f32(x, y), y));
    y = vmulq_f32(y, vrsqrtsq_f32(vmulq_f32(x, y), y));
    return y;
}

// Branchless 4-wide NEON IEEE-754 log2f matching scalar fast_log2f; stays 100% inside NEON Q-registers
// (eliminates Cortex-A72 VFP<->GPR cross-domain vmov stalls). Caller guarantees all lanes > 0.
inline float32x4_t neon_fast_log2f(float32x4_t x) {
    const uint32x4_t bits = vreinterpretq_u32_f32(x);
    const int32x4_t exp_i = vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(bits, 23)), vdupq_n_s32(127));
    const uint32x4_t m_bits = vorrq_u32(vandq_u32(bits, vdupq_n_u32(0x007FFFFFu)), vdupq_n_u32(0x3F800000u));
    const float32x4_t m = vreinterpretq_f32_u32(m_bits);
    const float32x4_t poly =
        neon_fma(vdupq_n_f32(-1.67487759f), m, neon_fma(vdupq_n_f32(2.02466578f), m, vdupq_n_f32(-0.34484843f)));
    return vaddq_f32(vcvtq_f32_s32(exp_i), poly);
}
#endif

// Branchless IEEE-754 log2f for spectral envelope / SFM / dB math (~0.008 log2 ≈ 0.025 dB max error, monotonic).
// Eliminates softfp libm calls on 32-bit ARM; never used on PCM audio samples.
inline float fast_log2f(float x) {
    const uint32_t bits = std::bit_cast<uint32_t>(x);
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127;
    const float m = std::bit_cast<float>((bits & 0x007FFFFFu) | 0x3F800000u);  // [1.0, 2.0)
    const float poly = (-0.34484843f * m + 2.02466578f) * m - 1.67487759f;
    return static_cast<float>(exp) + poly;
}

double bessel_i0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double half_x = 0.5 * x;
    for (int k = 1; k <= 40; ++k) {
        const double f = half_x / static_cast<double>(k);
        term *= f * f;
        sum += term;
        if (term < sum * 1e-16) break;
    }
    return sum;
}

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

int16_t sle16(const uint8_t* p) {
    return static_cast<int16_t>(le16(p));
}

// Branchless polynomial sin/cos on [-2*pi/3, +2*pi/3] (<3e-4 error, zero libm calls on softfp ARM).
inline void fast_sincosf(float theta, float& s, float& c) {
    const float t2 = theta * theta;
    s = theta * (1.0f + t2 * (-0.16666667f + t2 * (0.00833333f - 0.00019841f * t2)));
    c = 1.0f + t2 * (-0.5f + t2 * (0.04166667f - 0.00138889f * t2));
}

// Cubic soft-knee peak guard (C^2 at the 0.995 knee, C^1 where it saturates to 1.0 at 1.0025)
// with closed-form 1st and 2nd antiderivatives for centered 2nd-order Antiderivative Antialiasing (ADAA2).
// Preserves 100% bit-exact linearity inside [-0.995, +0.995] with zero transcendental calls.
constexpr double kGuardKnee = 0.995;
constexpr double kGuardSpan = 0.0075;  // 1.5 * (1.0 - kGuardKnee)
constexpr double kGuardSat = kGuardKnee + kGuardSpan;
constexpr double kGuardInv3Span2 = 1.0 / (3.0 * kGuardSpan * kGuardSpan);
constexpr double kGuardInv12Span2 = 1.0 / (12.0 * kGuardSpan * kGuardSpan);
constexpr double kGuardInv60Span2 = 1.0 / (60.0 * kGuardSpan * kGuardSpan);
constexpr double kGuardF1Sat = 0.5 * kGuardSat * kGuardSat - (kGuardSpan * kGuardSpan) / 12.0;
constexpr double kGuardF2Sat =
    (kGuardSat * kGuardSat * kGuardSat) / 6.0 - (kGuardSpan * kGuardSpan * kGuardSpan) / 60.0;

double guard_peak(double v) {
    const double av = std::abs(v);
    if (av <= kGuardKnee) return v;
    double shaped = 1.0;
    if (av < kGuardSat) {
        const double u = av - kGuardKnee;
        shaped = av - (u * u * u) * kGuardInv3Span2;
    }
    return v < 0.0 ? -shaped : shaped;
}

double guard_peak_f1(double v) {
    const double av = std::abs(v);
    if (av <= kGuardKnee) return 0.5 * av * av;
    if (av < kGuardSat) {
        const double u = av - kGuardKnee;
        const double u2 = u * u;
        return 0.5 * av * av - (u2 * u2) * kGuardInv12Span2;
    }
    return kGuardF1Sat + (av - kGuardSat);
}

double guard_peak_f2(double v) {
    const double av = std::abs(v);
    double mag;
    if (av <= kGuardKnee) {
        mag = (av * av * av) * (1.0 / 6.0);
    } else if (av < kGuardSat) {
        const double u = av - kGuardKnee;
        const double u2 = u * u;
        mag = (av * av * av) * (1.0 / 6.0) - (u2 * u2 * u) * kGuardInv60Span2;
    } else {
        const double d = av - kGuardSat;
        mag = kGuardF2Sat + kGuardF1Sat * d + 0.5 * d * d;
    }
    return v < 0.0 ? -mag : mag;
}

inline double guard_peak_adaa2(double xm1, double x0, double xp1) {
    if (std::max({std::abs(xm1), std::abs(x0), std::abs(xp1)}) <= kGuardKnee) return x0;
    auto div1 = [](double a, double b) -> double {
        const double d = a - b;
        return (std::abs(d) < 1e-5) ? guard_peak_f1(0.5 * (a + b)) : ((guard_peak_f2(a) - guard_peak_f2(b)) / d);
    };
    const double span = xp1 - xm1;
    if (std::abs(span) < 1e-5) return guard_peak(0.25 * (xm1 + 2.0 * x0 + xp1));
    return std::clamp(2.0 * (div1(xp1, x0) - div1(x0, xm1)) / span, -1.0, 1.0);
}

// Normative ITU-R BS.1770-5 Annex 2 Table 3 4x oversampling polyphase FIR filter (48 taps = 4 phases x 12 taps)
// with 3-point sub-sample parabolic peak refinement.
constexpr int kTpTaps = 12;
constexpr int kTpHist = kTpTaps - 1;
constexpr int kTpLookahead = 6;
constexpr float kBs1770MaxL1 = 2.02282715f;           // exact L1 norm of Phase 1/2 (16571 / 8192)
constexpr float kBs1770Core4L1 = 1.61169434f;         // exact L1 norm of Phase 1/2 central taps j=4..7
constexpr float kBs1770Outer8L1 = 0.41113281f;        // exact L1 norm of Phase 1/2 outer taps j=0..3,8..11
constexpr float kTpParabolicBound = 1.085f;           // > 1/cos(pi/8) worst-case sub-sample Nyquist factor
constexpr float kBs1770GatedMaxL1 = kBs1770MaxL1 * kTpParabolicBound;
constexpr float kTpCeiling = 0.94406088f;            // -0.50 dBTP true-peak ceiling
constexpr double kMinTpTrim = 0.50118723;            // -6.00 dB maximum auto-trim floor
constexpr int kTpHoldChunks = 500;                   // 10.0 s hold at 20 ms/chunk (zero pumping)
constexpr double kTpReleasePerChunk = 1.0002302850208247;  // +0.002 dB/chunk (+0.10 dB/s)

alignas(64) constexpr float kBs1770Fwd[kTpTaps][4] = {
    {-0.00830078125f, -0.0189208984375f, -0.0291748046875f, 0.001708984375f},
    {0.014892578125f, 0.0330810546875f, 0.029296875f, 0.010986328125f},
    {-0.026611328125f, -0.0582275390625f, -0.0517578125f, -0.0196533203125f},
    {0.047607421875f, 0.1015625f, 0.089111328125f, 0.033203125f},
    {-0.102294921875f, -0.2003173828125f, -0.16650390625f, -0.0594482421875f},
    {0.97216796875f, 0.77978515625f, 0.465087890625f, 0.1373291015625f},
    {0.1373291015625f, 0.465087890625f, 0.77978515625f, 0.97216796875f},
    {-0.0594482421875f, -0.16650390625f, -0.2003173828125f, -0.102294921875f},
    {0.033203125f, 0.089111328125f, 0.1015625f, 0.047607421875f},
    {-0.0196533203125f, -0.0517578125f, -0.0582275390625f, -0.026611328125f},
    {0.010986328125f, 0.029296875f, 0.0330810546875f, 0.014892578125f},
    {0.001708984375f, -0.0291748046875f, -0.0189208984375f, -0.00830078125f},
};

// 48 kHz-calibrated 3-tap psychoacoustic error-feedback FIR (Wannamaker JAES 1992 + ISO 226:2023):
// centers the quantization-noise notch at 3.86 kHz (48 kHz ear-canal resonance, ~21 dB suppression in 3.5-4.5 kHz).
constexpr double kWanH1 = 1.7291;
constexpr double kWanH2 = -1.0487;
constexpr double kWanH3 = 0.1188;

// Stereo polyphase Kaiser-windowed sinc resampler targeting 48 kHz.
// Kernel is designed in double precision (~125 dB stopband) and convolved in float32 (NEON-accelerated
// on ARMv8, ~136 dB MAC floor vs 144 dB float32 decoder output). Bypasses completely at 48 kHz.
class SincResampler {
public:
    void configure(int src_rate) {
        if (src_rate <= 0) src_rate = kTargetRate;
        if (src_rate == src_rate_) return;
        src_rate_ = src_rate;
        bypass_ = (src_rate_ == kTargetRate);
        if (bypass_) {
            coeffs_.clear();
            in_l_.clear();
            in_r_.clear();
            return;
        }
        const int g = std::gcd(src_rate_, kTargetRate);
        const int ratio_up = kTargetRate / g;
        const int ratio_down = src_rate_ / g;
        rational_ = (ratio_up <= 512);
        up_ = rational_ ? static_cast<size_t>(ratio_up) : 512u;
        down_ = rational_ ? static_cast<size_t>(ratio_down) : 0u;
        step_double_ = static_cast<double>(src_rate_) / static_cast<double>(kTargetRate);

        build_kernel();
        reset();
    }

    void reset() {
        phase_num_ = 0;
        phase_pos_ = 0.0;
        if (bypass_) {
            in_l_.clear();
            in_r_.clear();
            return;
        }
        in_l_.assign(static_cast<size_t>(kHalfTaps - 1), 0.0f);
        in_r_.assign(static_cast<size_t>(kHalfTaps - 1), 0.0f);
    }

    int source_rate() const { return src_rate_; }
    bool configured() const { return src_rate_ > 0; }
    bool active() const { return !bypass_; }

    void process(const float* stereo_in, size_t in_frames, bool emit, std::vector<float>& out) {
        if (in_frames == 0) return;
        if (bypass_) {
            if (emit) out.insert(out.end(), stereo_in, stereo_in + in_frames * kTargetChannels);
            return;
        }
        const size_t base = in_l_.size();
        in_l_.resize(base + in_frames);
        in_r_.resize(base + in_frames);
        float* __restrict dl = in_l_.data() + base;
        float* __restrict dr = in_r_.data() + base;
        size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        for (; i + 4 <= in_frames; i += 4) {
            const float32x4x2_t lr = vld2q_f32(stereo_in + 2 * i);
            vst1q_f32(dl + i, lr.val[0]);
            vst1q_f32(dr + i, lr.val[1]);
        }
#endif
        for (; i < in_frames; ++i) {
            dl[i] = stereo_in[2 * i];
            dr[i] = stereo_in[2 * i + 1];
        }
        run_available(emit, out);
    }

    void flush(std::vector<float>& out) {
        if (bypass_ || in_l_.empty()) return;
        in_l_.insert(in_l_.end(), static_cast<size_t>(kHalfTaps), 0.0f);
        in_r_.insert(in_r_.end(), static_cast<size_t>(kHalfTaps), 0.0f);
        run_available(true, out);
    }

private:
    void build_kernel() {
        const double cutoff = std::min(kSincCutoff, kSincCutoff * static_cast<double>(kTargetRate) / src_rate_);
        const double i0_beta = bessel_i0(kKaiserBeta);
        const size_t num_rows = rational_ ? up_ : (up_ + 1);
        coeffs_.assign(num_rows * kTaps, 0.0f);
        std::array<double, kTaps> tmp{};

        for (size_t p = 0; p < num_rows; ++p) {
            const double frac = static_cast<double>(p) / static_cast<double>(up_);
            float* row = &coeffs_[p * kTaps];
            double norm = 0.0;
            tmp.fill(0.0);
            for (int k = 0; k < kTaps; ++k) {
                const int n = k - (kHalfTaps - 1);
                const double d = frac - static_cast<double>(n);
                const double win_x = d / static_cast<double>(kHalfTaps);
                if (std::abs(win_x) >= 1.0) continue;
                const double w = bessel_i0(kKaiserBeta * std::sqrt(1.0 - win_x * win_x)) / i0_beta;
                const double sinc = (std::abs(d) < 1e-12)
                                        ? (2.0 * cutoff)
                                        : (std::sin(2.0 * kPi * cutoff * d) / (kPi * d));
                const double h = sinc * w;
                tmp[k] = h;
                norm += h;
            }
            if (norm > 0.0) {
                const double inv = 1.0 / norm;
                for (int k = 0; k < kTaps; ++k) row[k] = static_cast<float>(tmp[k] * inv);
            }
        }
    }

    void run_available(bool emit, std::vector<float>& out) {
        const size_t total_frames = in_l_.size();
        if (total_frames < static_cast<size_t>(kTaps)) return;
        const size_t base_out = out.size();
        size_t written = base_out;
        if (emit) {
            const size_t avail = total_frames - static_cast<size_t>(kTaps) + 1;
            const size_t est_out =
                rational_ ? ((avail * up_ + std::max<size_t>(1, down_) - 1) / std::max<size_t>(1, down_) + 2)
                          : (static_cast<size_t>(static_cast<double>(avail) / std::max(step_double_, 1e-6)) + 4);
            out.resize(base_out + est_out * kTargetChannels);
        }
        size_t consumed = 0;
        while (consumed + static_cast<size_t>(kTaps) <= total_frames) {
            if (emit) {
                const float* __restrict xl = in_l_.data() + consumed;
                const float* __restrict xr = in_r_.data() + consumed;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                // 2-sample fused rational NEON path: when consecutive output samples share input samples
                // (adv1 == 0 or 1, true for 100% of 44.1->48 kHz), shift xl/xr in registers via vextq_f32
                // to cut A72 Load-pipe traffic by ~32.5% (162 vs 240 loads per 2 output frames, 12 q-regs).
                if (rational_) {
                    const size_t next_p = phase_num_ + down_;
                    const size_t adv1 = next_p / up_;
                    if (adv1 <= 1 && consumed + adv1 + static_cast<size_t>(kTaps) <= total_frames) {
                        const size_t phase_b = next_p % up_;
                        const size_t next_p2 = phase_b + down_;
                        const float* __restrict ha = &coeffs_[phase_num_ * kTaps];
                        const float* __restrict hb = &coeffs_[phase_b * kTaps];
#if defined(__GNUC__) || defined(__clang__)
                        // Polyphase jumps (-13 rows = -8320 B for 44.1->48 kHz) exceed A72's L1D stride prefetcher;
                        // stream the next pair's first 4 cache lines from L2 into L1D while this pass runs.
                        const float* hc = &coeffs_[(next_p2 % up_) * kTaps];
                        __builtin_prefetch(hc, 0, 1);
                        __builtin_prefetch(hc + 16, 0, 1);
                        __builtin_prefetch(hc + 32, 0, 1);
                        __builtin_prefetch(hc + 48, 0, 1);
#endif
                        float32x4_t al = vdupq_n_f32(0.0f);
                        float32x4_t ar = vdupq_n_f32(0.0f);
                        float32x4_t bl = vdupq_n_f32(0.0f);
                        float32x4_t br = vdupq_n_f32(0.0f);
                        if (adv1 == 0) {
                            for (int k = 0; k < kTaps; k += 4) {
                                const float32x4_t xl0 = vld1q_f32(xl + k);
                                const float32x4_t xr0 = vld1q_f32(xr + k);
                                const float32x4_t ta = vld1q_f32(ha + k);
                                const float32x4_t tb = vld1q_f32(hb + k);
                                al = neon_fma(al, ta, xl0);
                                ar = neon_fma(ar, ta, xr0);
                                bl = neon_fma(bl, tb, xl0);
                                br = neon_fma(br, tb, xr0);
                            }
                        } else {
                            float32x4_t xl_cur = vld1q_f32(xl);
                            float32x4_t xr_cur = vld1q_f32(xr);
                            for (int k = 0; k < kTaps - 4; k += 4) {
                                const float32x4_t xl_nxt = vld1q_f32(xl + k + 4);
                                const float32x4_t xr_nxt = vld1q_f32(xr + k + 4);
                                const float32x4_t ta = vld1q_f32(ha + k);
                                const float32x4_t tb = vld1q_f32(hb + k);
                                al = neon_fma(al, ta, xl_cur);
                                ar = neon_fma(ar, ta, xr_cur);
                                bl = neon_fma(bl, tb, vextq_f32(xl_cur, xl_nxt, 1));
                                br = neon_fma(br, tb, vextq_f32(xr_cur, xr_nxt, 1));
                                xl_cur = xl_nxt;
                                xr_cur = xr_nxt;
                            }
                            const float32x4_t ta = vld1q_f32(ha + (kTaps - 4));
                            const float32x4_t tb = vld1q_f32(hb + (kTaps - 4));
                            al = neon_fma(al, ta, xl_cur);
                            ar = neon_fma(ar, ta, xr_cur);
                            bl = neon_fma(bl, tb, vld1q_f32(xl + (kTaps - 3)));
                            br = neon_fma(br, tb, vld1q_f32(xr + (kTaps - 3)));
                        }
                        if (written + 4 > out.size()) out.resize(out.size() + 64);
                        out[written++] = neon_hsum(al);
                        out[written++] = neon_hsum(ar);
                        out[written++] = neon_hsum(bl);
                        out[written++] = neon_hsum(br);
                        consumed += adv1 + next_p2 / up_;
                        phase_num_ = next_p2 % up_;
                        continue;
                    }
                }
#endif
                float out_l = 0.0f;
                float out_r = 0.0f;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                // Planar 2x4-wide NEON FMA (8 stereo taps/iter) uses 1-uop vld1q_f32 loads on A72's Load pipe.
                float32x4_t acc_l0 = vdupq_n_f32(0.0f);
                float32x4_t acc_r0 = vdupq_n_f32(0.0f);
                float32x4_t acc_l1 = vdupq_n_f32(0.0f);
                float32x4_t acc_r1 = vdupq_n_f32(0.0f);
                if (rational_) {
                    const float* __restrict h = &coeffs_[phase_num_ * kTaps];
                    for (int k = 0; k < kTaps; k += 8) {
                        const float32x4_t t0 = vld1q_f32(h + k);
                        const float32x4_t t1 = vld1q_f32(h + k + 4);
                        acc_l0 = neon_fma(acc_l0, t0, vld1q_f32(xl + k));
                        acc_r0 = neon_fma(acc_r0, t0, vld1q_f32(xr + k));
                        acc_l1 = neon_fma(acc_l1, t1, vld1q_f32(xl + k + 4));
                        acc_r1 = neon_fma(acc_r1, t1, vld1q_f32(xr + k + 4));
                    }
                } else {
                    const double scaled = phase_pos_ * static_cast<double>(up_);
                    const size_t p0 = std::min<size_t>(static_cast<size_t>(scaled), up_ - 1);
                    const float32x4_t alpha_v = vdupq_n_f32(static_cast<float>(scaled - static_cast<double>(p0)));
                    const float* __restrict h0 = &coeffs_[p0 * kTaps];
                    const float* __restrict h1 = &coeffs_[(p0 + 1) * kTaps];
                    for (int k = 0; k < kTaps; k += 8) {
                        const float32x4_t a0 = vld1q_f32(h0 + k);
                        const float32x4_t a1 = vld1q_f32(h0 + k + 4);
                        const float32x4_t t0 = neon_fma(a0, alpha_v, vsubq_f32(vld1q_f32(h1 + k), a0));
                        const float32x4_t t1 = neon_fma(a1, alpha_v, vsubq_f32(vld1q_f32(h1 + k + 4), a1));
                        acc_l0 = neon_fma(acc_l0, t0, vld1q_f32(xl + k));
                        acc_r0 = neon_fma(acc_r0, t0, vld1q_f32(xr + k));
                        acc_l1 = neon_fma(acc_l1, t1, vld1q_f32(xl + k + 4));
                        acc_r1 = neon_fma(acc_r1, t1, vld1q_f32(xr + k + 4));
                    }
                }
                out_l = neon_hsum(vaddq_f32(acc_l0, acc_l1));
                out_r = neon_hsum(vaddq_f32(acc_r0, acc_r1));
#else
                float acc_l0 = 0.0f, acc_l1 = 0.0f;
                float acc_r0 = 0.0f, acc_r1 = 0.0f;
                if (rational_) {
                    const float* __restrict h = &coeffs_[phase_num_ * kTaps];
                    for (int k = 0; k < kTaps; k += 2) {
                        const float t0 = h[k];
                        const float t1 = h[k + 1];
                        acc_l0 += t0 * xl[k];
                        acc_r0 += t0 * xr[k];
                        acc_l1 += t1 * xl[k + 1];
                        acc_r1 += t1 * xr[k + 1];
                    }
                } else {
                    const double scaled = phase_pos_ * static_cast<double>(up_);
                    const size_t p0 = std::min<size_t>(static_cast<size_t>(scaled), up_ - 1);
                    const float alpha = static_cast<float>(scaled - static_cast<double>(p0));
                    const float* __restrict h0 = &coeffs_[p0 * kTaps];
                    const float* __restrict h1 = &coeffs_[(p0 + 1) * kTaps];
                    for (int k = 0; k < kTaps; k += 2) {
                        const float t0 = h0[k] + alpha * (h1[k] - h0[k]);
                        const float t1 = h0[k + 1] + alpha * (h1[k + 1] - h0[k + 1]);
                        acc_l0 += t0 * xl[k];
                        acc_r0 += t0 * xr[k];
                        acc_l1 += t1 * xl[k + 1];
                        acc_r1 += t1 * xr[k + 1];
                    }
                }
                out_l = acc_l0 + acc_l1;
                out_r = acc_r0 + acc_r1;
#endif
                if (written + 2 > out.size()) out.resize(out.size() + 64);
                out[written++] = out_l;
                out[written++] = out_r;
            }

            if (rational_) {
                phase_num_ += down_;
                consumed += phase_num_ / up_;
                phase_num_ %= up_;
            } else {
                phase_pos_ += step_double_;
                const size_t adv = static_cast<size_t>(std::floor(phase_pos_));
                phase_pos_ -= static_cast<double>(adv);
                consumed += adv;
            }
        }
        if (emit) out.resize(written);
        if (consumed > 0) {
            in_l_.erase(in_l_.begin(), in_l_.begin() + static_cast<std::ptrdiff_t>(consumed));
            in_r_.erase(in_r_.begin(), in_r_.begin() + static_cast<std::ptrdiff_t>(consumed));
        }
    }

    int src_rate_ = 0;
    bool bypass_ = true;
    bool rational_ = true;
    size_t up_ = 1;
    size_t down_ = 1;
    size_t phase_num_ = 0;
    double step_double_ = 1.0;
    double phase_pos_ = 0.0;
    std::vector<float> coeffs_;
    std::vector<float> in_l_;
    std::vector<float> in_r_;
};

// Signal-gated, dry-preserving Hybrid Spectral Band Extender at 48 kHz (187.5 Hz/bin, 256-pt 75% WOLA, 4.0 ms latency).
// Only injects subtle high-frequency air when a sharp codec brickwall is measured (16 kHz AAC / baked Opus, or
// 12 kHz SWB Opus). Combines full-spectrum macro-tilt conditioning + encoder transition-droop recovery with
// energy-invariant, stereo-locked harmonic + quadrature diffuse-air synthesis, power-complementary existing-HF
// capping, spectral-flatness tonality damping, HF transient flux weighting, and 6-10 kHz speech sibilance ducking.
// Everything below the codec cutoff stays 100% dry and phase-untouched.
class HfExtender {
public:
    static constexpr int kLog2Fft = 8;
    static constexpr int kFft = 1 << kLog2Fft;  // 256 samples = 5.333 ms window for tight transient response
    static constexpr int kHop = kFft / 4;       // 64 samples = 1.333 ms hop (75% COLA overlap)
    static constexpr int kDelay = kFft - kHop;  // 192 samples = 4.000 ms exact COLA alignment
    static constexpr int kNumSub = 4;
    static constexpr int kR4TwSize = 3 * (4 + 16 + 64);  // 252 contiguous radix-4 Stockham twiddles (m = 4, 16, 64)

    HfExtender() {
        for (int i = 0; i < kFft; ++i) {
            hann_[i] =
                static_cast<float>(0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kFft))));
        }
        // Precompute radix-4 Stockham twiddles for m = 4, 16, 64 at offset (m - 4): [w1(0..m-1), w2(0..m-1), w3(0..m-1)].
        for (int m = 4; m <= kFft / 4; m <<= 2) {
            const int base = m - 4;
            const double step = -2.0 * kPi / static_cast<double>(4 * m);
            for (int k = 0; k < m; ++k) {
                const double a1 = step * static_cast<double>(k);
                const double a2 = 2.0 * a1;
                const double a3 = 3.0 * a1;
                const float c1 = static_cast<float>(std::cos(a1)), s1 = static_cast<float>(std::sin(a1));
                const float c2 = static_cast<float>(std::cos(a2)), s2 = static_cast<float>(std::sin(a2));
                const float c3 = static_cast<float>(std::cos(a3)), s3 = static_cast<float>(std::sin(a3));
                r4_tw_re_[base + k] = c1;
                r4_tw_im_[base + k] = s1;
                r4_tw_im_inv_[base + k] = -s1;
                r4_tw_re_[base + m + k] = c2;
                r4_tw_im_[base + m + k] = s2;
                r4_tw_im_inv_[base + m + k] = -s2;
                r4_tw_re_[base + 2 * m + k] = c3;
                r4_tw_im_[base + 2 * m + k] = s3;
                r4_tw_im_inv_[base + 2 * m + k] = -s3;
            }
        }
        // Stationary per-bin phase dispersion angles in [-2*pi/3, +2*pi/3]: breaks vertical inter-bin
        // comb correlation while remaining 100% constant across consecutive 75%-overlap WOLA hops.
        for (int b = 0; b <= kFft / 2; ++b) {
            uint32_t h = static_cast<uint32_t>(b) * 0x9E3779B9u + 0x7F4A7C15u;
            h = (h ^ (h >> 16)) * 0x85EBCA6Bu;
            h = (h ^ (h >> 13)) * 0xC2B2AE35u;
            h ^= (h >> 16);
            const float u = static_cast<float>(h >> 8) * (1.0f / 8388608.0f) - 1.0f;  // [-1, 1)
            disp_phase_[b] = u * 2.0943951f;
        }
        reset_all();
    }

    void reset_all() {
        p_low_hi_ema_ = 0.0f;
        p_pre16_ema_ = 0.0f;
        p_post16_ema_ = 0.0f;
        sib_slow_ema_ = 0.0f;
        ema_initialized_ = false;
        brickwall_16_ = false;
        blend_ = 0.0f;
        mode12_blend_ = 0.0f;
        idle_probe_count_ = 0;
        logged_state_ = -1;
        reset_buffers();
    }

    void reset_buffers() {
        in_l_.fill(0.0f);
        in_r_.fill(0.0f);
        ola_l_.fill(0.0f);
        ola_r_.fill(0.0f);
        smooth_g16_.fill(0.0f);
        smooth_g12a_.fill(0.0f);
        smooth_g12b_.fill(0.0f);
        smooth_h16_.fill(0.0f);
        smooth_h12a_.fill(0.0f);
        smooth_h12b_.fill(0.0f);
        ring_head_ = 0;
        hop_fill_ = 0;
        hop_idx_ = 0;
        ola_tail_hops_ = 0;
        priming_skip_ = kDelay;
        sib_duck_ = 1.0f;
        tonal_guard_ = 1.0f;
        src_pwr_ema_ = 0.0f;
        trans_boost_ = 1.0f;
    }

    int active_mode() const { return (blend_ > 0.05f) ? (mode12_blend_ > 0.5f ? 2 : 1) : 0; }

    void process(const float* stereo_in, size_t in_frames, bool enabled, bool swb_hint, bool emit,
                 std::vector<float>& out) {
        if (in_frames == 0) return;
        size_t i = 0;
        while (i < in_frames) {
            const int take = static_cast<int>(std::min<size_t>(in_frames - i, static_cast<size_t>(kHop - hop_fill_)));
            // ring_head_ is always a multiple of kHop (64), so [dst_base .. dst_base + take) never wraps past kFft.
            const int dst_base = (ring_head_ + kDelay + hop_fill_) & (kFft - 1);
            float* __restrict dl0 = in_l_.data() + dst_base;
            float* __restrict dl1 = dl0 + kFft;
            float* __restrict dr0 = in_r_.data() + dst_base;
            float* __restrict dr1 = dr0 + kFft;
            const float* __restrict src = stereo_in + 2 * i;
            int k = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            for (; k + 4 <= take; k += 4) {
                const float32x4x2_t lr = vld2q_f32(src + 2 * k);
                vst1q_f32(dl0 + k, lr.val[0]);
                vst1q_f32(dl1 + k, lr.val[0]);
                vst1q_f32(dr0 + k, lr.val[1]);
                vst1q_f32(dr1 + k, lr.val[1]);
            }
#endif
            for (; k < take; ++k) {
                const float l = src[2 * k];
                const float r = src[2 * k + 1];
                dl0[k] = dl1[k] = l;
                dr0[k] = dr1[k] = r;
            }
            i += static_cast<size_t>(take);
            hop_fill_ += take;
            if (hop_fill_ == kHop) {
                step_hop(enabled, swb_hint, emit, out);
                hop_fill_ = 0;
            }
        }
    }

    void flush(bool enabled, bool swb_hint, std::vector<float>& out) {
        const int real_buffered = (kDelay - priming_skip_) + hop_fill_;
        if (real_buffered <= 0) return;
        static const float zeros[kFft * kTargetChannels]{};
        const int pad_zeros = kDelay + (hop_fill_ > 0 ? (kHop - hop_fill_) : 0);
        const size_t base_out = out.size();
        process(zeros, static_cast<size_t>(pad_zeros), enabled, swb_hint, true, out);
        const size_t target_size = base_out + static_cast<size_t>(real_buffered) * kTargetChannels;
        if (out.size() > target_size) out.resize(target_size);
        reset_buffers();
    }

private:
    static constexpr float kLog2ToDb = 3.010299956639812f;   // 10 * log10(2)
    static constexpr float kDbToLog2 = 0.3321928094887362f;  // 1 / (10 * log10(2))

    // 4-stage auto-sort Radix-4 Stockham FFT (N = 256 = 4^4): zero bit-reversal, 25% fewer multiplies on
    // Cortex-A72's single F0 multiplier pipe, and contiguous NEON loads/stores on every pass.
    // Note: inverse mode is unscaled (caller folds 1/N into inv_ola to save a full 512-float pass).
    template <bool Inverse>
    static void stockham_r4_pass(const float* __restrict sr, const float* __restrict si, float* __restrict dr,
                                 float* __restrict di, int m, int s, const float* __restrict tw_r,
                                 const float* __restrict tw_i) {
        const float* __restrict w1r_tab = tw_r;
        const float* __restrict w1i_tab = tw_i;
        const float* __restrict w2r_tab = tw_r + m;
        const float* __restrict w2i_tab = tw_i + m;
        const float* __restrict w3r_tab = tw_r + 2 * m;
        const float* __restrict w3i_tab = tw_i + 2 * m;
        constexpr int kQuarter = kFft / 4;  // 64
        for (int j = 0; j < s; ++j) {
            const int in_b = j * m;
            const int out_b = j * 4 * m;
            const float* __restrict s0r = sr + in_b;
            const float* __restrict s0i = si + in_b;
            const float* __restrict s1r = s0r + kQuarter;
            const float* __restrict s1i = s0i + kQuarter;
            const float* __restrict s2r = s0r + 2 * kQuarter;
            const float* __restrict s2i = s0i + 2 * kQuarter;
            const float* __restrict s3r = s0r + 3 * kQuarter;
            const float* __restrict s3i = s0i + 3 * kQuarter;
            float* __restrict d0r = dr + out_b;
            float* __restrict d0i = di + out_b;
            float* __restrict d1r = d0r + m;
            float* __restrict d1i = d0i + m;
            float* __restrict d2r = d0r + 2 * m;
            float* __restrict d2i = d0i + 2 * m;
            float* __restrict d3r = d0r + 3 * m;
            float* __restrict d3i = d0i + 3 * m;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            for (int k = 0; k < m; k += 4) {
                const float32x4_t x1r = vld1q_f32(s1r + k);
                const float32x4_t x1i = vld1q_f32(s1i + k);
                const float32x4_t w1r = vld1q_f32(w1r_tab + k);
                const float32x4_t w1i = vld1q_f32(w1i_tab + k);
                const float32x4_t t1r = neon_fnma(vmulq_f32(w1r, x1r), w1i, x1i);
                const float32x4_t t1i = neon_fma(vmulq_f32(w1r, x1i), w1i, x1r);

                const float32x4_t x2r = vld1q_f32(s2r + k);
                const float32x4_t x2i = vld1q_f32(s2i + k);
                const float32x4_t w2r = vld1q_f32(w2r_tab + k);
                const float32x4_t w2i = vld1q_f32(w2i_tab + k);
                const float32x4_t t2r = neon_fnma(vmulq_f32(w2r, x2r), w2i, x2i);
                const float32x4_t t2i = neon_fma(vmulq_f32(w2r, x2i), w2i, x2r);

                const float32x4_t x3r = vld1q_f32(s3r + k);
                const float32x4_t x3i = vld1q_f32(s3i + k);
                const float32x4_t w3r = vld1q_f32(w3r_tab + k);
                const float32x4_t w3i = vld1q_f32(w3i_tab + k);
                const float32x4_t t3r = neon_fnma(vmulq_f32(w3r, x3r), w3i, x3i);
                const float32x4_t t3i = neon_fma(vmulq_f32(w3r, x3i), w3i, x3r);

                const float32x4_t x0r = vld1q_f32(s0r + k);
                const float32x4_t x0i = vld1q_f32(s0i + k);

                const float32x4_t a0r = vaddq_f32(x0r, t2r);
                const float32x4_t a0i = vaddq_f32(x0i, t2i);
                const float32x4_t a1r = vsubq_f32(x0r, t2r);
                const float32x4_t a1i = vsubq_f32(x0i, t2i);
                const float32x4_t a2r = vaddq_f32(t1r, t3r);
                const float32x4_t a2i = vaddq_f32(t1i, t3i);
                const float32x4_t a3r = vsubq_f32(t1r, t3r);
                const float32x4_t a3i = vsubq_f32(t1i, t3i);

                vst1q_f32(d0r + k, vaddq_f32(a0r, a2r));
                vst1q_f32(d0i + k, vaddq_f32(a0i, a2i));
                vst1q_f32(d2r + k, vsubq_f32(a0r, a2r));
                vst1q_f32(d2i + k, vsubq_f32(a0i, a2i));
                if constexpr (!Inverse) {
                    vst1q_f32(d1r + k, vaddq_f32(a1r, a3i));
                    vst1q_f32(d1i + k, vsubq_f32(a1i, a3r));
                    vst1q_f32(d3r + k, vsubq_f32(a1r, a3i));
                    vst1q_f32(d3i + k, vaddq_f32(a1i, a3r));
                } else {
                    vst1q_f32(d1r + k, vsubq_f32(a1r, a3i));
                    vst1q_f32(d1i + k, vaddq_f32(a1i, a3r));
                    vst1q_f32(d3r + k, vaddq_f32(a1r, a3i));
                    vst1q_f32(d3i + k, vsubq_f32(a1i, a3r));
                }
            }
#else
            for (int k = 0; k < m; ++k) {
                const float x0r = s0r[k], x0i = s0i[k];
                const float x1r = s1r[k], x1i = s1i[k];
                const float x2r = s2r[k], x2i = s2i[k];
                const float x3r = s3r[k], x3i = s3i[k];

                const float t1r = w1r_tab[k] * x1r - w1i_tab[k] * x1i;
                const float t1i = w1r_tab[k] * x1i + w1i_tab[k] * x1r;
                const float t2r = w2r_tab[k] * x2r - w2i_tab[k] * x2i;
                const float t2i = w2r_tab[k] * x2i + w2i_tab[k] * x2r;
                const float t3r = w3r_tab[k] * x3r - w3i_tab[k] * x3i;
                const float t3i = w3r_tab[k] * x3i + w3i_tab[k] * x3r;

                const float a0r = x0r + t2r, a0i = x0i + t2i;
                const float a1r = x0r - t2r, a1i = x0i - t2i;
                const float a2r = t1r + t3r, a2i = t1i + t3i;
                const float a3r = t1r - t3r, a3i = t1i - t3i;

                d0r[k] = a0r + a2r;
                d0i[k] = a0i + a2i;
                d2r[k] = a0r - a2r;
                d2i[k] = a0i - a2i;
                if constexpr (!Inverse) {
                    d1r[k] = a1r + a3i;
                    d1i[k] = a1i - a3r;
                    d3r[k] = a1r - a3i;
                    d3i[k] = a1i + a3r;
                } else {
                    d1r[k] = a1r - a3i;
                    d1i[k] = a1i + a3r;
                    d3r[k] = a1r + a3i;
                    d3i[k] = a1i - a3r;
                }
            }
#endif
        }
    }

    template <bool Inverse>
    void fft_stockham() {
        constexpr int kQuarter = kFft / 4;  // 64
        const float* __restrict sr = fft_re_.data();
        const float* __restrict si = fft_im_.data();
        float* __restrict tr = fft_tmp_re_.data();
        float* __restrict ti = fft_tmp_im_.data();

        // Pass 0 (m = 1, s = 64): multiply-free radix-4 from fft -> tmp.
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        for (int j = 0; j < kQuarter; j += 4) {
            const float32x4_t x0r = vld1q_f32(sr + j);
            const float32x4_t x0i = vld1q_f32(si + j);
            const float32x4_t x1r = vld1q_f32(sr + kQuarter + j);
            const float32x4_t x1i = vld1q_f32(si + kQuarter + j);
            const float32x4_t x2r = vld1q_f32(sr + 2 * kQuarter + j);
            const float32x4_t x2i = vld1q_f32(si + 2 * kQuarter + j);
            const float32x4_t x3r = vld1q_f32(sr + 3 * kQuarter + j);
            const float32x4_t x3i = vld1q_f32(si + 3 * kQuarter + j);

            const float32x4_t a0r = vaddq_f32(x0r, x2r);
            const float32x4_t a0i = vaddq_f32(x0i, x2i);
            const float32x4_t a1r = vsubq_f32(x0r, x2r);
            const float32x4_t a1i = vsubq_f32(x0i, x2i);
            const float32x4_t a2r = vaddq_f32(x1r, x3r);
            const float32x4_t a2i = vaddq_f32(x1i, x3i);
            const float32x4_t a3r = vsubq_f32(x1r, x3r);
            const float32x4_t a3i = vsubq_f32(x1i, x3i);

            float32x4x4_t or4, oi4;
            or4.val[0] = vaddq_f32(a0r, a2r);
            oi4.val[0] = vaddq_f32(a0i, a2i);
            or4.val[2] = vsubq_f32(a0r, a2r);
            oi4.val[2] = vsubq_f32(a0i, a2i);
            if constexpr (!Inverse) {
                or4.val[1] = vaddq_f32(a1r, a3i);
                oi4.val[1] = vsubq_f32(a1i, a3r);
                or4.val[3] = vsubq_f32(a1r, a3i);
                oi4.val[3] = vaddq_f32(a1i, a3r);
            } else {
                or4.val[1] = vsubq_f32(a1r, a3i);
                oi4.val[1] = vaddq_f32(a1i, a3r);
                or4.val[3] = vaddq_f32(a1r, a3i);
                oi4.val[3] = vsubq_f32(a1i, a3r);
            }
            vst4q_f32(tr + 4 * j, or4);
            vst4q_f32(ti + 4 * j, oi4);
        }
#else
        for (int j = 0; j < kQuarter; ++j) {
            const float x0r = sr[j], x0i = si[j];
            const float x1r = sr[kQuarter + j], x1i = si[kQuarter + j];
            const float x2r = sr[2 * kQuarter + j], x2i = si[2 * kQuarter + j];
            const float x3r = sr[3 * kQuarter + j], x3i = si[3 * kQuarter + j];
            const float a0r = x0r + x2r, a0i = x0i + x2i;
            const float a1r = x0r - x2r, a1i = x0i - x2i;
            const float a2r = x1r + x3r, a2i = x1i + x3i;
            const float a3r = x1r - x3r, a3i = x1i - x3i;
            tr[4 * j] = a0r + a2r;
            ti[4 * j] = a0i + a2i;
            tr[4 * j + 2] = a0r - a2r;
            ti[4 * j + 2] = a0i - a2i;
            if constexpr (!Inverse) {
                tr[4 * j + 1] = a1r + a3i;
                ti[4 * j + 1] = a1i - a3r;
                tr[4 * j + 3] = a1r - a3i;
                ti[4 * j + 3] = a1i + a3r;
            } else {
                tr[4 * j + 1] = a1r - a3i;
                ti[4 * j + 1] = a1i + a3r;
                tr[4 * j + 3] = a1r + a3i;
                ti[4 * j + 3] = a1i - a3r;
            }
        }
#endif
        const float* const tw_r = r4_tw_re_.data();
        const float* const tw_i = Inverse ? r4_tw_im_inv_.data() : r4_tw_im_.data();
        // Passes 1..3 (m = 4, 16, 64): tmp -> fft -> tmp -> fft (lands back in fft_re_/fft_im_).
        stockham_r4_pass<Inverse>(tr, ti, fft_re_.data(), fft_im_.data(), 4, 16, tw_r, tw_i);
        stockham_r4_pass<Inverse>(fft_re_.data(), fft_im_.data(), tr, ti, 16, 4, tw_r + 12, tw_i + 12);
        stockham_r4_pass<Inverse>(tr, ti, fft_re_.data(), fft_im_.data(), 64, 1, tw_r + 60, tw_i + 60);
    }

    void fft_inplace(bool inverse) {
        if (inverse) fft_stockham<true>();
        else fft_stockham<false>();
    }

    static float band_avg(const std::array<float, kFft / 2 + 1>& pwr, int lo, int hi) {
        float s = 0.0f;
        for (int k = lo; k <= hi; ++k) s += pwr[k];
        return s / static_cast<float>(hi - lo + 1);
    }

    // Harmonic-plus-Noise spectral band synthesis (EURASIP 2023 / IEEE TASLP):
    // - Harmonic branch (low SFM): memoryless phase-locked octave transposition (b = 2*sh, 2*sh + 1)
    //   preserving exact 2*omega hop-to-hop WOLA phase advance, (-1)^b center-window polarity, L/R ratio, and ITD.
    // - Diffuse branch (high SFM): subband translation rotated by a time-invariant per-bin all-pass phase
    //   disp_phase_[b] so 75%-overlap Hann^2 windows sum with 100% horizontal coherence and zero 750 Hz flutter.
    void synthesize_band_stereo(int src_lo, int sub_w, int shift, int step_offset, int fade_in, int fade_out,
                                float gain_mult, float body_db, float pres_db, float sfm, float diffuse_beta,
                                std::array<float, kNumSub>& smooth_gains,
                                std::array<float, kNumSub>& smooth_harm_gains) {
        // Precomputed 0.5 * (1 - cos(pi * k / (fade + 1))) ramps for fade=3 and fade=5 (zero runtime trig).
        static constexpr float kFade3[3] = {0.14644661f, 0.5f, 0.85355339f};
        static constexpr float kFade5[5] = {0.06698730f, 0.25f, 0.5f, 0.75f, 0.93301270f};

        std::array<float, kNumSub> src_pwr{};
        std::array<float, kNumSub> src_db{};
        float max_src_pwr = 0.0f;
        for (int m = 0; m < kNumSub; ++m) {
            const int s_lo = src_lo + m * sub_w;
            const float p = band_avg(pwr_, s_lo, s_lo + sub_w - 1);
            src_pwr[m] = p;
            max_src_pwr = std::max(max_src_pwr, p);
            src_db[m] = kLog2ToDb * fast_log2f(std::max(p, 1e-24f));
        }
        if (max_src_pwr < 1e-20f) {
            for (int m = 0; m < kNumSub; ++m) {
                smooth_gains[m] *= 0.75f;
                smooth_harm_gains[m] *= 0.75f;
            }
            return;
        }

        // Orthogonal Harmonic-plus-Noise weights from spectral flatness: w_harm^2 + w_diff^2 == 1.0 exact.
        const float w_diff = std::sqrt(std::clamp((sfm - 0.03f) / 0.32f, 0.0f, 1.0f));
        const float w_harm = std::sqrt(std::max(0.0f, 1.0f - w_diff * w_diff));

        const int dst_lo = src_lo + shift;
        const int dst_hi = std::min(dst_lo + kNumSub * sub_w - 1, kFft / 2 - 1);

        if (w_harm > 1e-4f) {
            int b = dst_lo;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            // Process 4 (even, odd) pairs = 8 consecutive harmonic bins per iteration with zero vsqrt/vdiv.
            // harm_* has size kFft/2 + 1 (129) and is only read in [dst_lo, dst_hi], so rounding the start
            // down to an even index keeps all loads/stores in-bounds with zero scalar prologue.
            if (b >= 2 && (b & ~1) + 7 <= kFft / 2) {
                b &= ~1;
                const float32x4_t half_v = vdupq_n_f32(0.5f);
                const float32x4_t eps_v = vdupq_n_f32(1e-24f);
                for (; b <= dst_hi && b + 7 <= kFft / 2; b += 8) {
                    const int sh = b >> 1;
                    // Left channel: 4 even bins + 4 odd bins interleaved via vst2q_f32
                    const float32x4_t alr = vld1q_f32(spec_l_re_.data() + sh);
                    const float32x4_t ali = vld1q_f32(spec_l_im_.data() + sh);
                    const float32x4_t blr = vld1q_f32(spec_l_re_.data() + sh + 1);
                    const float32x4_t bli = vld1q_f32(spec_l_im_.data() + sh + 1);
                    const float32x4_t pal = neon_fma(vmulq_f32(alr, alr), ali, ali);
                    const float32x4_t pbl = neon_fma(vmulq_f32(blr, blr), bli, bli);
                    const float32x4_t inv_ml = neon_rsqrt(vaddq_f32(pal, eps_v));
                    const float32x4_t inv_dl = neon_rsqrt(neon_fma(eps_v, half_v, vaddq_f32(pal, pbl)));
                    const float32x4_t l_prod = vmulq_f32(alr, ali);
                    float32x4x2_t hl_re, hl_im;
                    hl_re.val[0] = vmulq_f32(neon_fnma(vmulq_f32(alr, alr), ali, ali), inv_ml);
                    hl_im.val[0] = vmulq_f32(vaddq_f32(l_prod, l_prod), inv_ml);
                    hl_re.val[1] = vmulq_f32(neon_fnma(vmulq_f32(alr, blr), ali, bli), inv_dl);
                    hl_im.val[1] = vmulq_f32(neon_fma(vmulq_f32(alr, bli), ali, blr), inv_dl);
                    vst2q_f32(harm_l_re_.data() + b, hl_re);
                    vst2q_f32(harm_l_im_.data() + b, hl_im);

                    // Right channel: 4 even bins + 4 odd bins interleaved via vst2q_f32
                    const float32x4_t arr = vld1q_f32(spec_r_re_.data() + sh);
                    const float32x4_t ari = vld1q_f32(spec_r_im_.data() + sh);
                    const float32x4_t brr = vld1q_f32(spec_r_re_.data() + sh + 1);
                    const float32x4_t bri = vld1q_f32(spec_r_im_.data() + sh + 1);
                    const float32x4_t par = neon_fma(vmulq_f32(arr, arr), ari, ari);
                    const float32x4_t pbr = neon_fma(vmulq_f32(brr, brr), bri, bri);
                    const float32x4_t inv_mr = neon_rsqrt(vaddq_f32(par, eps_v));
                    const float32x4_t inv_dr = neon_rsqrt(neon_fma(eps_v, half_v, vaddq_f32(par, pbr)));
                    const float32x4_t r_prod = vmulq_f32(arr, ari);
                    float32x4x2_t hr_re, hr_im;
                    hr_re.val[0] = vmulq_f32(neon_fnma(vmulq_f32(arr, arr), ari, ari), inv_mr);
                    hr_im.val[0] = vmulq_f32(vaddq_f32(r_prod, r_prod), inv_mr);
                    hr_re.val[1] = vmulq_f32(neon_fnma(vmulq_f32(arr, brr), ari, bri), inv_dr);
                    hr_im.val[1] = vmulq_f32(neon_fma(vmulq_f32(arr, bri), ari, brr), inv_dr);
                    vst2q_f32(harm_r_re_.data() + b, hr_re);
                    vst2q_f32(harm_r_im_.data() + b, hr_im);
                }
            }
#endif
            for (; b <= dst_hi; ++b) {
                const int sh = b >> 1;
                if ((b & 1) == 0) {
                    const float lr = spec_l_re_[sh], li = spec_l_im_[sh];
                    const float rr = spec_r_re_[sh], ri = spec_r_im_[sh];
                    const float ml = std::sqrt(lr * lr + li * li) + 1e-12f;
                    const float mr = std::sqrt(rr * rr + ri * ri) + 1e-12f;
                    harm_l_re_[b] = (lr * lr - li * li) / ml;
                    harm_l_im_[b] = (2.0f * lr * li) / ml;
                    harm_r_re_[b] = (rr * rr - ri * ri) / mr;
                    harm_r_im_[b] = (2.0f * rr * ri) / mr;
                } else {
                    const float alr = spec_l_re_[sh], ali = spec_l_im_[sh];
                    const float blr = spec_l_re_[sh + 1], bli = spec_l_im_[sh + 1];
                    const float arr = spec_r_re_[sh], ari = spec_r_im_[sh];
                    const float brr = spec_r_re_[sh + 1], bri = spec_r_im_[sh + 1];
                    const float dl = std::sqrt(0.5f * (alr * alr + ali * ali + blr * blr + bli * bli)) + 1e-12f;
                    const float dr = std::sqrt(0.5f * (arr * arr + ari * ari + brr * brr + bri * bri)) + 1e-12f;
                    harm_l_re_[b] = (alr * blr - ali * bli) / dl;
                    harm_l_im_[b] = (alr * bli + ali * blr) / dl;
                    harm_r_re_[b] = (arr * brr - ari * bri) / dr;
                    harm_r_im_[b] = (arr * bri + ari * brr) / dr;
                }
            }
        }

        // Full-spectrum macro-tilt conditioning + encoder low-pass transition droop compensation.
        const float mid_src_db = 0.5f * (src_db[1] + src_db[2]);
        const float slope_lo = std::clamp(0.5f * (src_db[2] - src_db[0]), -12.0f, -0.8f);
        const float expected_db3 = src_db[2] + slope_lo;
        float droop_rec = 0.0f;
        if (src_db[3] < expected_db3 - 1.5f && (pres_db - mid_src_db) < 14.0f) {
            droop_rec = std::clamp(0.65f * (expected_db3 - src_db[3]), 0.0f, 4.0f);
        }
        const float anchor_db = src_db[3] + droop_rec;
        const float slope_hi = std::clamp(0.5f * (anchor_db - src_db[1]), -12.0f, -0.8f);
        const float curv = std::clamp(slope_hi - slope_lo, -2.5f, 0.0f);
        const float step_db = std::clamp(slope_hi + 0.35f * curv, -12.0f, -1.0f);

        // Dark-mix macro guard: tuck further down if 8-15 kHz is already far below the 0.4-3 kHz midrange body.
        const float body_drop = body_db - mid_src_db;
        const float macro_tuck_db =
            (body_drop > 18.0f) ? std::clamp(-0.35f * (body_drop - 18.0f), -6.0f, 0.0f)
                                : ((body_drop < 10.0f && diffuse_beta > 0.25f) ? 1.2f : 0.0f);
        const float tuck_db = -9.0f + macro_tuck_db;

        for (int m = 0; m < kNumSub; ++m) {
            const int d_lo = dst_lo + m * sub_w;
            const int d_hi = std::min(d_lo + sub_w - 1, dst_hi);
            const float target_db = anchor_db + static_cast<float>(step_offset + m + 1) * step_db + tuck_db;
            const float target_pwr = std::exp2f(target_db * kDbToLog2);
            // Power-complementary cap: only synthesize the missing HF deficit above any surviving real HF energy.
            const float exist_pwr = (d_lo <= d_hi) ? band_avg(pwr_, d_lo, d_hi) : 0.0f;
            const float deficit_pwr = std::max(0.0f, target_pwr - exist_pwr);

            const float raw_gd =
                (src_pwr[m] > 1e-22f && deficit_pwr > 0.0f)
                    ? (w_diff * std::min(std::sqrt(deficit_pwr / src_pwr[m]), 1.25f))
                    : 0.0f;
            float raw_gh = 0.0f;
            if (w_harm > 1e-4f && deficit_pwr > 0.0f && d_lo <= d_hi) {
                float hp_sum = 0.0f;
                for (int b = d_lo; b <= d_hi; ++b) {
                    hp_sum += harm_l_re_[b] * harm_l_re_[b] + harm_l_im_[b] * harm_l_im_[b] +
                              harm_r_re_[b] * harm_r_re_[b] + harm_r_im_[b] * harm_r_im_[b];
                }
                const float hp_avg = hp_sum / static_cast<float>(d_hi - d_lo + 1);
                if (hp_avg > 1e-22f) {
                    raw_gh = w_harm * std::min(std::sqrt(deficit_pwr / hp_avg), 1.25f);
                }
            }

            // Fast 2 ms attack so transients lock immediately; smooth 5 ms release to prevent tail flutter.
            const float alpha_d = (raw_gd > smooth_gains[m]) ? 0.55f : 0.25f;
            smooth_gains[m] += alpha_d * (raw_gd - smooth_gains[m]);
            const float alpha_h = (raw_gh > smooth_harm_gains[m]) ? 0.55f : 0.25f;
            smooth_harm_gains[m] += alpha_h * (raw_gh - smooth_harm_gains[m]);
        }

        const float inv_sub_w = 1.0f / static_cast<float>(sub_w);
        const float first_center = static_cast<float>(dst_lo) + 0.5f * static_cast<float>(sub_w) - 0.5f;
        const float* const f_in_tab = (fade_in == 5) ? kFade5 : kFade3;
        const float* const f_out_tab = (fade_out == 5) ? kFade5 : kFade3;
        const float beta = std::clamp(diffuse_beta, 0.0f, 1.0f);

        for (int b = dst_lo; b <= dst_hi; ++b) {
            const int s = b - shift;
            if (s <= 0 || s >= kFft / 2) continue;

            // Smooth piecewise-linear interpolation across the 4 subband centers (no staircase edges).
            const float pos = (static_cast<float>(b) - first_center) * inv_sub_w;
            float sub_gd, sub_gh;
            if (pos <= 0.0f) {
                sub_gd = smooth_gains[0];
                sub_gh = smooth_harm_gains[0];
            } else if (pos >= static_cast<float>(kNumSub - 1)) {
                sub_gd = smooth_gains[kNumSub - 1];
                sub_gh = smooth_harm_gains[kNumSub - 1];
            } else {
                const int idx = static_cast<int>(pos);
                const float frac = pos - static_cast<float>(idx);
                sub_gd = smooth_gains[idx] + frac * (smooth_gains[idx + 1] - smooth_gains[idx]);
                sub_gh = smooth_harm_gains[idx] + frac * (smooth_harm_gains[idx + 1] - smooth_harm_gains[idx]);
            }

            float edge = 1.0f;
            if (b - dst_lo < fade_in) {
                edge *= f_in_tab[b - dst_lo];
            }
            if (dst_hi - b < fade_out) {
                edge *= f_out_tab[dst_hi - b];
            }

            const float diff_scale = sub_gd * edge * gain_mult;
            const float harm_scale = sub_gh * edge * gain_mult;
            if (diff_scale <= 1e-7f && harm_scale <= 1e-7f) continue;

            float vlr = 0.0f, vli = 0.0f, vrr = 0.0f, vri = 0.0f;
            if (diff_scale > 1e-7f) {
                float wi_u = 0.0f, wr_u = 1.0f;
                fast_sincosf(beta * disp_phase_[b], wi_u, wr_u);
                const float wr = diff_scale * wr_u;
                const float wi = diff_scale * wi_u;
                const float rlr = spec_l_re_[s];
                const float rli = spec_l_im_[s];
                const float rrr = spec_r_re_[s];
                const float rri = spec_r_im_[s];
                vlr += rlr * wr - rli * wi;
                vli += rlr * wi + rli * wr;
                vrr += rrr * wr - rri * wi;
                vri += rrr * wi + rri * wr;
            }
            if (harm_scale > 1e-7f && w_harm > 1e-4f) {
                vlr += harm_scale * harm_l_re_[b];
                vli += harm_scale * harm_l_im_[b];
                vrr += harm_scale * harm_r_re_[b];
                vri += harm_scale * harm_r_im_[b];
            }

            // Pack L and R Hermitian-symmetrically into one complex spectrum: Y[b] = YL[b] + j*YR[b].
            fft_re_[b] += vlr - vri;
            fft_im_[b] += vli + vrr;
            fft_re_[kFft - b] += vlr + vri;
            fft_im_[kFft - b] += -vli + vrr;
        }
    }

    void step_hop(bool enabled, bool swb_hint, bool emit, std::vector<float>& out) {
        if (enabled) {
            // While bypassed on clean Fullband audio: probe every 4th hop (187.5 Hz) during initial settle,
            // then every 16th hop (46.875 Hz) once confirmed clean, scaling EMA steps to preserve time constants.
            const bool idle_bypass =
                (blend_ <= 1e-4f && !swb_hint && !brickwall_16_ && mode12_blend_ <= 1e-4f);
            const bool slow_idle = idle_bypass && (idle_probe_count_ >= 16);
            const bool run_probe = !idle_bypass || (slow_idle ? (hop_idx_ == 0) : ((hop_idx_ & 3) == 0));
            if (run_probe) {
                if (idle_bypass) {
                    if (idle_probe_count_ < 16) ++idle_probe_count_;
                } else {
                    idle_probe_count_ = 0;
                }
                const float* __restrict src_l = in_l_.data() + ring_head_;
                const float* __restrict src_r = in_r_.data() + ring_head_;
                const float* __restrict win = hann_.data();
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                for (int n = 0; n < kFft; n += 4) {
                    const float32x4_t w = vld1q_f32(win + n);
                    vst1q_f32(fft_re_.data() + n, vmulq_f32(vld1q_f32(src_l + n), w));
                    vst1q_f32(fft_im_.data() + n, vmulq_f32(vld1q_f32(src_r + n), w));
                }
#else
                for (int n = 0; n < kFft; ++n) {
                    const float w = win[n];
                    fft_re_[n] = src_l[n] * w;
                    fft_im_[n] = src_r[n] * w;
                }
#endif
                fft_inplace(false);

                // Unpack stereo L/R complex bins [0 .. kFft/2] from single dual-real FFT.
                spec_l_re_[0] = fft_re_[0];
                spec_l_im_[0] = 0.0f;
                spec_r_re_[0] = fft_im_[0];
                spec_r_im_[0] = 0.0f;
                pwr_[0] = spec_l_re_[0] * spec_l_re_[0] + spec_r_re_[0] * spec_r_re_[0];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                {
                    const float32x4_t half_v = vdupq_n_f32(0.5f);
                    const float32x4_t nhalf_v = vdupq_n_f32(-0.5f);
                    for (int k = 1; k <= kFft / 2; k += 4) {
                        const float32x4_t zkr = vld1q_f32(fft_re_.data() + k);
                        const float32x4_t zki = vld1q_f32(fft_im_.data() + k);
                        const float32x4_t zcr = neon_rev4(vld1q_f32(fft_re_.data() + (kFft - k - 3)));
                        const float32x4_t zci_pos = neon_rev4(vld1q_f32(fft_im_.data() + (kFft - k - 3)));
                        const float32x4_t lr = vmulq_f32(half_v, vaddq_f32(zkr, zcr));
                        const float32x4_t li = vmulq_f32(half_v, vsubq_f32(zki, zci_pos));
                        const float32x4_t rr = vmulq_f32(half_v, vaddq_f32(zki, zci_pos));
                        const float32x4_t ri = vmulq_f32(nhalf_v, vsubq_f32(zkr, zcr));
                        vst1q_f32(spec_l_re_.data() + k, lr);
                        vst1q_f32(spec_l_im_.data() + k, li);
                        vst1q_f32(spec_r_re_.data() + k, rr);
                        vst1q_f32(spec_r_im_.data() + k, ri);
                        const float32x4_t p = neon_fma(neon_fma(neon_fma(vmulq_f32(lr, lr), li, li), rr, rr), ri, ri);
                        vst1q_f32(pwr_.data() + k, p);
                    }
                }
#else
                for (int k = 1; k <= kFft / 2; ++k) {
                    const float zkr = fft_re_[k];
                    const float zki = fft_im_[k];
                    const float zcr = fft_re_[kFft - k];
                    const float zci = -fft_im_[kFft - k];
                    const float lr = 0.5f * (zkr + zcr);
                    const float li = 0.5f * (zki + zci);
                    const float rr = 0.5f * (zki - zci);
                    const float ri = -0.5f * (zkr - zcr);
                    spec_l_re_[k] = lr;
                    spec_l_im_[k] = li;
                    spec_r_re_[k] = rr;
                    spec_r_im_[k] = ri;
                    pwr_[k] = lr * lr + li * li + rr * rr + ri * ri;
                }
#endif

                // Shared stereo detection across calibrated 48 kHz bands (df = 187.5 Hz/bin).
                const float p_body = band_avg(pwr_, 2, 16);       // 375 - 3000 Hz
                const float p_sib = band_avg(pwr_, 32, 53);       // 6.0 - 9.94 kHz
                const float p_low_hi = band_avg(pwr_, 45, 61);    // 8.44 - 11.44 kHz
                const float p_swb_pre = band_avg(pwr_, 51, 61);   // 9.56 - 11.44 kHz
                const float p_pre16 = band_avg(pwr_, 67, 80);     // 12.56 - 15.00 kHz
                const float p_src = band_avg(pwr_, 59, 82);       // 11.06 - 15.38 kHz
                const float p_post16 = band_avg(pwr_, 90, 104);   // 16.88 - 19.50 kHz

                const float sib_alpha = slow_idle ? 0.115f : (idle_bypass ? 0.03f : 0.0075f);
                if (p_sib > 0.0f) {
                    sib_slow_ema_ =
                        (sib_slow_ema_ <= 0.0f) ? p_sib : ((1.0f - sib_alpha) * sib_slow_ema_ + sib_alpha * p_sib);
                }
                const bool sib_spike = (sib_slow_ema_ > 1e-11f && p_sib > 2.6f * sib_slow_ema_);
                const bool sib_dominant =
                    (p_sib > 8.0f * std::max(p_src, 1e-15f)) && (p_sib > 0.20f * std::max(p_body, 1e-15f));
                const float target_duck = (sib_spike || sib_dominant) ? 0.0f : 1.0f;
                // Fast 12 ms attack down on fricatives ("S"/"T"), smooth 120 ms release back up.
                const float duck_coef =
                    (target_duck < sib_duck_)
                        ? (slow_idle ? 0.85f : (idle_bypass ? 0.40f : 0.117f))
                        : (slow_idle ? 0.16f : (idle_bypass ? 0.043f : 0.011f));
                sib_duck_ += duck_coef * (target_duck - sib_duck_);

                // Only train the brickwall detector when HF content is musical/non-sibilant and above silence.
                if (!sib_dominant && p_body > 1e-9f && p_pre16 > 1e-11f) {
                    if (!ema_initialized_) {
                        ema_initialized_ = true;
                        p_low_hi_ema_ = p_low_hi;
                        p_pre16_ema_ = p_pre16;
                        p_post16_ema_ = p_post16;
                    } else {
                        const float bw_alpha = slow_idle ? 0.062f : (idle_bypass ? 0.016f : 0.004f);
                        const float bw_keep = 1.0f - bw_alpha;
                        p_low_hi_ema_ = bw_keep * p_low_hi_ema_ + bw_alpha * p_low_hi;
                        p_pre16_ema_ = bw_keep * p_pre16_ema_ + bw_alpha * p_pre16;
                        p_post16_ema_ = bw_keep * p_post16_ema_ + bw_alpha * p_post16;
                    }
                    const float nat_slope =
                        kLog2ToDb * fast_log2f(std::max(p_low_hi_ema_, 1e-18f) / std::max(p_pre16_ema_, 1e-18f));
                    const float cliff16 =
                        kLog2ToDb * fast_log2f(std::max(p_pre16_ema_, 1e-18f) / std::max(p_post16_ema_, 1e-18f));
                    brickwall_16_ = (cliff16 >= 20.0f) && (cliff16 >= std::max(0.0f, nat_slope) + 11.0f);
                }

                const bool swb_active = swb_hint && (p_swb_pre > 1e-10f) && (p_pre16 < 0.04f * p_swb_pre);
                mode12_blend_ += (swb_active ? 0.02f : -0.01f);
                mode12_blend_ = std::clamp(mode12_blend_, 0.0f, 1.0f);

                const bool want_ext = swb_active || brickwall_16_;
                blend_ += (want_ext ? (slow_idle ? 0.048f : (idle_bypass ? 0.012f : 0.003f)) : -0.002f);
                blend_ = std::clamp(blend_, 0.0f, 1.0f);

                const int cur_mode = active_mode();
                if (cur_mode > 0 && logged_state_ != cur_mode) {
                    logged_state_ = cur_mode;
                    OLOG("audio dsp: HF extension active (%s)",
                         cur_mode == 2 ? "12kHz SWB -> 20kHz" : "16kHz brickwall -> 20kHz");
                }

                const float eff_gain = blend_ * sib_duck_;
                if (eff_gain > 1e-4f) {
                    const float w12 = mode12_blend_;
                    const float w16 = 1.0f - w12;
                    const bool dom_band12 = (w12 > 0.5f);

                    // Spectral Flatness Measure (SFM) tonality guard + HF transient flux weighting.
                    const int sfm_lo = dom_band12 ? 43 : 59;
                    const int sfm_hi = dom_band12 ? 62 : 82;
                    const int sfm_n = sfm_hi - sfm_lo + 1;
                    float log_sum = 0.0f;
                    float lin_sum = 0.0f;
                    int k = sfm_lo;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    {
                        const float32x4_t eps_v = vdupq_n_f32(1e-24f);
                        float32x4_t v_log = vdupq_n_f32(0.0f);
                        float32x4_t v_lin = vdupq_n_f32(0.0f);
                        for (; k + 3 <= sfm_hi; k += 4) {
                            const float32x4_t p = vaddq_f32(vld1q_f32(pwr_.data() + k), eps_v);
                            v_log = vaddq_f32(v_log, neon_fast_log2f(p));
                            v_lin = vaddq_f32(v_lin, p);
                        }
                        log_sum = neon_hsum(v_log);
                        lin_sum = neon_hsum(v_lin);
                    }
#endif
                    for (; k <= sfm_hi; ++k) {
                        const float p = pwr_[k] + 1e-24f;
                        log_sum += fast_log2f(p);
                        lin_sum += p;
                    }
                    const float geo_mean = std::exp2f(log_sum / static_cast<float>(sfm_n));
                    const float arith_mean = lin_sum / static_cast<float>(sfm_n);
                    const float sfm = std::clamp(geo_mean / std::max(arith_mean, 1e-24f), 0.0f, 1.0f);
                    // Gentle tonal trim (~-2.1 dB max) now that tonal frames synthesize true octave harmonics;
                    // broadband air/cymbals stay at 1.0.
                    const float target_tonal = std::clamp(0.78f + 0.22f * ((sfm - 0.06f) / 0.44f), 0.78f, 1.0f);
                    tonal_guard_ += 0.20f * (target_tonal - tonal_guard_);

                    if (arith_mean > 0.0f) {
                        src_pwr_ema_ = (src_pwr_ema_ <= 0.0f) ? arith_mean : (0.96f * src_pwr_ema_ + 0.04f * arith_mean);
                    }
                    const float flux = arith_mean / std::max(src_pwr_ema_, 1e-24f);
                    const float target_trans = std::clamp(1.0f + 0.13f * (flux - 1.3f), 1.0f, 1.26f);
                    const float trans_coef = (target_trans > trans_boost_) ? 0.35f : 0.03f;
                    trans_boost_ += trans_coef * (target_trans - trans_boost_);

                    const float shaped_gain = eff_gain * tonal_guard_ * trans_boost_;
                    const float p_pres = band_avg(pwr_, 17, 42);  // 3.19 - 7.88 kHz presence anchor
                    const float body_db = kLog2ToDb * fast_log2f(std::max(p_body, 1e-24f));
                    const float pres_db = kLog2ToDb * fast_log2f(std::max(p_pres, 1e-24f));
                    // Stationary per-bin all-pass dispersion depth: full dispersion on broadband air/cymbals,
                    // driven toward 0 on sharp transient attacks so percussive phase remains vertically locked.
                    const float sfm_diffuse = std::clamp((sfm - 0.10f) / 0.45f, 0.0f, 1.0f);
                    const float trans_lock = std::clamp(1.90f - 0.85f * trans_boost_, 0.15f, 1.0f);
                    const float diffuse_beta = sfm_diffuse * trans_lock;

                    fft_re_.fill(0.0f);
                    fft_im_.fill(0.0f);
                    if (w16 > 1e-4f) {
                        // [15.56 .. 19.88 kHz]: octave harmonic from [7.78 .. 9.94 kHz] + diffuse from [11.06 .. 15.38 kHz]
                        synthesize_band_stereo(59, 6, 24, 0, 3, 5, shaped_gain * w16, body_db, pres_db, sfm,
                                               diffuse_beta, smooth_g16_, smooth_h16_);
                    } else {
                        for (int m = 0; m < kNumSub; ++m) {
                            smooth_g16_[m] *= 0.85f;
                            smooth_h16_[m] *= 0.85f;
                        }
                    }
                    if (w12 > 1e-4f) {
                        // SWB 12 kHz Opus: [11.81 .. 15.38 kHz] (+20) and [15.56 .. 19.13 kHz] (+40)
                        synthesize_band_stereo(43, 5, 20, 0, 3, 3, shaped_gain * w12, body_db, pres_db, sfm,
                                               0.85f * diffuse_beta, smooth_g12a_, smooth_h12a_);
                        synthesize_band_stereo(43, 5, 40, kNumSub, 3, 5, shaped_gain * w12, body_db, pres_db, sfm,
                                               diffuse_beta, smooth_g12b_, smooth_h12b_);
                    } else {
                        for (int m = 0; m < kNumSub; ++m) {
                            smooth_g12a_[m] *= 0.85f;
                            smooth_g12b_[m] *= 0.85f;
                            smooth_h12a_[m] *= 0.85f;
                            smooth_h12b_[m] *= 0.85f;
                        }
                    }
                    fft_inplace(true);
                    // Fuses IFFT 1/kFft normalization with 75%-overlap Hann COLA 1/1.5 scaling.
                    constexpr float inv_ola = 1.0f / (1.5f * static_cast<float>(kFft));
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    {
                        const float32x4_t inv_v = vdupq_n_f32(inv_ola);
                        for (int n = 0; n < kFft; n += 4) {
                            const float32x4_t ws = vmulq_f32(vld1q_f32(win + n), inv_v);
                            vst1q_f32(ola_l_.data() + n,
                                      neon_fma(vld1q_f32(ola_l_.data() + n), vld1q_f32(fft_re_.data() + n), ws));
                            vst1q_f32(ola_r_.data() + n,
                                      neon_fma(vld1q_f32(ola_r_.data() + n), vld1q_f32(fft_im_.data() + n), ws));
                        }
                    }
#else
                    for (int n = 0; n < kFft; ++n) {
                        const float ws = win[n] * inv_ola;
                        ola_l_[n] += fft_re_[n] * ws;
                        ola_r_[n] += fft_im_[n] * ws;
                    }
#endif
                    ola_tail_hops_ = kFft / kHop;
                } else {
                    for (int m = 0; m < kNumSub; ++m) {
                        smooth_g16_[m] *= 0.85f;
                        smooth_g12a_[m] *= 0.85f;
                        smooth_g12b_[m] *= 0.85f;
                        smooth_h16_[m] *= 0.85f;
                        smooth_h12a_[m] *= 0.85f;
                        smooth_h12b_[m] *= 0.85f;
                    }
                }
            }
        }

        // Pop the alignment-matched oldest 64 frames: strictly (dry + HF residual).
        if (priming_skip_ >= kHop) {
            priming_skip_ -= kHop;
        } else {
            const int start = priming_skip_;
            priming_skip_ = 0;
            if (emit) {
                const size_t base_out = out.size();
                const size_t count = static_cast<size_t>(kHop - start);
                out.resize(base_out + count * kTargetChannels);
                float* __restrict dst = out.data() + base_out;
                const float* __restrict dry_l = in_l_.data() + ring_head_ + start;
                const float* __restrict dry_r = in_r_.data() + ring_head_ + start;
                size_t idx = 0;
                if (ola_tail_hops_ == 0) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    for (; idx + 4 <= count; idx += 4) {
                        float32x4x2_t lr;
                        lr.val[0] = vld1q_f32(dry_l + idx);
                        lr.val[1] = vld1q_f32(dry_r + idx);
                        vst2q_f32(dst + 2 * idx, lr);
                    }
#endif
                    for (; idx < count; ++idx) {
                        dst[2 * idx] = dry_l[idx];
                        dst[2 * idx + 1] = dry_r[idx];
                    }
                } else {
                    const float* __restrict wet_l = ola_l_.data() + start;
                    const float* __restrict wet_r = ola_r_.data() + start;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    for (; idx + 4 <= count; idx += 4) {
                        float32x4x2_t lr;
                        lr.val[0] = vaddq_f32(vld1q_f32(dry_l + idx), vld1q_f32(wet_l + idx));
                        lr.val[1] = vaddq_f32(vld1q_f32(dry_r + idx), vld1q_f32(wet_r + idx));
                        vst2q_f32(dst + 2 * idx, lr);
                    }
#endif
                    for (; idx < count; ++idx) {
                        dst[2 * idx] = dry_l[idx] + wet_l[idx];
                        dst[2 * idx + 1] = dry_r[idx] + wet_r[idx];
                    }
                }
            }
        }

        ring_head_ = (ring_head_ + kHop) & (kFft - 1);
        if (ola_tail_hops_ > 0) {
            std::memmove(ola_l_.data(), ola_l_.data() + kHop, static_cast<size_t>(kDelay) * sizeof(float));
            std::memmove(ola_r_.data(), ola_r_.data() + kHop, static_cast<size_t>(kDelay) * sizeof(float));
            std::fill(ola_l_.begin() + kDelay, ola_l_.end(), 0.0f);
            std::fill(ola_r_.begin() + kDelay, ola_r_.end(), 0.0f);
            --ola_tail_hops_;
        }
        hop_idx_ = (hop_idx_ + 1) & 15;
    }

    alignas(64) std::array<float, kFft> hann_{};
    alignas(64) std::array<float, kR4TwSize> r4_tw_re_{};
    alignas(64) std::array<float, kR4TwSize> r4_tw_im_{};
    alignas(64) std::array<float, kR4TwSize> r4_tw_im_inv_{};

    // Mirrored planar input rings (2x kFft): &in_l_[ring_head_] is always a contiguous 64B-aligned 256-sample window.
    alignas(64) std::array<float, kFft * 2> in_l_{};
    alignas(64) std::array<float, kFft * 2> in_r_{};
    alignas(64) std::array<float, kFft> ola_l_{};
    alignas(64) std::array<float, kFft> ola_r_{};
    alignas(64) std::array<float, kFft> fft_re_{};
    alignas(64) std::array<float, kFft> fft_im_{};
    alignas(64) std::array<float, kFft> fft_tmp_re_{};
    alignas(64) std::array<float, kFft> fft_tmp_im_{};
    alignas(64) std::array<float, kFft / 2 + 1> spec_l_re_{};
    alignas(64) std::array<float, kFft / 2 + 1> spec_l_im_{};
    alignas(64) std::array<float, kFft / 2 + 1> spec_r_re_{};
    alignas(64) std::array<float, kFft / 2 + 1> spec_r_im_{};
    alignas(64) std::array<float, kFft / 2 + 1> pwr_{};
    alignas(64) std::array<float, kFft / 2 + 1> disp_phase_{};
    alignas(64) std::array<float, kFft / 2 + 1> harm_l_re_{};
    alignas(64) std::array<float, kFft / 2 + 1> harm_l_im_{};
    alignas(64) std::array<float, kFft / 2 + 1> harm_r_re_{};
    alignas(64) std::array<float, kFft / 2 + 1> harm_r_im_{};
    std::array<float, kNumSub> smooth_g16_{};
    std::array<float, kNumSub> smooth_g12a_{};
    std::array<float, kNumSub> smooth_g12b_{};
    std::array<float, kNumSub> smooth_h16_{};
    std::array<float, kNumSub> smooth_h12a_{};
    std::array<float, kNumSub> smooth_h12b_{};

    int ring_head_ = 0;
    int hop_fill_ = 0;
    int hop_idx_ = 0;
    int ola_tail_hops_ = 0;
    int idle_probe_count_ = 0;
    int priming_skip_ = kDelay;

    float p_low_hi_ema_ = 0.0f;
    float p_pre16_ema_ = 0.0f;
    float p_post16_ema_ = 0.0f;
    float sib_slow_ema_ = 0.0f;
    bool ema_initialized_ = false;
    bool brickwall_16_ = false;
    float blend_ = 0.0f;
    float mode12_blend_ = 0.0f;
    float sib_duck_ = 1.0f;
    float tonal_guard_ = 1.0f;
    float src_pwr_ema_ = 0.0f;
    float trans_boost_ = 1.0f;
    int logged_state_ = -1;
};

// ITU-R BS.775-3 float32 multi-channel -> stereo downmix (LFE omitted per Recommendation Annex 1).
// Uses NEON vld3q+vuzpq (5.1) and vld4q+vuzpq (7.1) for 4 frames/iter with ~10-12 live Q-regs.
void downmix_to_stereo(const float* __restrict src, size_t frames, int ch, bool vorbis_order, float* __restrict dst) {
    constexpr float kInvSqrt2 = 0.7071067811865475f;  // -3.01 dB (Center & 5.1 surrounds)
    constexpr float kHalf = 0.5f;                     // -6.02 dB each for 7.1 SL+RL (0.5^2 + 0.5^2 == 0.5)
    size_t i = 0;

    if (ch == 6) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float32x4_t k_v = vdupq_n_f32(kInvSqrt2);
        for (; i + 4 <= frames; i += 4) {
            const float* s = src + i * 6;
            const float32x4x3_t a = vld3q_f32(s);
            const float32x4x3_t b = vld3q_f32(s + 12);
            const float32x4x2_t p0 = vuzpq_f32(a.val[0], b.val[0]);
            const float32x4x2_t p1 = vuzpq_f32(a.val[1], b.val[1]);
            const float32x4x2_t p2 = vuzpq_f32(a.val[2], b.val[2]);
            // Vorbis 5.1: (FL,C,FR,RL,RR,LFE) -> p0=(FL,RL), p1=(C,RR), p2=(FR,LFE)
            // MPEG   5.1: (C,FL,FR,RL,RR,LFE) -> p0=(C,RL), p1=(FL,RR), p2=(FR,LFE)
            const float32x4_t fl = vorbis_order ? p0.val[0] : p1.val[0];
            const float32x4_t c = vorbis_order ? p1.val[0] : p0.val[0];
            const float32x4_t fr = p2.val[0];
            const float32x4_t rl = p0.val[1];
            const float32x4_t rr = p1.val[1];
            const float32x4_t c_att = vmulq_f32(c, k_v);
            float32x4x2_t out;
            out.val[0] = neon_fma(vaddq_f32(fl, c_att), rl, k_v);
            out.val[1] = neon_fma(vaddq_f32(fr, c_att), rr, k_v);
            vst2q_f32(dst + 2 * i, out);
        }
#endif
        for (; i < frames; ++i) {
            const float* s = src + i * 6;
            const float fl = vorbis_order ? s[0] : s[1];
            const float c = (vorbis_order ? s[1] : s[0]) * kInvSqrt2;
            const float fr = s[2];
            dst[2 * i] = fl + c + s[3] * kInvSqrt2;
            dst[2 * i + 1] = fr + c + s[4] * kInvSqrt2;
        }
        return;
    }

    if (ch == 8) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float32x4_t k_v = vdupq_n_f32(kInvSqrt2);
        const float32x4_t h_v = vdupq_n_f32(kHalf);
        for (; i + 4 <= frames; i += 4) {
            const float* s = src + i * 8;
            const float32x4x4_t a = vld4q_f32(s);
            const float32x4x4_t b = vld4q_f32(s + 16);
            const float32x4x2_t p0 = vuzpq_f32(a.val[0], b.val[0]);
            const float32x4x2_t p1 = vuzpq_f32(a.val[1], b.val[1]);
            const float32x4x2_t p2 = vuzpq_f32(a.val[2], b.val[2]);
            const float32x4x2_t p3 = vuzpq_f32(a.val[3], b.val[3]);
            // Vorbis 7.1: (FL,C,FR,SL,SR,RL,RR,LFE) -> p0=(FL,SR), p1=(C,RL), p2=(FR,RR), p3=(SL,LFE)
            // MPEG   7.1: (C,FL,FR,SL,SR,RL,RR,LFE) -> p0=(C,SR), p1=(FL,RL), p2=(FR,RR), p3=(SL,LFE)
            const float32x4_t fl = vorbis_order ? p0.val[0] : p1.val[0];
            const float32x4_t c = vorbis_order ? p1.val[0] : p0.val[0];
            const float32x4_t fr = p2.val[0];
            const float32x4_t sl = p3.val[0];
            const float32x4_t sr = p0.val[1];
            const float32x4_t rl = p1.val[1];
            const float32x4_t rr = p2.val[1];
            const float32x4_t c_att = vmulq_f32(c, k_v);
            float32x4x2_t out;
            out.val[0] = neon_fma(vaddq_f32(fl, c_att), vaddq_f32(sl, rl), h_v);
            out.val[1] = neon_fma(vaddq_f32(fr, c_att), vaddq_f32(sr, rr), h_v);
            vst2q_f32(dst + 2 * i, out);
        }
#endif
        for (; i < frames; ++i) {
            const float* s = src + i * 8;
            const float fl = vorbis_order ? s[0] : s[1];
            const float c = (vorbis_order ? s[1] : s[0]) * kInvSqrt2;
            const float fr = s[2];
            dst[2 * i] = fl + c + (s[3] + s[5]) * kHalf;
            dst[2 * i + 1] = fr + c + (s[4] + s[6]) * kHalf;
        }
        return;
    }

    const size_t stride = static_cast<size_t>(ch);
    for (i = 0; i < frames; ++i) {
        const float* s = src + i * stride;
        if (ch == 3) {
            const float fl = vorbis_order ? s[0] : s[1];
            const float c = (vorbis_order ? s[1] : s[0]) * kInvSqrt2;
            dst[2 * i] = fl + c;
            dst[2 * i + 1] = s[2] + c;
        } else if (ch == 4) {
            if (vorbis_order) {
                dst[2 * i] = s[0] + s[2] * kInvSqrt2;
                dst[2 * i + 1] = s[1] + s[3] * kInvSqrt2;
            } else {
                const float c = s[0] * kInvSqrt2 + s[3] * kHalf;
                dst[2 * i] = s[1] + c;
                dst[2 * i + 1] = s[2] + c;
            }
        } else if (ch == 5) {
            const float fl = vorbis_order ? s[0] : s[1];
            const float c = (vorbis_order ? s[1] : s[0]) * kInvSqrt2;
            dst[2 * i] = fl + c + s[3] * kInvSqrt2;
            dst[2 * i + 1] = s[2] + c + s[4] * kInvSqrt2;
        } else if (ch == 7) {
            const float fl = vorbis_order ? s[0] : s[1];
            const float c = (vorbis_order ? s[1] : s[0]) * kInvSqrt2 + s[5] * kHalf;
            dst[2 * i] = fl + c + s[3] * kInvSqrt2;
            dst[2 * i + 1] = s[2] + c + s[4] * kInvSqrt2;
        } else {
            dst[2 * i] = s[0];
            dst[2 * i + 1] = s[1];
        }
    }
}

}  // namespace

struct Pipeline::Impl {
    int pcm_bits = 32;
    double base_gain = 1.0;
    double base_atten_db = 1.0;
    double tp_trim = 1.0;
    int tp_hold_chunks = 0;
    std::atomic<float> eff_atten_db{1.0f};
    std::atomic<int> hf_mode{0};

    std::array<float, kTpHist> tp_hist_l_{};
    std::array<float, kTpHist> tp_hist_r_{};
    alignas(64) std::array<float, kTpHist + kFrameSamples + kTpLookahead> tp_buf_l_{};
    alignas(64) std::array<float, kTpHist + kFrameSamples + kTpLookahead> tp_buf_r_{};

    // Decoders (at most one active)
    OpusDecoder* opus = nullptr;
    OpusMSDecoder* opus_ms = nullptr;
    int opus_channels = 2;
    int opus_pre_skip_left = 0;
    bool opus_is_swb = false;
    std::vector<float> opus_buf;

    NeAACDecHandle aac = nullptr;
    int aac_rate = 0;
    bool aac_native_sbr = false;

    SincResampler resampler;
    HfExtender hf_extender;
    std::vector<float> work_in;
    std::vector<float> resampled_buf;
    std::vector<float> out_fifo;
    size_t out_fifo_pos = 0;
    std::vector<PcmBuffer> free_bufs;

    size_t out_fifo_frames() const { return (out_fifo.size() - out_fifo_pos) / kTargetChannels; }
    void clear_out_fifo() {
        out_fifo.clear();
        out_fifo_pos = 0;
    }

    void reclaim_frames(std::vector<PcmFrame>& out) {
        for (auto& f : out) {
            if (free_bufs.size() < 8 && f.data.capacity() > 0) {
                f.data.clear();
                free_bufs.push_back(std::move(f.data));
            }
        }
        out.clear();
    }

    // Contiguous 48 kHz sample-locked timestamp tracking
    bool pts_anchored = false;
    int64_t base_pts_ms = 0;
    int64_t emitted_frames = 0;
    uint64_t frames_decoded = 0;

    // 16-bit TPDF dither + 48 kHz psychoacoustic noise-shaping fallback & ADAA2 boundary state
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    std::array<double, 3> ns_err_l{};
    std::array<double, 3> ns_err_r{};
    std::array<double, 2> adaa_prev{};

    ~Impl() {
        if (opus) {
            opus_decoder_destroy(opus);
            opus = nullptr;
        }
        if (opus_ms) {
            opus_multistream_decoder_destroy(opus_ms);
            opus_ms = nullptr;
        }
        if (aac) {
            NeAACDecClose(aac);
            aac = nullptr;
        }
    }

    double uniform_half() {
        uint64_t z = (rng += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        z ^= (z >> 31);
        return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0) - 0.5;
    }

    double tpdf() { return uniform_half() - uniform_half(); }

    static float eval_tp_phase(const float* b_ch, size_t f, int ph) {
        float s = 0.0f;
        for (int j = 0; j < kTpTaps; ++j) {
            s += kBs1770Fwd[j][ph] * b_ch[f + static_cast<size_t>(j)];
        }
        return s;
    }

    // 3-point Lagrange quadratic peak interpolation on uniform 4x oversampled phases (ITU-R BS.1770-5):
    // removes most of the 4x grid's sub-sample under-read on hot frames (residual near 20 kHz is the
    // normative 12-tap filter's own roll-off, ~0.1 dB).
    static float refine_parabolic_peak(const float* b_ch, size_t f, size_t eval_frames, const float y[4]) {
        const float prev_y3 = (f > 0) ? eval_tp_phase(b_ch, f - 1, 3) : y[0];
        const float next_y0 = (f + 1 < eval_frames) ? eval_tp_phase(b_ch, f + 1, 0) : y[3];
        const float s[6] = {prev_y3, y[0], y[1], y[2], y[3], next_y0};
        float pk = std::max({std::abs(y[0]), std::abs(y[1]), std::abs(y[2]), std::abs(y[3])});
        for (int m = 1; m <= 4; ++m) {
            if ((s[m] - s[m - 1]) * (s[m] - s[m + 1]) >= 0.0f) {
                const float denom = s[m - 1] - 2.0f * s[m] + s[m + 1];
                if (std::abs(denom) > 1e-7f) {
                    const float delta = 0.5f * (s[m - 1] - s[m + 1]) / denom;
                    if (std::abs(delta) <= 0.5f) {
                        const float diff = s[m + 1] - s[m - 1];
                        pk = std::max(pk, std::abs(s[m] - 0.125f * (diff * diff) / denom));
                    }
                }
            }
        }
        return pk;
    }

    float measure_true_peak(const float* stereo, size_t frames, const float* lookahead_stereo, size_t lookahead_frames,
                            float cur_gain, size_t& first_over_frame) {
        first_over_frame = frames;
        if (frames == 0) return 0.0f;

        const size_t la_copy = std::min(lookahead_frames, static_cast<size_t>(kTpLookahead));
        float max_sample_abs = 0.0f;
        for (int k = 0; k < kTpHist; ++k) {
            max_sample_abs = std::max({max_sample_abs, std::abs(tp_hist_l_[k]), std::abs(tp_hist_r_[k])});
        }
        const size_t total_st = frames * kTargetChannels;
        size_t s = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        {
            float32x4_t m0 = vdupq_n_f32(0.0f);
            float32x4_t m1 = vdupq_n_f32(0.0f);
            float32x4_t m2 = vdupq_n_f32(0.0f);
            float32x4_t m3 = vdupq_n_f32(0.0f);
            for (; s + 16 <= total_st; s += 16) {
                m0 = vmaxq_f32(m0, vabsq_f32(vld1q_f32(stereo + s)));
                m1 = vmaxq_f32(m1, vabsq_f32(vld1q_f32(stereo + s + 4)));
                m2 = vmaxq_f32(m2, vabsq_f32(vld1q_f32(stereo + s + 8)));
                m3 = vmaxq_f32(m3, vabsq_f32(vld1q_f32(stereo + s + 12)));
            }
            for (; s + 4 <= total_st; s += 4) {
                m0 = vmaxq_f32(m0, vabsq_f32(vld1q_f32(stereo + s)));
            }
            max_sample_abs = std::max(max_sample_abs, neon_hmax(vmaxq_f32(vmaxq_f32(m0, m1), vmaxq_f32(m2, m3))));
        }
#endif
        for (; s < total_st; ++s) {
            max_sample_abs = std::max(max_sample_abs, std::abs(stereo[s]));
        }
        for (size_t k = 0; k < la_copy * kTargetChannels; ++k) {
            max_sample_abs = std::max(max_sample_abs, std::abs(lookahead_stereo[k]));
        }

        const float safe_gain = std::max(cur_gain, 1e-6f);
        const float over_raw_thresh = kTpCeiling / safe_gain;
        const float gate_thresh = over_raw_thresh / kBs1770GatedMaxL1;
        if (max_sample_abs <= gate_thresh) {
            if (frames >= static_cast<size_t>(kTpHist)) {
                const float* __restrict tail = stereo + (frames - static_cast<size_t>(kTpHist)) * kTargetChannels;
                for (int k = 0; k < kTpHist; ++k) {
                    tp_hist_l_[k] = tail[2 * k];
                    tp_hist_r_[k] = tail[2 * k + 1];
                }
            } else {
                const size_t keep = static_cast<size_t>(kTpHist) - frames;
                std::memmove(tp_hist_l_.data(), tp_hist_l_.data() + frames, keep * sizeof(float));
                std::memmove(tp_hist_r_.data(), tp_hist_r_.data() + frames, keep * sizeof(float));
                for (size_t k = 0; k < frames; ++k) {
                    tp_hist_l_[keep + k] = stereo[2 * k];
                    tp_hist_r_[keep + k] = stereo[2 * k + 1];
                }
            }
            return max_sample_abs;
        }

        float* __restrict bl = tp_buf_l_.data();
        float* __restrict br = tp_buf_r_.data();
        std::memcpy(bl, tp_hist_l_.data(), static_cast<size_t>(kTpHist) * sizeof(float));
        std::memcpy(br, tp_hist_r_.data(), static_cast<size_t>(kTpHist) * sizeof(float));
        float* __restrict cur_l = bl + kTpHist;
        float* __restrict cur_r = br + kTpHist;

        size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        for (; i + 4 <= frames; i += 4) {
            const float32x4x2_t lr = vld2q_f32(stereo + 2 * i);
            vst1q_f32(cur_l + i, lr.val[0]);
            vst1q_f32(cur_r + i, lr.val[1]);
        }
#endif
        for (; i < frames; ++i) {
            cur_l[i] = stereo[2 * i];
            cur_r[i] = stereo[2 * i + 1];
        }
        for (size_t k = 0; k < la_copy; ++k) {
            cur_l[frames + k] = lookahead_stereo[2 * k];
            cur_r[frames + k] = lookahead_stereo[2 * k + 1];
        }
        for (size_t k = la_copy; k < static_cast<size_t>(kTpLookahead); ++k) {
            cur_l[frames + k] = 0.0f;
            cur_r[frames + k] = 0.0f;
        }

        const size_t eval_frames = frames + static_cast<size_t>(kTpLookahead);
        const size_t total_span = static_cast<size_t>(kTpHist) + eval_frames;
        float dyn_thresh = over_raw_thresh;
        float dyn_gate = gate_thresh;
        float max_tp = 0.0f;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        float32x4_t max_tp_v = vdupq_n_f32(0.0f);
#endif
        for (size_t f = 0; f < eval_frames; ++f) {
            if ((f & 3u) == 0u && f + 16 <= total_span) {
                float blk_max = 0.0f;
                float core_max = 0.0f;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                const float32x4_t bm0 = vmaxq_f32(vabsq_f32(vld1q_f32(bl + f)), vabsq_f32(vld1q_f32(br + f)));
                const float32x4_t bm1 = vmaxq_f32(vabsq_f32(vld1q_f32(bl + f + 4)), vabsq_f32(vld1q_f32(br + f + 4)));
                const float32x4_t bm2 = vmaxq_f32(vabsq_f32(vld1q_f32(bl + f + 8)), vabsq_f32(vld1q_f32(br + f + 8)));
                const float32x4_t bm3 = vmaxq_f32(vabsq_f32(vld1q_f32(bl + f + 12)), vabsq_f32(vld1q_f32(br + f + 12)));
                const float32x4_t core4_v = vmaxq_f32(bm1, bm2);
                const float32x4_t blk_v = vmaxq_f32(vmaxq_f32(bm0, bm3), core4_v);
                blk_max = neon_hmax(blk_v);
                if (blk_max <= dyn_gate) {
                    max_tp = std::max(max_tp, blk_max);
                    f += 3;
                    continue;
                }
                core_max = neon_hmax(core4_v);
#else
                for (size_t k = 0; k < 16; ++k) {
                    const float av = std::max(std::abs(bl[f + k]), std::abs(br[f + k]));
                    blk_max = std::max(blk_max, av);
                    if (k >= 4 && k < 12) core_max = std::max(core_max, av);
                }
                if (blk_max <= dyn_gate) {
                    max_tp = std::max(max_tp, blk_max);
                    f += 3;
                    continue;
                }
#endif
                if (kTpParabolicBound * (kBs1770Core4L1 * core_max + kBs1770Outer8L1 * blk_max) <= dyn_thresh) {
                    max_tp = std::max(max_tp, core_max);
                    f += 3;
                    continue;
                }
            }

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            float32x4_t acc_l0 = vdupq_n_f32(0.0f);
            float32x4_t acc_l1 = vdupq_n_f32(0.0f);
            float32x4_t acc_r0 = vdupq_n_f32(0.0f);
            float32x4_t acc_r1 = vdupq_n_f32(0.0f);
            for (int j = 0; j < kTpTaps; j += 2) {
                const float32x4_t t0 = vld1q_f32(kBs1770Fwd[j]);
                const float32x4_t t1 = vld1q_f32(kBs1770Fwd[j + 1]);
                acc_l0 = neon_fma(acc_l0, t0, vld1q_dup_f32(bl + f + static_cast<size_t>(j)));
                acc_l1 = neon_fma(acc_l1, t1, vld1q_dup_f32(bl + f + static_cast<size_t>(j + 1)));
                acc_r0 = neon_fma(acc_r0, t0, vld1q_dup_f32(br + f + static_cast<size_t>(j)));
                acc_r1 = neon_fma(acc_r1, t1, vld1q_dup_f32(br + f + static_cast<size_t>(j + 1)));
            }
            const float32x4_t sl_v = vaddq_f32(acc_l0, acc_l1);
            const float32x4_t sr_v = vaddq_f32(acc_r0, acc_r1);
            float32x4_t pk_v = vmaxq_f32(vabsq_f32(sl_v), vabsq_f32(sr_v));
            if (f < frames) {
                pk_v = vmaxq_f32(pk_v, vabsq_f32(vld1q_dup_f32(cur_l + f)));
                pk_v = vmaxq_f32(pk_v, vabsq_f32(vld1q_dup_f32(cur_r + f)));
            }
            float frame_tp = neon_hmax(pk_v);
            if (frame_tp > 0.88f * dyn_thresh) {
                float yl[4], yr[4];
                vst1q_f32(yl, sl_v);
                vst1q_f32(yr, sr_v);
                frame_tp = std::max(frame_tp, refine_parabolic_peak(bl, f, eval_frames, yl));
                frame_tp = std::max(frame_tp, refine_parabolic_peak(br, f, eval_frames, yr));
                pk_v = vmaxq_f32(pk_v, vdupq_n_f32(frame_tp));
            }
            if (first_over_frame < frames) {
                max_tp_v = vmaxq_f32(max_tp_v, pk_v);
                if ((f & 3u) == 3u) {
                    max_tp = std::max(max_tp, neon_hmax(max_tp_v));
                    dyn_thresh = std::max(over_raw_thresh, max_tp);
                    dyn_gate = dyn_thresh / kBs1770GatedMaxL1;
                }
            } else {
                max_tp = std::max(max_tp, frame_tp);
                if (frame_tp > over_raw_thresh) {
                    first_over_frame = (f >= 5) ? std::min<size_t>(f - 5, frames - 1) : 0;
                    dyn_thresh = std::max(over_raw_thresh, max_tp);
                    dyn_gate = dyn_thresh / kBs1770GatedMaxL1;
                }
            }
#else
            float frame_tp = (f < frames) ? std::max(std::abs(cur_l[f]), std::abs(cur_r[f])) : 0.0f;
            float yl[4], yr[4];
            for (int ph = 0; ph < 4; ++ph) {
                float sl = 0.0f;
                float sr = 0.0f;
                for (int j = 0; j < kTpTaps; ++j) {
                    const float c = kBs1770Fwd[j][ph];
                    sl += c * bl[f + static_cast<size_t>(j)];
                    sr += c * br[f + static_cast<size_t>(j)];
                }
                yl[ph] = sl;
                yr[ph] = sr;
                frame_tp = std::max({frame_tp, std::abs(sl), std::abs(sr)});
            }
            if (frame_tp > 0.88f * dyn_thresh) {
                frame_tp = std::max(frame_tp, refine_parabolic_peak(bl, f, eval_frames, yl));
                frame_tp = std::max(frame_tp, refine_parabolic_peak(br, f, eval_frames, yr));
            }
            max_tp = std::max(max_tp, frame_tp);
            if (frame_tp > dyn_thresh) {
                if (first_over_frame == frames && frame_tp > over_raw_thresh) {
                    first_over_frame = (f >= 5) ? std::min<size_t>(f - 5, frames - 1) : 0;
                }
                dyn_thresh = std::max(over_raw_thresh, max_tp);
                dyn_gate = dyn_thresh / kBs1770GatedMaxL1;
            }
#endif
        }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        max_tp = std::max(max_tp, neon_hmax(max_tp_v));
#endif

        std::memcpy(tp_hist_l_.data(), bl + frames, static_cast<size_t>(kTpHist) * sizeof(float));
        std::memcpy(tp_hist_r_.data(), br + frames, static_cast<size_t>(kTpHist) * sizeof(float));
        return max_tp;
    }

    void pack_samples(const float* stereo, size_t frames, double g_start, double g_end, size_t ramp_frames,
                      PcmBuffer& bytes) {
        if (frames == 0) {
            bytes.clear();
            return;
        }
        const size_t bps = static_cast<size_t>(pcm_bits / 8);
        bytes.resize_uninit(frames * kTargetChannels * bps);
        uint8_t* __restrict dst = bytes.data();
        const double inv_ramp = (ramp_frames > 0) ? (1.0 / static_cast<double>(ramp_frames)) : 0.0;

        auto scaled_at = [&](ptrdiff_t f, int c) -> double {
            if (f < 0) return adaa_prev[static_cast<size_t>(c)];
            const size_t uf = std::min<size_t>(static_cast<size_t>(f), frames - 1);
            const double g = (uf < ramp_frames)
                                 ? (g_start + (g_end - g_start) * (static_cast<double>(uf + 1) * inv_ramp))
                                 : g_end;
            return static_cast<double>(stereo[uf * kTargetChannels + static_cast<size_t>(c)]) * g;
        };

        auto adaa_frame = [&](size_t f, int c) -> double {
            const ptrdiff_t pf = static_cast<ptrdiff_t>(f);
            return guard_peak_adaa2(scaled_at(pf - 1, c), scaled_at(pf, c), scaled_at(pf + 1, c));
        };

        if (pcm_bits == 32) {
            const size_t total = frames * kTargetChannels;
            uint8_t* const dst_base = dst;
            const size_t ramp_samples = ramp_frames * kTargetChannels;
            size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            const float32x4_t limit_v = vdupq_n_f32(static_cast<float>(kGuardKnee));
            const float32x4_t scale32_v = vdupq_n_f32(2147483648.0f);
            bool need_adaa_fixup = (std::max(std::abs(adaa_prev[0]), std::abs(adaa_prev[1])) > kGuardKnee);
            if (ramp_frames > 0) {
                const float g0 = static_cast<float>(g_start);
                const float dg = static_cast<float>((g_end - g_start) * inv_ramp);
                const float g_init[4] = {g0 + dg, g0 + dg, g0 + 2.0f * dg, g0 + 2.0f * dg};
                float32x4_t ramp_g_v = vld1q_f32(g_init);
                const float32x4_t ramp_step_v = vdupq_n_f32(2.0f * dg);
                uint32x4_t over_ramp = vdupq_n_u32(0u);
                for (; i < ramp_samples; i += 4) {
                    const float32x4_t v = vmulq_f32(vld1q_f32(stereo + i), ramp_g_v);
                    over_ramp = vorrq_u32(over_ramp, vcgtq_f32(vabsq_f32(v), limit_v));
                    const float32x4_t s = vmulq_f32(v, scale32_v);
                    vst1q_u8(dst, vreinterpretq_u8_s32(neon_cvtn_s32(s)));
                    dst += 16;
                    ramp_g_v = vaddq_f32(ramp_g_v, ramp_step_v);
                }
                const uint32x2_t r_any2 = vorr_u32(vget_low_u32(over_ramp), vget_high_u32(over_ramp));
                if (vget_lane_u32(vpmax_u32(r_any2, r_any2), 0) != 0u) need_adaa_fixup = true;
            }
            const float32x4_t gain_v = vdupq_n_f32(static_cast<float>(g_end));
            uint32x4_t over_any = vdupq_n_u32(0u);
            // Branchless 16-wide (64B full-cache-line) NEON loop: emits 4 back-to-back 16B stores aligned to 64B
            // so Cortex-A72's 3-line Write-Streaming detector bypasses L1D allocation for write-once PCM output.
            for (; i + 16 <= total; i += 16) {
                const float32x4_t v0 = vmulq_f32(vld1q_f32(stereo + i), gain_v);
                const float32x4_t v1 = vmulq_f32(vld1q_f32(stereo + i + 4), gain_v);
                over_any = vorrq_u32(over_any, vcgtq_f32(vabsq_f32(v0), limit_v));
                over_any = vorrq_u32(over_any, vcgtq_f32(vabsq_f32(v1), limit_v));
                const uint8x16_t out0 = vreinterpretq_u8_s32(neon_cvtn_s32(vmulq_f32(v0, scale32_v)));
                const uint8x16_t out1 = vreinterpretq_u8_s32(neon_cvtn_s32(vmulq_f32(v1, scale32_v)));

                const float32x4_t v2 = vmulq_f32(vld1q_f32(stereo + i + 8), gain_v);
                const float32x4_t v3 = vmulq_f32(vld1q_f32(stereo + i + 12), gain_v);
                over_any = vorrq_u32(over_any, vcgtq_f32(vabsq_f32(v2), limit_v));
                over_any = vorrq_u32(over_any, vcgtq_f32(vabsq_f32(v3), limit_v));
                const uint8x16_t out2 = vreinterpretq_u8_s32(neon_cvtn_s32(vmulq_f32(v2, scale32_v)));
                const uint8x16_t out3 = vreinterpretq_u8_s32(neon_cvtn_s32(vmulq_f32(v3, scale32_v)));

                vst1q_u8(dst, out0);
                vst1q_u8(dst + 16, out1);
                vst1q_u8(dst + 32, out2);
                vst1q_u8(dst + 48, out3);
                dst += 64;
            }
            for (; i + 4 <= total; i += 4) {
                const float32x4_t v = vmulq_f32(vld1q_f32(stereo + i), gain_v);
                over_any = vorrq_u32(over_any, vcgtq_f32(vabsq_f32(v), limit_v));
                vst1q_u8(dst, vreinterpretq_u8_s32(neon_cvtn_s32(vmulq_f32(v, scale32_v))));
                dst += 16;
            }
            const uint32x2_t any2 = vorr_u32(vget_low_u32(over_any), vget_high_u32(over_any));
            if (vget_lane_u32(vpmax_u32(any2, any2), 0) != 0u) need_adaa_fixup = true;
            if (need_adaa_fixup) {
                // Rare (<0.1%): fix up only samples touching the >0.995 knee using centered 2nd-order ADAA2.
                const size_t vec_frames = i / kTargetChannels;
                for (size_t f = 0; f < vec_frames; ++f) {
                    const ptrdiff_t pf = static_cast<ptrdiff_t>(f);
                    for (int c = 0; c < kTargetChannels; ++c) {
                        const double xm1 = scaled_at(pf - 1, c);
                        const double x0 = scaled_at(pf, c);
                        const double xp1 = scaled_at(pf + 1, c);
                        if (std::max({std::abs(xm1), std::abs(x0), std::abs(xp1)}) > kGuardKnee) {
                            const double sv = guard_peak_adaa2(xm1, x0, xp1);
                            const long long sq = std::llrint(sv * 2147483647.0);
                            const uint32_t u = static_cast<uint32_t>(
                                static_cast<int32_t>(std::clamp<long long>(sq, INT32_MIN, INT32_MAX)));
                            uint8_t* p = dst_base + 4 * (f * kTargetChannels + static_cast<size_t>(c));
                            p[0] = static_cast<uint8_t>(u & 0xffu);
                            p[1] = static_cast<uint8_t>((u >> 8) & 0xffu);
                            p[2] = static_cast<uint8_t>((u >> 16) & 0xffu);
                            p[3] = static_cast<uint8_t>((u >> 24) & 0xffu);
                        }
                    }
                }
            }
            for (size_t f = i / kTargetChannels; f < frames; ++f) {
                for (int c = 0; c < kTargetChannels; ++c) {
                    const double v = adaa_frame(f, c);
                    const long long q = std::llrint(v * 2147483647.0);
                    const uint32_t u = static_cast<uint32_t>(
                        static_cast<int32_t>(std::clamp<long long>(q, INT32_MIN, INT32_MAX)));
                    dst[0] = static_cast<uint8_t>(u & 0xffu);
                    dst[1] = static_cast<uint8_t>((u >> 8) & 0xffu);
                    dst[2] = static_cast<uint8_t>((u >> 16) & 0xffu);
                    dst[3] = static_cast<uint8_t>((u >> 24) & 0xffu);
                    dst += 4;
                }
            }
#else
            (void)dst_base;
            (void)ramp_samples;
            (void)i;
            (void)total;
            for (size_t f = 0; f < frames; ++f) {
                for (int c = 0; c < kTargetChannels; ++c) {
                    const double v = adaa_frame(f, c);
                    const long long q = std::llrint(v * 2147483647.0);
                    const uint32_t u = static_cast<uint32_t>(
                        static_cast<int32_t>(std::clamp<long long>(q, INT32_MIN, INT32_MAX)));
                    dst[0] = static_cast<uint8_t>(u & 0xffu);
                    dst[1] = static_cast<uint8_t>((u >> 8) & 0xffu);
                    dst[2] = static_cast<uint8_t>((u >> 16) & 0xffu);
                    dst[3] = static_cast<uint8_t>((u >> 24) & 0xffu);
                    dst += 4;
                }
            }
#endif
        } else if (pcm_bits == 24) {
            constexpr double inv_24 = 1.0 / 8388607.0;
            for (size_t f = 0; f < frames; ++f) {
                for (int c = 0; c < kTargetChannels; ++c) {
                    const double v = adaa_frame(f, c) + tpdf() * inv_24;
                    const long long q = std::llrint(v * 8388607.0);
                    const uint32_t u = static_cast<uint32_t>(
                        static_cast<int32_t>(std::clamp<long long>(q, -8388608LL, 8388607LL)));
                    dst[0] = static_cast<uint8_t>(u & 0xffu);
                    dst[1] = static_cast<uint8_t>((u >> 8) & 0xffu);
                    dst[2] = static_cast<uint8_t>((u >> 16) & 0xffu);
                    dst += 3;
                }
            }
        } else {
            // 16-bit fallback: Lipshitz TPDF dither + 48 kHz ISO 226:2023 3-tap error feedback.
            std::array<double, 3>* errs[2] = {&ns_err_l, &ns_err_r};
            for (size_t f = 0; f < frames; ++f) {
                for (int c = 0; c < kTargetChannels; ++c) {
                    auto& eh = *errs[c];
                    const double v = adaa_frame(f, c);
                    const double target = v * 32767.0;
                    const double u = target + kWanH1 * eh[0] + kWanH2 * eh[1] + kWanH3 * eh[2];
                    const long long q = std::llrint(std::clamp(u + tpdf(), -32768.0, 32767.0));
                    const double e = std::clamp(u - static_cast<double>(q), -2.0, 2.0);
                    eh[2] = eh[1];
                    eh[1] = eh[0];
                    eh[0] = e;
                    const uint16_t out_u = static_cast<uint16_t>(static_cast<int16_t>(q));
                    dst[0] = static_cast<uint8_t>(out_u & 0xffu);
                    dst[1] = static_cast<uint8_t>((out_u >> 8) & 0xffu);
                    dst += 2;
                }
            }
        }
        const ptrdiff_t last_f = static_cast<ptrdiff_t>(frames) - 1;
        adaa_prev[0] = scaled_at(last_f, 0);
        adaa_prev[1] = scaled_at(last_f, 1);
    }

    void drain_chunks(std::vector<PcmFrame>& out, bool flush_tail) {
        const size_t min_frames = flush_tail ? 1 : static_cast<size_t>(kFrameSamples);
        size_t offset_frames = 0;
        const size_t avail_frames = out_fifo_frames();
        while (avail_frames - offset_frames >= min_frames) {
            const size_t take = std::min<size_t>(kFrameSamples, avail_frames - offset_frames);
            if (!flush_tail && take < static_cast<size_t>(kFrameSamples)) break;
            PcmFrame pkt;
            if (!free_bufs.empty()) {
                pkt.data = std::move(free_bufs.back());
                free_bufs.pop_back();
            }
            pkt.pts_ms = base_pts_ms + (emitted_frames * 1000LL + kTargetRate / 2) / kTargetRate;
            pkt.duration_ms = std::max<int64_t>(1, (static_cast<int64_t>(take) * 1000LL + kTargetRate / 2) / kTargetRate);
            const float* const chunk_ptr = out_fifo.data() + out_fifo_pos + offset_frames * kTargetChannels;
            const size_t rem_frames = avail_frames - offset_frames - take;
            const size_t la_frames = std::min<size_t>(kTpLookahead, rem_frames);
            const float* const la_ptr = (la_frames > 0) ? (chunk_ptr + take * kTargetChannels) : nullptr;
            size_t first_over_frame = take;
            const float chunk_tp =
                measure_true_peak(chunk_ptr, take, la_ptr, la_frames, static_cast<float>(base_gain * tp_trim),
                                  first_over_frame);
            const double prev_trim = tp_trim;
            if (static_cast<double>(chunk_tp) * base_gain * tp_trim > static_cast<double>(kTpCeiling)) {
                tp_trim = std::clamp(static_cast<double>(kTpCeiling) / (static_cast<double>(chunk_tp) * base_gain),
                                     kMinTpTrim, tp_trim);
                tp_hold_chunks = kTpHoldChunks;
            } else if (tp_trim < 1.0) {
                if (tp_hold_chunks > 0) {
                    --tp_hold_chunks;
                } else {
                    tp_trim = std::min(1.0, tp_trim * kTpReleasePerChunk);
                }
            }
            if (tp_trim != prev_trim) {
                if (tp_trim >= 1.0) {
                    eff_atten_db.store(static_cast<float>(base_atten_db), std::memory_order_relaxed);
                } else {
                    constexpr float kTpLog2ToDb = 6.02059991328f;
                    const float trim_db = std::max(0.0f, -kTpLog2ToDb * fast_log2f(static_cast<float>(tp_trim)));
                    eff_atten_db.store(static_cast<float>(base_atten_db) + trim_db, std::memory_order_relaxed);
                }
            }
            const double g_start = base_gain * prev_trim;
            const double g_end = base_gain * tp_trim;
            size_t ramp_frames = 0;
            if (g_start != g_end) {
                const size_t raw_ramp = (g_end < g_start) ? first_over_frame : take;
                ramp_frames = (pcm_bits == 32) ? std::min<size_t>(64, raw_ramp & ~size_t{7})
                                               : std::min<size_t>(64, raw_ramp);
            }
            pack_samples(chunk_ptr, take, g_start, g_end, ramp_frames, pkt.data);
            out.push_back(std::move(pkt));
            offset_frames += take;
            emitted_frames += static_cast<int64_t>(take);
        }
        if (offset_frames > 0) {
            out_fifo_pos += offset_frames * kTargetChannels;
            if (out_fifo_pos >= out_fifo.size()) {
                clear_out_fifo();
            } else if (out_fifo_pos >= static_cast<size_t>(kFrameSamples) * 4 * kTargetChannels) {
                out_fifo.erase(out_fifo.begin(), out_fifo.begin() + static_cast<std::ptrdiff_t>(out_fifo_pos));
                out_fifo_pos = 0;
            }
        }
    }
};

Pipeline::Pipeline() : impl_(std::make_unique<Impl>()) {}
Pipeline::~Pipeline() = default;

bool Pipeline::init(const media::TrackInfo& track, bool has_loudness_db, double loudness_db, int pcm_bits) {
    if (pcm_bits != 32 && pcm_bits != 24 && pcm_bits != 16) return false;
    impl_->pcm_bits = pcm_bits;

    // Linear-only normalization: honor YouTube loudnessDb attenuation (never boost into limiting),
    // with >= 1.0 dB base pad plus ITU-R BS.1770-4 true-peak auto-headroom so hot lossy frames never clip DAC/Bluetooth stages.
    const double yt_atten = (has_loudness_db && loudness_db > 0.0) ? std::clamp(loudness_db, 0.0, 18.0) : 0.0;
    impl_->base_atten_db = std::max(1.0, yt_atten);
    impl_->base_gain = std::pow(10.0, -impl_->base_atten_db / 20.0);
    impl_->tp_trim = 1.0;
    impl_->tp_hold_chunks = 0;
    impl_->eff_atten_db.store(static_cast<float>(impl_->base_atten_db), std::memory_order_relaxed);
    impl_->tp_hist_l_.fill(0.0f);
    impl_->tp_hist_r_.fill(0.0f);
    impl_->tp_buf_l_.fill(0.0f);
    impl_->tp_buf_r_.fill(0.0f);
    impl_->ns_err_l.fill(0.0);
    impl_->ns_err_r.fill(0.0);
    impl_->adaa_prev.fill(0.0);
    impl_->frames_decoded = 0;
    impl_->opus_is_swb = false;
    impl_->aac_native_sbr = false;
    impl_->hf_mode.store(0, std::memory_order_relaxed);

    if (track.codec == media::Codec::Opus) {
        int ch = track.channels > 0 ? static_cast<int>(track.channels) : 2;
        int gain_q8 = 0;
        int opus_pre_skip = 0;
        int mapping_family = 0;
        int ms_streams = 0;
        int ms_coupled = 0;
        std::array<unsigned char, 8> ms_mapping{};
        bool have_ms_header = false;
        if (track.codec_data.size() >= 19 && std::memcmp(track.codec_data.data(), "OpusHead", 8) == 0) {
            ch = static_cast<int>(track.codec_data[9]);
            opus_pre_skip = static_cast<int>(le16(track.codec_data.data() + 10));
            gain_q8 = static_cast<int>(sle16(track.codec_data.data() + 16));
            mapping_family = static_cast<int>(track.codec_data[18]);
            if (mapping_family == 1 && ch >= 1 && ch <= 8 &&
                track.codec_data.size() >= static_cast<size_t>(21 + ch)) {
                ms_streams = static_cast<int>(track.codec_data[19]);
                ms_coupled = static_cast<int>(track.codec_data[20]);
                std::memcpy(ms_mapping.data(), track.codec_data.data() + 21, static_cast<size_t>(ch));
                have_ms_header = (ms_streams > 0 && ms_coupled >= 0 && ms_coupled <= ms_streams);
            }
        }
        if (ch < 1 || ch > 8) {
            OLOG("audio dsp: unsupported Opus channel count (%d)", ch);
            return false;
        }
        impl_->opus_pre_skip_left = opus_pre_skip;
        impl_->opus_channels = ch;
        int err = OPUS_OK;
        if (ch <= 2 && mapping_family == 0) {
            impl_->opus = opus_decoder_create(kTargetRate, ch, &err);
            if (!impl_->opus || err != OPUS_OK) {
                OLOG("audio dsp: opus_decoder_create failed (%d)", err);
                return false;
            }
            // Disable CELT intensity-stereo 180-deg HF phase inversion so L+R remain phase-coherent
            // when fed into TV speakers or HDMI ARC soundbar center/surround upmixers.
#ifdef OPUS_SET_PHASE_INVERSION_DISABLED
            opus_decoder_ctl(impl_->opus, OPUS_SET_PHASE_INVERSION_DISABLED(1));
#endif
            if (gain_q8 != 0) {
                opus_decoder_ctl(impl_->opus, OPUS_SET_GAIN(static_cast<opus_int32>(gain_q8)));
            }
        } else {
            if (!have_ms_header) {
                // Default RFC 7845 Vorbis mapping if a container omitted the multistream table.
                if (ch == 6) {
                    ms_streams = 4;
                    ms_coupled = 2;
                    ms_mapping = {0, 4, 1, 2, 3, 5, 0, 0};
                } else if (ch == 8) {
                    ms_streams = 5;
                    ms_coupled = 3;
                    ms_mapping = {0, 6, 1, 2, 3, 4, 5, 7};
                } else {
                    OLOG("audio dsp: Opus %dch missing RFC 7845 channel mapping", ch);
                    return false;
                }
            }
            impl_->opus_ms =
                opus_multistream_decoder_create(kTargetRate, ch, ms_streams, ms_coupled, ms_mapping.data(), &err);
            if (!impl_->opus_ms || err != OPUS_OK) {
                OLOG("audio dsp: opus_multistream_decoder_create (%dch) failed (%d)", ch, err);
                return false;
            }
#ifdef OPUS_SET_PHASE_INVERSION_DISABLED
            opus_multistream_decoder_ctl(impl_->opus_ms, OPUS_SET_PHASE_INVERSION_DISABLED(1));
#endif
            if (gain_q8 != 0) {
                opus_multistream_decoder_ctl(impl_->opus_ms, OPUS_SET_GAIN(static_cast<opus_int32>(gain_q8)));
            }
            OLOG("audio dsp: Opus %dch multistream active (NEON BS.775 -> stereo)", ch);
        }
        impl_->opus_buf.resize(static_cast<size_t>(5760) * static_cast<size_t>(ch));
        impl_->resampler.configure(kTargetRate);
    } else if (track.codec == media::Codec::AAC) {
        if (track.codec_data.empty()) {
            OLOG("audio dsp: AAC missing AudioSpecificConfig");
            return false;
        }
        impl_->aac = NeAACDecOpen();
        if (!impl_->aac) {
            OLOG("audio dsp: NeAACDecOpen failed");
            return false;
        }
        NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(impl_->aac);
        cfg->outputFormat = FAAD_FMT_FLOAT;
        cfg->downMatrix = 1;
        cfg->dontUpSampleImplicitSBR = 0;
        NeAACDecSetConfiguration(impl_->aac, cfg);

        unsigned long sr = 0;
        unsigned char ch = 0;
        const int init_rc = static_cast<signed char>(
            NeAACDecInit2(impl_->aac, const_cast<unsigned char*>(track.codec_data.data()),
                          static_cast<unsigned long>(track.codec_data.size()), &sr, &ch));
        if (init_rc < 0 || sr == 0 || ch == 0) {
            OLOG("audio dsp: NeAACDecInit2 failed");
            return false;
        }
        impl_->aac_rate = static_cast<int>(sr);
        // Implicit-SBR HE-AAC reports the half base rate (22.05/24 kHz) until frame 1 decodes;
        // defer table creation in that case so we don't build and discard a 320-phase Kaiser table.
        if (impl_->aac_rate > 24000) {
            impl_->resampler.configure(impl_->aac_rate);
        }
    } else {
        return false;
    }

    impl_->work_in.reserve(static_cast<size_t>(kFrameSamples) * 4 * kTargetChannels);
    impl_->resampled_buf.reserve(static_cast<size_t>(kFrameSamples) * 4 * kTargetChannels);
    impl_->out_fifo.reserve(static_cast<size_t>(kFrameSamples) * 4 * kTargetChannels);
    return true;
}

bool Pipeline::reconfigure_bits(int pcm_bits) {
    if (pcm_bits != 32 && pcm_bits != 24 && pcm_bits != 16) return false;
    impl_->pcm_bits = pcm_bits;
    return true;
}

void Pipeline::reset() {
    if (impl_->opus) {
        opus_decoder_ctl(impl_->opus, OPUS_RESET_STATE);
        impl_->opus_pre_skip_left = 0;  // post-seek priming skips MDCT warmup window cleanly via pts threshold
    }
    if (impl_->opus_ms) {
        opus_multistream_decoder_ctl(impl_->opus_ms, OPUS_RESET_STATE);
        impl_->opus_pre_skip_left = 0;
    }
    if (impl_->aac) {
        NeAACDecPostSeekReset(impl_->aac, -1);
    }
    impl_->resampler.reset();
    impl_->hf_extender.reset_buffers();
    impl_->resampled_buf.clear();
    impl_->clear_out_fifo();
    impl_->pts_anchored = false;
    impl_->emitted_frames = 0;
    impl_->tp_hist_l_.fill(0.0f);
    impl_->tp_hist_r_.fill(0.0f);
    impl_->tp_buf_l_.fill(0.0f);
    impl_->tp_buf_r_.fill(0.0f);
    impl_->ns_err_l.fill(0.0);
    impl_->ns_err_r.fill(0.0);
    impl_->adaa_prev.fill(0.0);
}

bool Pipeline::process(const uint8_t* data, size_t size, int64_t pts_ms, bool emit_output, std::vector<PcmFrame>& out) {
    impl_->reclaim_frames(out);
    if (!data || size == 0) return true;

    const float* decoded_ptr = nullptr;
    size_t decoded_frames = 0;
    int dec_ch = 2;

    if (impl_->opus || impl_->opus_ms) {
        const int n =
            impl_->opus
                ? opus_decode_float(impl_->opus, data, static_cast<opus_int32>(size), impl_->opus_buf.data(), 5760, 0)
                : opus_multistream_decode_float(impl_->opus_ms, data, static_cast<opus_int32>(size),
                                                impl_->opus_buf.data(), 5760, 0);
        if (n < 0) {
            OLOG("audio dsp: opus decode error %d", n);
            return impl_->frames_decoded > 0;
        }
        opus_int32 bw = OPUS_BANDWIDTH_FULLBAND;
        const int bw_rc = impl_->opus ? opus_decoder_ctl(impl_->opus, OPUS_GET_BANDWIDTH(&bw))
                                      : opus_multistream_decoder_ctl(impl_->opus_ms, OPUS_GET_BANDWIDTH(&bw));
        if (bw_rc == OPUS_OK) {
            impl_->opus_is_swb = (bw == OPUS_BANDWIDTH_SUPERWIDEBAND);
        }
        int skip = std::min(n, impl_->opus_pre_skip_left);
        impl_->opus_pre_skip_left -= skip;
        decoded_frames = static_cast<size_t>(n - skip);
        decoded_ptr = impl_->opus_buf.data() + static_cast<size_t>(skip) * static_cast<size_t>(impl_->opus_channels);
        dec_ch = impl_->opus_channels;
    } else if (impl_->aac) {
        NeAACDecFrameInfo fi{};
        void* pcm = NeAACDecDecode(impl_->aac, &fi, const_cast<unsigned char*>(data), static_cast<unsigned long>(size));
        if (fi.error != 0) {
            OLOG("audio dsp: aac decode error %u (%s)", fi.error, NeAACDecGetErrorMessage(fi.error));
            return impl_->frames_decoded > 0;
        }
        if (!pcm || fi.samples == 0 || fi.channels == 0) return true;
        if (!impl_->resampler.configured() || (fi.samplerate > 0 && static_cast<int>(fi.samplerate) != impl_->aac_rate)) {
            if (fi.samplerate > 0) impl_->aac_rate = static_cast<int>(fi.samplerate);
            impl_->resampler.configure(impl_->aac_rate);
        }
        impl_->aac_native_sbr = (fi.sbr == SBR_UPSAMPLED || fi.sbr == SBR_DOWNSAMPLED);
        dec_ch = static_cast<int>(fi.channels);
        decoded_frames = static_cast<size_t>(fi.samples) / static_cast<size_t>(dec_ch);
        decoded_ptr = static_cast<const float*>(pcm);
    } else {
        return false;
    }

    if (decoded_frames == 0) return true;
    impl_->frames_decoded += decoded_frames;

    if (!emit_output) {
        // Warm up decoder MDCT + resampler FIR + WOLA state cleanly before post-seek start point.
        impl_->pts_anchored = false;
        impl_->clear_out_fifo();
    } else {
        const int64_t expected_pts =
            impl_->base_pts_ms +
            ((impl_->emitted_frames + static_cast<int64_t>(impl_->out_fifo_frames())) * 1000LL +
             kTargetRate / 2) /
                kTargetRate;
        if (!impl_->pts_anchored || std::abs(pts_ms - expected_pts) > 80) {
            if (impl_->pts_anchored && impl_->out_fifo_frames() > 0) {
                impl_->drain_chunks(out, true);
            }
            impl_->pts_anchored = true;
            impl_->base_pts_ms = pts_ms;
            impl_->emitted_frames = 0;
        }
    }

    const float* stereo_ptr = decoded_ptr;
    if (dec_ch == 1) {
        impl_->work_in.resize(decoded_frames * kTargetChannels);
        size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        float* __restrict dst_st = impl_->work_in.data();
        for (; i + 4 <= decoded_frames; i += 4) {
            const float32x4_t m = vld1q_f32(decoded_ptr + i);
            float32x4x2_t st;
            st.val[0] = m;
            st.val[1] = m;
            vst2q_f32(dst_st + 2 * i, st);
        }
#endif
        for (; i < decoded_frames; ++i) {
            const float s = decoded_ptr[i];
            impl_->work_in[2 * i] = s;
            impl_->work_in[2 * i + 1] = s;
        }
        stereo_ptr = impl_->work_in.data();
    } else if (dec_ch > 2) {
        impl_->work_in.resize(decoded_frames * kTargetChannels);
        const bool vorbis_order = (impl_->opus != nullptr || impl_->opus_ms != nullptr);
        downmix_to_stereo(decoded_ptr, decoded_frames, dec_ch, vorbis_order, impl_->work_in.data());
        stereo_ptr = impl_->work_in.data();
    }

    // Resample to 48 kHz unconditionally while priming so FIR history warms up smoothly too.
    // At native 48 kHz (e.g. Opus), feed stereo_ptr straight into HfExtender with zero extra copies.
    const float* rate48_ptr = stereo_ptr;
    size_t rate48_frames = decoded_frames;
    if (impl_->resampler.active()) {
        impl_->resampled_buf.clear();
        impl_->resampler.process(stereo_ptr, decoded_frames, true, impl_->resampled_buf);
        rate48_ptr = impl_->resampled_buf.data();
        rate48_frames = impl_->resampled_buf.size() / kTargetChannels;
    }

    const bool allow_ext = !(impl_->aac && impl_->aac_native_sbr);
    impl_->hf_extender.process(rate48_ptr, rate48_frames, allow_ext, impl_->opus_is_swb, emit_output, impl_->out_fifo);
    impl_->hf_mode.store(allow_ext ? impl_->hf_extender.active_mode() : 0, std::memory_order_relaxed);
    if (emit_output) {
        impl_->drain_chunks(out, false);
    }
    return true;
}

void Pipeline::flush(std::vector<PcmFrame>& out) {
    out.clear();
    if (!impl_->pts_anchored) return;
    impl_->resampled_buf.clear();
    impl_->resampler.flush(impl_->resampled_buf);
    const bool allow_ext = !(impl_->aac && impl_->aac_native_sbr);
    if (!impl_->resampled_buf.empty()) {
        impl_->hf_extender.process(impl_->resampled_buf.data(), impl_->resampled_buf.size() / kTargetChannels, allow_ext,
                                   impl_->opus_is_swb, true, impl_->out_fifo);
    }
    impl_->hf_extender.flush(allow_ext, impl_->opus_is_swb, impl_->out_fifo);
    impl_->drain_chunks(out, true);
}

int Pipeline::output_sample_rate() const { return kTargetRate; }
int Pipeline::output_channels() const { return kTargetChannels; }
int Pipeline::source_sample_rate() const {
    return impl_->resampler.source_rate() > 0 ? impl_->resampler.source_rate() : impl_->aac_rate;
}
int Pipeline::pcm_bits() const { return impl_->pcm_bits; }
int Pipeline::hf_mode() const { return impl_->hf_mode.load(std::memory_order_relaxed); }
double Pipeline::attenuation_db() const { return static_cast<double>(impl_->eff_atten_db.load(std::memory_order_relaxed)); }

}  // namespace omega::audio
