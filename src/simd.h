#pragma once

// Точки входа SIMD, используемые LZ-парсером и копировщиком совпадений.
//
// Все функции безопасно вызывать на любом x86-64 CPU: реализации AVX2
// находятся в отдельной единице трансляции, собранной с включённым AVX2, и
// достигаются только после проверки CPUID во время выполнения.  Скалярный
// путь доступен всегда.

#include <cstddef>
#include <cstdint>

namespace lza::simd {

// Истина, когда работающий CPU (и ОС) поддерживает AVX2.
[[nodiscard]] bool has_avx2() noexcept;

// Читаемое имя выбранной реализации подсчёта длины совпадения.
[[nodiscard]] const char* backend_name() noexcept;

// Длина общего префикса `a` и `b`, не более `max` байт.
// Оба буфера должны содержать не менее `max` читаемых байт.
[[nodiscard]] std::size_t match_len(const std::uint8_t* a,
                                    const std::uint8_t* b,
                                    std::size_t max) noexcept;

// Копирует `length` байт из `dst - distance` в `dst`, допуская перекрытие.
void copy_match(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept;

// Реализации, экспортируемые simd_avx2.cpp (собраны с включённым AVX2).
std::size_t match_len_avx2(const std::uint8_t* a,
                           const std::uint8_t* b,
                           std::size_t max) noexcept;
void copy_match_avx2(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept;

} // namespace lza::simd
