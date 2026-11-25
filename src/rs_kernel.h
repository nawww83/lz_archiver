#pragma once

// Приватный мост между не зависящей от ISA бухгалтерией восстановления и ядром
// Рида–Соломона на AVX2.  Этот заголовок включают только `redundancy.cpp` и
// `redundancy_avx2.cpp`: модуль компиляции ядра собирается с -mavx2 и не должен
// вызываться на процессоре без AVX2.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lza::rs::kernel {

// Истина, когда ядро AVX2 вообще есть в сборке, то есть компилируется.
// Можно ли его запускать, решает simd::has_avx2().
[[nodiscard]] bool available() noexcept;

// Кодирует `size` байт полезной нагрузки в 32 перемежённых кодовых слова.
// `size` должен быть ненулевым кратным k*32; `out` получает
// (size / (k*32)) * (k + 2t) * 32 байт.  Ложь означает неподдерживаемую пару
// (t, k) или размер не по границе пачки.
[[nodiscard]] bool encode(std::uint8_t t,
                          std::uint8_t k,
                          const std::uint8_t* plain,
                          std::size_t size,
                          std::vector<std::uint8_t>& out);

// Исправляет `buffer` на месте.  `size` должен быть ненулевым кратным
// (k + 2t)*32.  `repaired_batches` считает пачки с ненулевыми синдромами.
// Ложь означает, что хотя бы одно кодовое слово лежит за радиусом декодирования.
[[nodiscard]] bool decode(std::uint8_t t,
                          std::uint8_t k,
                          std::uint8_t* buffer,
                          std::size_t size,
                          std::uint64_t& repaired_batches);

} // namespace lza::rs::kernel
