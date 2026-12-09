#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace omega::media {

// Checked & saturating integer helpers (zero signed-overflow UB, safe on both 32-bit and 64-bit ARM).
inline bool checked_add_u64(uint64_t a, uint64_t b, uint64_t& out) {
    if (b > std::numeric_limits<uint64_t>::max() - a) return false;
    out = a + b;
    return true;
}

inline int64_t saturating_add_i64(int64_t a, int64_t b) {
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) return std::numeric_limits<int64_t>::max();
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) return std::numeric_limits<int64_t>::min();
    return a + b;
}

inline int64_t saturating_sub_i64(int64_t a, int64_t b) {
    if (b < 0 && a > std::numeric_limits<int64_t>::max() + b) return std::numeric_limits<int64_t>::max();
    if (b > 0 && a < std::numeric_limits<int64_t>::min() + b) return std::numeric_limits<int64_t>::min();
    return a - b;
}

// Exact overflow-safe (a * b) / c for unsigned 64-bit integers without __int128 (unavailable on 32-bit ARM).
// Saturates to UINT64_MAX if the quotient does not fit in uint64_t.
inline uint64_t mul_div_u64(uint64_t a, uint64_t b, uint64_t c) {
    if (c == 0 || a == 0 || b == 0) return 0;
    if (b == c) return a;
    if (a == c) return b;
    // Fast path when a * b fits in 64 bits.
    if (a <= std::numeric_limits<uint64_t>::max() / b) {
        return (a * b) / c;
    }
    // 64x64 -> 128-bit product (hi, lo) via four 32x32 multiplies.
    const uint64_t a_lo = static_cast<uint32_t>(a);
    const uint64_t a_hi = a >> 32;
    const uint64_t b_lo = static_cast<uint32_t>(b);
    const uint64_t b_hi = b >> 32;
    const uint64_t p0 = a_lo * b_lo;
    const uint64_t p1 = a_lo * b_hi;
    const uint64_t p2 = a_hi * b_lo;
    const uint64_t p3 = a_hi * b_hi;
    const uint64_t mid = (p0 >> 32) + static_cast<uint32_t>(p1) + static_cast<uint32_t>(p2);
    const uint64_t lo = (p0 & 0xFFFFFFFFull) | (mid << 32);
    const uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    if (hi >= c) return std::numeric_limits<uint64_t>::max();  // quotient overflows uint64_t

    // Binary long division of (hi, lo) by c (only runs on extreme timestamps/timescales).
    uint64_t rem = hi;
    uint64_t q = 0;
    for (int i = 63; i >= 0; --i) {
        const uint64_t bit = (lo >> i) & 1ull;
        const bool carry = (rem >> 63) != 0;
        rem = (rem << 1) | bit;
        if (carry || rem >= c) {
            rem -= c;
            q |= (1ull << i);
        }
    }
    return q;
}

inline int64_t mul_div_i64(int64_t a, uint64_t b, uint64_t c) {
    if (c == 0 || a == 0 || b == 0) return 0;
    if (b == c) return a;
    const bool neg = a < 0;
    const uint64_t mag = neg ? (static_cast<uint64_t>(-(a + 1)) + 1ull) : static_cast<uint64_t>(a);
    const uint64_t res = mul_div_u64(mag, b, c);
    constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (neg) {
        if (res >= kMaxPos + 1ull) return std::numeric_limits<int64_t>::min();
        return -static_cast<int64_t>(res);
    }
    return res >= kMaxPos ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(res);
}

// UB-free float-to-unsigned conversion (rejects NaN, Inf, negative, and out-of-range values).
inline uint16_t safe_float_to_u16(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0;
    if (v >= static_cast<double>(std::numeric_limits<uint16_t>::max())) return std::numeric_limits<uint16_t>::max();
    return static_cast<uint16_t>(v);
}

inline uint32_t safe_float_to_u32(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0;
    if (v >= static_cast<double>(std::numeric_limits<uint32_t>::max())) return std::numeric_limits<uint32_t>::max();
    return static_cast<uint32_t>(v);
}

// Bounds-checked big-endian reader over a non-owning std::span<const uint8_t>.
class ByteReader {
public:
    explicit ByteReader(std::span<const uint8_t> data = {}) : data_(data) {}
    ByteReader(const uint8_t* ptr, size_t len) : data_(ptr, len) {}

    size_t left() const { return data_.size() - pos_; }
    size_t pos() const { return pos_; }
    bool has(size_t n) const { return left() >= n; }
    std::span<const uint8_t> remaining() const { return data_.subspan(pos_); }

    bool skip(size_t n) {
        if (n > left()) {
            pos_ = data_.size();
            return false;
        }
        pos_ += n;
        return true;
    }

    bool subspan(size_t n, std::span<const uint8_t>& out) {
        if (n > left()) return false;
        out = data_.subspan(pos_, n);
        pos_ += n;
        return true;
    }

    bool read_u8(uint8_t& out) {
        if (!has(1)) return false;
        out = data_[pos_++];
        return true;
    }

    bool read_u16(uint16_t& out) {
        if (!has(2)) return false;
        uint16_t raw;
        std::memcpy(&raw, data_.data() + pos_, 2);
        pos_ += 2;
        out = __builtin_bswap16(raw);
        return true;
    }

    bool read_u32(uint32_t& out) {
        if (!has(4)) return false;
        uint32_t raw;
        std::memcpy(&raw, data_.data() + pos_, 4);
        pos_ += 4;
        out = __builtin_bswap32(raw);
        return true;
    }

    bool read_u64(uint64_t& out) {
        uint32_t hi = 0, lo = 0;
        if (!read_u32(hi) || !read_u32(lo)) return false;
        out = (static_cast<uint64_t>(hi) << 32) | lo;
        return true;
    }

    // Convenience getters returning 0 on truncation (safe when callers pre-check has()).
    uint8_t u8() {
        uint8_t v = 0;
        read_u8(v);
        return v;
    }
    uint16_t u16() {
        uint16_t v = 0;
        if (read_u16(v)) return v;
        return static_cast<uint16_t>(u8() << 8);
    }
    uint32_t u32() {
        uint32_t v = 0;
        if (read_u32(v)) return v;
        while (has(1)) v = (v << 8) | data_[pos_++];
        return v;
    }
    uint64_t u64() {
        uint64_t hi = u32();
        return (hi << 32) | u32();
    }

    // EBML variable-length integer; IDs keep their marker bits (max 4 bytes), sizes strip them (max 8 bytes).
    bool read_ebml_vint(uint64_t& v, bool keep_marker, bool* unknown = nullptr) {
        if (!has(1)) return false;
        const uint8_t first = data_[pos_];
        if (first == 0) return false;
        const int len = std::countl_zero(first) + 1;
        if (keep_marker && len > 4) return false;
        if (!has(static_cast<size_t>(len))) return false;
        v = keep_marker ? first : static_cast<uint64_t>(first & (0xFFu >> len));
        for (int i = 1; i < len; ++i) v = (v << 8) | data_[pos_ + static_cast<size_t>(i)];
        if (unknown) *unknown = !keep_marker && v == ((1ull << (7 * len)) - 1ull);
        pos_ += static_cast<size_t>(len);
        return true;
    }

private:
    std::span<const uint8_t> data_;
    size_t pos_ = 0;
};

}  // namespace omega::media
