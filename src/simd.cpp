#include "simd.h"

#include <cstring>

#if defined(LZA_HAVE_AVX2) && defined(_MSC_VER)
#  include <immintrin.h>
#  include <intrin.h>
#endif

namespace lza::simd {
namespace {

std::size_t match_len_scalar(const std::uint8_t* a,
                             const std::uint8_t* b,
                             std::size_t max) noexcept
{
    std::size_t i = 0;
    while (i + 8 <= max) {
        std::uint64_t x;
        std::uint64_t y;
        std::memcpy(&x, a + i, 8);
        std::memcpy(&y, b + i, 8);
        if (x != y) {
            break;
        }
        i += 8;
    }
    while (i < max && a[i] == b[i]) {
        ++i;
    }
    return i;
}

void copy_match_scalar(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept
{
    if (length == 0 || distance == 0) {
        return;
    }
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
}

using MatchLenFn = std::size_t (*)(const std::uint8_t*, const std::uint8_t*, std::size_t) noexcept;
using CopyMatchFn = void (*)(std::uint8_t*, std::size_t, std::size_t) noexcept;

#if defined(LZA_HAVE_AVX2)
bool detect_avx2() noexcept
{
#if defined(_MSC_VER)
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }
    __cpuid(regs, 1);
    const bool osxsave = (regs[2] & (1 << 27)) != 0;
    const bool avx = (regs[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) {
        return false;
    }
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6) != 0x6) {
        return false;
    }
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0;
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
#else
    return false;
#endif
}
#endif

struct Backend {
    MatchLenFn match_len = &match_len_scalar;
    CopyMatchFn copy_match = &copy_match_scalar;
    const char* name = "scalar";
    bool avx2 = false;
};

const Backend& backend() noexcept
{
    static const Backend value = [] {
        Backend b;
#if defined(LZA_HAVE_AVX2)
        if (detect_avx2()) {
            b.match_len = &match_len_avx2;
            b.copy_match = &copy_match_avx2;
            b.name = "AVX2";
            b.avx2 = true;
        }
#endif
        return b;
    }();
    return value;
}

} // namespace

bool has_avx2() noexcept { return backend().avx2; }

const char* backend_name() noexcept { return backend().name; }

std::size_t match_len(const std::uint8_t* a, const std::uint8_t* b, std::size_t max) noexcept
{
    return backend().match_len(a, b, max);
}

void copy_match(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept
{
    backend().copy_match(dst, distance, length);
}

} // namespace lza::simd
