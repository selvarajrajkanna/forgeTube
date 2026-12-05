#include <zlib.h>

#include <stddef.h>
#include <stdint.h>

#if defined(__linux__) && (defined(__arm__) || defined(__aarch64__))
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#if defined(__ARM_FEATURE_CRC32)
static int hw_crc32_supported(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
#if defined(__linux__)
#if defined(__aarch64__) && defined(HWCAP_CRC32)
    cached = (getauxval(AT_HWCAP) & HWCAP_CRC32) ? 1 : 0;
#elif defined(__arm__) && defined(HWCAP2_CRC32)
    cached = (getauxval(AT_HWCAP2) & HWCAP2_CRC32) ? 1 : 0;
#else
    cached = 0;
#endif
#else
    cached = 0;
#endif
    return cached;
}
#endif

#if defined(__ARM_FEATURE_CRC32) && defined(__ARM_FEATURE_CRYPTO) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
static int hw_pmull_supported(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
#if defined(__linux__)
#if defined(__aarch64__) && defined(HWCAP_PMULL)
    cached = (getauxval(AT_HWCAP) & HWCAP_PMULL) ? 1 : 0;
#elif defined(__arm__) && defined(HWCAP2_PMULL)
    cached = (getauxval(AT_HWCAP2) & HWCAP2_PMULL) ? 1 : 0;
#else
    cached = 0;
#endif
#else
    cached = 0;
#endif
    return cached;
}
#endif

