#pragma once

// Тонкая обёртка вокруг 128-битного LFSR-хеша из third_party/lfsr128sum.
// Наружу не протекают SIMD-типы и заголовки библиотеки: вызывающий код
// работает только с 16 байтами и путями к файлам.

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

#include "format.h"

namespace lza {

using ArchiveHash = std::array<std::uint8_t, kArchiveHashSize>;

// 128-битный unkeyed-хеш буфера (алгоритм lfsr128 v5).
[[nodiscard]] ArchiveHash lfsr128_hash(std::span<const std::uint8_t> data);

// Потоково считает хеш первых `length` байт файла.  Возвращает false, если
// файл не открылся, оказался короче `length` или чтение завершилось ошибкой.
[[nodiscard]] bool lfsr128_hash_file_prefix(const std::filesystem::path& path,
                                            std::uint64_t length,
                                            ArchiveHash& hash,
                                            std::string& error);

} // namespace lza
