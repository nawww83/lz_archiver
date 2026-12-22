// Реализации на AVX2.  Эта единица трансляции собирается с включённым AVX2
// и вызывается только после того, как simd::has_avx2() вернёт true.

#include "simd.h"

#include <immintrin.h>
#include <cstring>

namespace lza::simd {
namespace {

inline std::size_t first_differing_bit(std::uint32_t mask) noexcept
{
#if defined(_MSC_VER)
    unsigned long index = 0;
    _BitScanForward(&index, mask);
    return static_cast<std::size_t>(index);
#else
    return static_cast<std::size_t>(__builtin_ctz(mask));
#endif
}

inline void copy_bytes_small(std::uint8_t* dst, const std::uint8_t* src,
                             std::size_t length) noexcept
{
    if (length >= 8) {
        std::uint64_t v;
        std::memcpy(&v, src, 8);
        std::memcpy(dst, &v, 8);
        src += 8;
        dst += 8;
        length -= 8;
    }
    if (length >= 4) {
        std::uint32_t v;
        std::memcpy(&v, src, 4);
        std::memcpy(dst, &v, 4);
        src += 4;
        dst += 4;
        length -= 4;
    }
    while (length-- != 0) {
        *dst++ = *src++;
    }
}

inline void copy_small_distance(std::uint8_t* dst, const std::uint8_t* src,
                                std::size_t distance, std::size_t length,
                                std::size_t limit) noexcept
{
    if (length < 16) {
        while (length-- != 0) {
            *dst++ = *src++;
        }
        return;
    }
    std::uint8_t pat[16];
    for (std::size_t k = 0; k < distance; ++k) {
        pat[k] = src[k];
    }
    for (std::size_t k = distance; k < 16; ++k) {
        pat[k] = pat[k - distance];
    }
    std::uint64_t words[8];
    for (std::size_t r = 0; r < distance; ++r) {
        std::memcpy(&words[r], pat + r, 8);
    }
    const std::size_t step = 8 % distance;
    std::size_t phase = 0;
    while (length >= 8) {
        std::memcpy(dst, &words[phase], 8);
        dst += 8;
        length -= 8;
        limit -= 8;
        phase += step;
        if (phase >= distance) {
            phase -= distance;
        }
    }
    if (length == 0) {
        return;
    }
    if (limit >= 8) {
        std::memcpy(dst, &words[phase], 8);
        return;
    }
    while (length-- != 0) {
        *dst++ = pat[phase];
        if (++phase == distance) {
            phase = 0;
        }
    }
}

} // namespace

std::size_t match_len_avx2(const std::uint8_t* a,
                           const std::uint8_t* b,
                           std::size_t max) noexcept
{
    std::size_t i = 0;
    while (i + 32 <= max) {
        const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
        const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
        const __m256i eq = _mm256_cmpeq_epi8(va, vb);
        const std::uint32_t mask = static_cast<std::uint32_t>(
            _mm256_movemask_epi8(eq));
        if (mask != 0xFFFFFFFFu) {
            return i + first_differing_bit(~mask);
        }
        i += 32;
    }
    while (i < max && a[i] == b[i]) {
        ++i;
    }
    return i;
}

void copy_match_overcopy_avx2(std::uint8_t* dst, std::size_t distance,
                              std::size_t length, std::size_t limit) noexcept
{
    if (length == 0 || distance == 0) {
        return;
    }
    if (distance == 1) {
        std::memset(dst, dst[-1], length);
        return;
    }
    const std::uint8_t* src = dst - distance;
    if (distance < 8) {
        copy_small_distance(dst, src, distance, length, limit);
        return;
    }
    if (distance >= 32) {
        while (length >= 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
            src += 32;
            dst += 32;
            length -= 32;
            limit -= 32;
        }
        if (length == 0) {
            return;
        }
        if (limit >= 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
            return;
        }
    } else if (distance >= 16) {
        while (length >= 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v);
            src += 16;
            dst += 16;
            length -= 16;
            limit -= 16;
        }
        if (length == 0) {
            return;
        }
        if (limit >= 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v);
            return;
        }
    } else {
        while (length >= 8) {
            std::uint64_t v;
            std::memcpy(&v, src, 8);
            std::memcpy(dst, &v, 8);
            src += 8;
            dst += 8;
            length -= 8;
            limit -= 8;
        }
        if (length == 0) {
            return;
        }
        if (limit >= 8) {
            std::uint64_t v;
            std::memcpy(&v, src, 8);
            std::memcpy(dst, &v, 8);
            return;
        }
    }
    copy_bytes_small(dst, src, length);
}

void copy_match_avx2(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept
{
    copy_match_overcopy_avx2(dst, distance, length, length);
}

} // namespace lza::simd