uLong ZEXPORT crc32(uLong crc, const Bytef* buf, uInt len) {
    if (buf == Z_NULL) return 0UL;
#if defined(__ARM_FEATURE_CRC32)
    if (hw_crc32_supported()) {
        uint32_t c = ~(uint32_t)crc;
        size_t n = (size_t)len;
        const uint8_t* p = (const uint8_t*)buf;

#if defined(__aarch64__)
        while (n > 0 && (((uintptr_t)p) & 7u) != 0) {
            c = __crc32b(c, *p++);
            --n;
        }
#if defined(__ARM_FEATURE_CRYPTO) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
        // 3-way parallel CRC32 + PMULL fold (Gopal et al.): hides Cortex-A72's 2-cycle crc32 latency.
        // K1 = x^(8*(1024-8)) mod P = 0xbbf2f6d6, K2 = x^(8*(2048-8)) mod P = 0x7b4aa8b7.
        if (n >= 3072u && hw_pmull_supported()) {
            while (n >= 3072u) {
                uint32_t c0 = c, c1 = 0u, c2 = 0u;
                const uint64_t* w0 = (const uint64_t*)p;
                const uint64_t* w1 = (const uint64_t*)(p + 1024u);
                const uint64_t* w2 = (const uint64_t*)(p + 2048u);
                for (size_t i = 0; i < 128u; i += 2u) {
                    c0 = __crc32d(c0, w0[i]);
                    c1 = __crc32d(c1, w1[i]);
                    c2 = __crc32d(c2, w2[i]);
                    c0 = __crc32d(c0, w0[i + 1u]);
                    c1 = __crc32d(c1, w1[i + 1u]);
                    c2 = __crc32d(c2, w2[i + 1u]);
                }
                const uint64x2_t f0 = vreinterpretq_u64_p128(vmull_p64((poly64_t)c0, (poly64_t)0x7b4aa8b7u));
                const uint64x2_t f1 = vreinterpretq_u64_p128(vmull_p64((poly64_t)c1, (poly64_t)0xbbf2f6d6u));
                const uint64_t fold = vgetq_lane_u64(veorq_u64(f0, f1), 0);
                c = __crc32d(0u, fold) ^ c2;
                p += 3072u;
                n -= 3072u;
            }
        }
#endif
        while (n >= 32) {
            const uint64_t* w = (const uint64_t*)p;
            c = __crc32d(c, w[0]);
            c = __crc32d(c, w[1]);
            c = __crc32d(c, w[2]);
            c = __crc32d(c, w[3]);
            p += 32;
            n -= 32;
        }
        while (n >= 8) {
            c = __crc32d(c, *(const uint64_t*)p);
            p += 8;
            n -= 8;
        }
        if (n >= 4) {
            c = __crc32w(c, *(const uint32_t*)p);
            p += 4;
            n -= 4;
        }
#else
        while (n > 0 && (((uintptr_t)p) & 3u) != 0) {
            c = __crc32b(c, *p++);
            --n;
        }
#if defined(__ARM_FEATURE_CRYPTO) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
        // 3-way parallel CRC32 + PMULL fold (Gopal et al.): hides Cortex-A72's 2-cycle crc32w latency.
        // K1 = x^(8*(1024-8)) mod P = 0xbbf2f6d6, K2 = x^(8*(2048-8)) mod P = 0x7b4aa8b7.
        if (n >= 3072u && hw_pmull_supported()) {
            while (n >= 3072u) {
                uint32_t c0 = c, c1 = 0u, c2 = 0u;
                const uint32_t* w0 = (const uint32_t*)p;
                const uint32_t* w1 = (const uint32_t*)(p + 1024u);
                const uint32_t* w2 = (const uint32_t*)(p + 2048u);
                for (size_t i = 0; i < 256u; i += 2u) {
                    c0 = __crc32w(c0, w0[i]);
                    c1 = __crc32w(c1, w1[i]);
                    c2 = __crc32w(c2, w2[i]);
                    c0 = __crc32w(c0, w0[i + 1u]);
                    c1 = __crc32w(c1, w1[i + 1u]);
                    c2 = __crc32w(c2, w2[i + 1u]);
                }
                const uint64x2_t f0 = vreinterpretq_u64_p128(vmull_p64((poly64_t)c0, (poly64_t)0x7b4aa8b7u));
                const uint64x2_t f1 = vreinterpretq_u64_p128(vmull_p64((poly64_t)c1, (poly64_t)0xbbf2f6d6u));
                const uint64_t fold = vgetq_lane_u64(veorq_u64(f0, f1), 0);
                c = __crc32w(__crc32w(0u, (uint32_t)fold), (uint32_t)(fold >> 32)) ^ c2;
                p += 3072u;
                n -= 3072u;
            }
        }
#endif
        while (n >= 16) {
            const uint32_t* w = (const uint32_t*)p;
            c = __crc32w(c, w[0]);
            c = __crc32w(c, w[1]);
            c = __crc32w(c, w[2]);
            c = __crc32w(c, w[3]);
            p += 16;
            n -= 16;
        }
        while (n >= 4) {
            c = __crc32w(c, *(const uint32_t*)p);
            p += 4;
            n -= 4;
        }
#endif
        while (n > 0) {
            c = __crc32b(c, *p++);
            --n;
        }
        return (uLong)(~c);
    }
#endif
    return crc32_z(crc, buf, len);
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
static inline uint32_t hsum_u32(uint32x4_t x) {
    uint32x2_t p = vadd_u32(vget_low_u32(x), vget_high_u32(x));
    p = vpadd_u32(p, p);
    return vget_lane_u32(p, 0);
}
#endif

uLong ZEXPORT adler32(uLong adler, const Bytef* buf, uInt len) {
    if (buf == Z_NULL) return 1UL;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (len >= 32) {
        static const uint8_t kWLo[8] = {16, 15, 14, 13, 12, 11, 10, 9};
        static const uint8_t kWHi[8] = {8, 7, 6, 5, 4, 3, 2, 1};
        const uint8x8_t w_lo = vld1_u8(kWLo);
        const uint8x8_t w_hi = vld1_u8(kWHi);
        uint32_t s1 = (uint32_t)(adler & 0xffffu);
        uint32_t s2 = (uint32_t)((adler >> 16) & 0xffffu);
        size_t n = (size_t)len;
        const uint8_t* p = (const uint8_t*)buf;

        while (n >= 16) {
            size_t chunk = (n > 5536u) ? 5536u : (n & ~15u);
            size_t m = chunk >> 4;
            uint32x4_t vs1 = vdupq_n_u32(0);
            uint32x4_t vs2 = vdupq_n_u32(0);
            uint32x4_t vcol = vdupq_n_u32(0);
            for (size_t i = 0; i < m; ++i) {
                uint8x16_t v = vld1q_u8(p);
                p += 16;
                vs2 = vaddq_u32(vs2, vs1);
                vs1 = vpadalq_u16(vs1, vpaddlq_u8(v));
                uint16x8_t prod = vmull_u8(vget_low_u8(v), w_lo);
                prod = vmlal_u8(prod, vget_high_u8(v), w_hi);
                vcol = vpadalq_u16(vcol, prod);
            }
            s2 += s1 * (uint32_t)(16u * m) + 16u * hsum_u32(vs2) + hsum_u32(vcol);
            s1 += hsum_u32(vs1);
            s1 %= 65521u;
            s2 %= 65521u;
            n -= chunk;
        }
        while (n > 0) {
            s1 += *p++;
            s2 += s1;
            --n;
        }
        s1 %= 65521u;
        s2 %= 65521u;
        return (uLong)((s2 << 16) | s1);
    }
#endif
    return adler32_z(adler, buf, len);
}
