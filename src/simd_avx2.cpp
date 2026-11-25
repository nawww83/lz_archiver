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

void copy_match_avx2(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept
{
    if (length == 0 || distance == 0) {
        return;
    }
    if (distance < 32) {
        // Малые расстояния перекрываются внутри 32-байтного регистра: здесь
        // используется скалярный путь по 8 байт/байтам (distance == 1
        // превращается в memset).
        if (distance == 1) {
            std::memset(dst, dst[-1], length);
            return;
        }
        const std::uint8_t* src = dst - distance;
        if (distance >= 8) {
            while (length >= 8) {
                std::uint64_t v;
                std::memcpy(&v, src, 8);
                std::memcpy(dst, &v, 8);
                src += 8;
                dst += 8;
                length -= 8;
            }
        }
        while (length-- != 0) {
            *dst++ = *src++;
        }
        return;
    }

    const std::uint8_t* src = dst - distance;
    while (length >= 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
        src += 32;
        dst += 32;
        length -= 32;
    }
    while (length >= 8) {
        std::uint64_t v;
        std::memcpy(&v, src, 8);
        std::memcpy(dst, &v, 8);
        src += 8;
        dst += 8;
        length -= 8;
    }
    while (length-- != 0) {
        *dst++ = *src++;
    }
}

} // namespace lza::simd
