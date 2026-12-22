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

// Вариант для декодера: `limit` — сколько байт можно записать начиная с `dst`.
// Допускается записать больше `length` (в пределах `limit`): лишние байты
// будут перезаписаны последующими токенами, зато хвост копируется одним
// широким словом без побайтового цикла.  При `limit == length` поведение
// совпадает с copy_match().
using CopyMatchFn = void (*)(std::uint8_t* dst, std::size_t distance,
                             std::size_t length) noexcept;
using CopyMatchOvercopyFn = void (*)(std::uint8_t* dst, std::size_t distance,
                                     std::size_t length, std::size_t limit) noexcept;

// Возвращают указатель на выбранную реализацию, чтобы декодер мог
// задиспетчеризовать её один раз, а не на каждый матч.
[[nodiscard]] CopyMatchFn copy_match_fn() noexcept;
[[nodiscard]] CopyMatchOvercopyFn copy_match_overcopy_fn() noexcept;

void copy_match_overcopy(std::uint8_t* dst, std::size_t distance,
                         std::size_t length, std::size_t limit) noexcept;

// Реализации, экспортируемые simd_avx2.cpp (собраны с включённым AVX2).
std::size_t match_len_avx2(const std::uint8_t* a,
                           const std::uint8_t* b,
                           std::size_t max) noexcept;
void copy_match_avx2(std::uint8_t* dst, std::size_t distance, std::size_t length) noexcept;
void copy_match_overcopy_avx2(std::uint8_t* dst, std::size_t distance,
                              std::size_t length, std::size_t limit) noexcept;

} // namespace lza::simd
