// Прямые тесты библиотеки rs_vec.
//
// rs_vec.hpp использует intrinsics AVX2, поэтому эта единица трансляции
// собирается с -mavx2 (как src/redundancy_avx2.cpp).  Здесь нет ни глобальных,
// ни статических объектов с нетривиальным конструктором: всё, что содержит
// AVX2-инструкции, находится в функциях, а они вызываются из main() только
// после проверки simd::has_avx2().  Иначе статическая инициализация до main()
// могла бы выполнить AVX2 на CPU, который его не поддерживает.
//
// Сам заголовок в основную библиотеку включается лишь из redundancy_avx2.cpp,
// так что тест остаётся единственным местом прямых проверок класса, без
// обёртки lza::rs::kernel.

#include "rs_vec/rs_vec.hpp"

#include "test_check.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lza::test {
namespace {

// Детерминированная нагрузка: повторяемость важнее энтропии, декодер должен
// вернуть ровно эти байты.
std::vector<std::uint8_t> pattern_bytes(std::size_t size)
{
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>((i * 37u + (i >> 8) * 11u) & 0xFFu);
    }
    return data;
}

// Порча ровно `errors` срезов в каждой из 32 дорожек пачки: каждое кодовое
// слово получает ровно t ошибок — граница радиуса декодирования.
void damage_lanes(std::uint8_t* coded, std::size_t n, int errors)
{
    for (int e = 0; e < errors; ++e) {
        const std::size_t step = static_cast<std::size_t>(e * 3 + 1);
        if (step >= n) {
            continue;
        }
        for (int lane = 0; lane < 32; ++lane) {
            const std::uint8_t delta = static_cast<std::uint8_t>(
                (0x5Au ^ static_cast<unsigned>(lane * 7 + e * 13)) | 1u);
            coded[step * 32 + static_cast<std::size_t>(lane)] ^= delta;
        }
    }
}

// То же, но половина ошибок лежит в конце слова, то есть в срезах чётности:
// они защищены наравне с данными и тоже обязаны исправляться.
void damage_ends(std::uint8_t* coded, std::size_t n, int errors)
{
    for (int e = 0; e < errors; ++e) {
        const std::size_t half = static_cast<std::size_t>(e / 2);
        const std::size_t step = (e % 2 == 0) ? half : n - 1 - half;
        for (int lane = 0; lane < 32; ++lane) {
            const std::uint8_t delta = static_cast<std::uint8_t>(
                (0xA5u ^ static_cast<unsigned>(lane * 5 + e * 11)) | 1u);
            coded[step * 32 + static_cast<std::size_t>(lane)] ^= delta;
        }
    }
}

// Исправление ровно t ошибок в каждой дорожке одной пачки на уровне движка.
// Длина слова берётся максимальной (255), чтобы заодно проверить границу
// периода поля.
template <int T>
void check_batch()
{
    constexpr std::size_t k = 255 - 2 * static_cast<std::size_t>(T);
    constexpr std::size_t n = k + 2 * static_cast<std::size_t>(T);

    rs_gf256::ReedSolomonGF256Batch<T> engine;
    const std::vector<std::uint8_t> plain = pattern_bytes(k * 32);
    std::vector<std::uint8_t> coded(n * 32, 0);
    engine.encode_stream(plain.data(), k, coded.data());
    const std::vector<std::uint8_t> original = coded;

    damage_lanes(coded.data(), n, T);

    const std::string tag = "rs_vec: batch t = " + std::to_string(T);
    check(engine.decode_stream(coded.data(), n),
          (tag + ": t errors in all 32 lanes are corrected").c_str());
    check(coded == original,
          (tag + ": corrected bytes match the codeword").c_str());

    // Тот же радиус, но половина ошибок — в срезах чётности.
    std::vector<std::uint8_t> mixed = original;
    damage_ends(mixed.data(), n, T);
    check(engine.decode_stream(mixed.data(), n),
          (tag + ": errors in the parity slices are corrected").c_str());
    check(mixed == original,
          (tag + ": parity corrections restore the whole codeword").c_str());
}

// То же через обёртку потока: заголовок и CRC тоже лежат под защитой, поэтому
// ошибки в них исправляются вместе с данными.
template <int T>
void check_stream_codec()
{
    constexpr std::size_t k = 191;
    constexpr std::size_t n = k + 2 * static_cast<std::size_t>(T);
    using Codec = rs_gf256::RSStreamCodec<T, k, true>;

    Codec codec;
    const std::vector<std::uint8_t> input = pattern_bytes(k * 32 - Codec::HEADER_LEN);
    std::vector<std::uint8_t> encoded = codec.encode(input);

    const std::string tag = "rs_vec: stream t = " + std::to_string(T);
    check(encoded.size() == n * 32, (tag + ": one codeword batch is produced").c_str());
    if (encoded.size() != n * 32) {
        return;
    }

    damage_lanes(encoded.data(), n, T);

    std::vector<std::uint8_t> decoded;
    check(codec.decode(encoded, decoded), (tag + ": t errors are corrected").c_str());
    check(decoded == input, (tag + ": decoded payload matches the input").c_str());

    // Ошибки в срезах чётности тоже должны исправляться, иначе CRC не сойдётся.
    std::vector<std::uint8_t> encoded2 = codec.encode(input);
    damage_ends(encoded2.data(), n, T);
    std::vector<std::uint8_t> decoded2;
    check(codec.decode(encoded2, decoded2),
          (tag + ": errors in the parity slices are corrected").c_str());
    check(decoded2 == input, (tag + ": parity corrections keep the payload").c_str());
}

} // namespace

void run_rs_vec_tests()
{
    // 1. Локаторы ошибок в GF(2^8) имеют период 255, поэтому слово длиннее
    //    255 байт дало бы ложные позиции p + 255.  Метод обязан отказать, не
    //    трогая буфер.
    {
        rs_gf256::ReedSolomonGF256Batch<5> engine;
        std::vector<std::uint8_t> buffer = pattern_bytes(256 * 32);
        const std::vector<std::uint8_t> untouched = buffer;

        check(!engine.decode_stream(buffer.data(), 256),
              "rs_vec: decode_stream refuses n = 256");
        check(buffer == untouched, "rs_vec: a refused block is left untouched");
        check(!engine.decode_stream(buffer.data(), 0),
              "rs_vec: decode_stream refuses n = 0");

        const std::array<std::uint8_t, 10> syndromes{};
        check(!engine.correct_single_block(buffer.data(), 256, 0, syndromes),
              "rs_vec: correct_single_block refuses n = 256");
    }

    // 2. Максимум исправляемых ошибок во всех 32 дорожках.
    check_batch<5>();
    check_batch<8>();
    check_batch<16>();
    check_batch<32>();

    // 3. То же через RSStreamCodec: полезная нагрузка, заголовок и CRC.
    check_stream_codec<5>();
    check_stream_codec<8>();
    check_stream_codec<16>();
    check_stream_codec<32>();
}

} // namespace lza::test
