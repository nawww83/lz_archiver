// Ядро Рида–Соломона на AVX2.  Это единственный модуль компиляции, который
// включает `rs_vec.hpp` (и потому единственный, где для него генерируются
// инструкции AVX2); он собирается с -mavx2 и вызывается только после
// simd::has_avx2().
//
// Библиотека кодирует по 32 перемежённых кодовых слова на пачку: пачка — это k
// срезов по 32 байта полезной нагрузки и следом 2t срезов чётности.  Внутри
// одной пачки сплошной пакет повреждений длиной L задевает ceil((L + 31) / 32)
// среза, то есть не больше стольких байт каждого кодового слова — отсюда запас
// 32·t байт на пачку.  Но библиотека ничего не знает о том, как пачки лежат на
// диске: раскладка кадра полосами по 32 байта (redundancy.cpp) растягивает дыру
// на все пачки сразу, поэтому суммарный запас кадра — 32·m·t байт.

#include "rs_kernel.h"

#include "rs_vec/rs_vec.hpp"

#include <array>

namespace lza::rs::kernel {
namespace {

template <int T, std::size_t K>
constexpr std::size_t batch_plain_bytes() noexcept
{
    return K * 32;
}

template <int T, std::size_t K>
constexpr std::size_t batch_coded_bytes() noexcept
{
    return (K + 2 * T) * 32;
}

template <int T, std::size_t K>
bool encode_impl(const std::uint8_t* plain,
                 std::size_t size,
                 std::vector<std::uint8_t>& out)
{
    constexpr std::size_t plain_bytes = batch_plain_bytes<T, K>();
    constexpr std::size_t coded_bytes = batch_coded_bytes<T, K>();
    if (size == 0 || size % plain_bytes != 0) {
        return false;
    }
    const std::size_t batches = size / plain_bytes;
    out.resize(batches * coded_bytes);
    rs_gf256::ReedSolomonGF256Batch<T> engine;
    for (std::size_t b = 0; b < batches; ++b) {
        engine.encode_stream(plain + b * plain_bytes, K, out.data() + b * coded_bytes);
    }
    return true;
}

template <int T, std::size_t K>
bool decode_impl(std::uint8_t* buffer, std::size_t size, std::uint64_t& repaired_batches)
{
    constexpr std::size_t coded_bytes = batch_coded_bytes<T, K>();
    constexpr std::size_t slices = K + 2 * T;
    if (size == 0 || size % coded_bytes != 0) {
        return false;
    }
    rs_gf256::ReedSolomonGF256Batch<T> engine;
    std::array<std::array<std::uint8_t, 2 * T>, 32> syndromes;
    const std::size_t batches = size / coded_bytes;
    bool ok = true;
    for (std::size_t b = 0; b < batches; ++b) {
        std::uint8_t* batch = buffer + b * coded_bytes;
        const std::uint32_t mask = engine.compute_syndromes(batch, slices, syndromes);
        if (mask == 0) {
            continue;
        }
        ++repaired_batches;
        for (int lane = 0; lane < 32; ++lane) {
            if ((mask & (1u << lane)) == 0) {
                continue;
            }
            if (!engine.correct_single_block(batch, slices, lane, syndromes[lane])) {
                // Повреждение вне радиуса: кадр потерян, но остальные дорожки
                // всё равно исправляются, чтобы ошибка была одна.
                ok = false;
            }
        }
    }
    return ok;
}

} // namespace

bool available() noexcept
{
    return true;
}

bool encode(std::uint8_t t,
            std::uint8_t k,
            const std::uint8_t* plain,
            std::size_t size,
            std::vector<std::uint8_t>& out)
{
    // Пары повторяют redundancy_spec() из format.h.
    if (t == 5 && k == 214) return encode_impl<5, 214>(plain, size, out);
    if (t == 8 && k == 208) return encode_impl<8, 208>(plain, size, out);
    if (t == 16 && k == 208) return encode_impl<16, 208>(plain, size, out);
    if (t == 32 && k == 176) return encode_impl<32, 176>(plain, size, out);
    return false;
}

bool decode(std::uint8_t t,
            std::uint8_t k,
            std::uint8_t* buffer,
            std::size_t size,
            std::uint64_t& repaired_batches)
{
    repaired_batches = 0;
    if (t == 5 && k == 214) return decode_impl<5, 214>(buffer, size, repaired_batches);
    if (t == 8 && k == 208) return decode_impl<8, 208>(buffer, size, repaired_batches);
    if (t == 16 && k == 208) return decode_impl<16, 208>(buffer, size, repaired_batches);
    if (t == 32 && k == 176) return decode_impl<32, 176>(buffer, size, repaired_batches);
    return false;
}

} // namespace lza::rs::kernel
