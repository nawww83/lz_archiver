#pragma once

// Энтропийная стадия: каждый байтовый поток, созданный LZ-парсером,
// кодируется независимо.  Выбор между каноническим Huffman (из соседнего
// проекта `huffman`) и побайтовым rANS (из соседнего проекта `rans_cpp`)
// делается для каждого потока небольшой моделью стоимости.  Модель
// калибруется командой `lzatool train`; см. tuned_model.hpp.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "format.h"

namespace lza {

struct EncodedStream {
    EntropyCodec codec = EntropyCodec::Store;
    std::uint8_t rans_mode = 0;
    std::uint32_t raw_size = 0;
    std::vector<std::uint8_t> data; // данные или копия при codec == Store
};

struct StreamEstimate {
    std::uint64_t huffman_bytes = 0;
    std::uint64_t rans_bytes = 0;
    std::uint64_t store_bytes = 0;
    EntropyCodec chosen = EntropyCodec::Store;
    std::uint8_t rans_mode = 0;
    std::uint32_t symbols = 0;
    double entropy_bits = 0.0;
};

// Оценивает стоимость всех пригодных кодеков для `data`.
[[nodiscard]] StreamEstimate estimate_stream(std::span<const std::uint8_t> data,
                                             Level level,
                                             CodecPolicy policy);

// Кодирует один поток, применяя эвристику и откатываясь к Store, если
// кодирование увеличило бы поток.
[[nodiscard]] EncodedStream encode_stream(std::span<const std::uint8_t> data,
                                          Level level,
                                          CodecPolicy policy);

// Обратная к encode_stream().  Возвращает false, если данные повреждены.
[[nodiscard]] bool decode_stream(const EncodedStream& stream,
                                 std::vector<std::uint8_t>& out,
                                 std::string& error);

[[nodiscard]] std::uint8_t rans_mode_for(Level level) noexcept;
[[nodiscard]] const char* rans_mode_name(std::uint8_t mode) noexcept;

} // namespace lza
