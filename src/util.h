#pragma once

// Небольшие вспомогательные функции без зависимостей, общие для компрессора,
// слоя архива и инструментов командной строки.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace lza {

// ------------------------------------------------------------ порядок байтов

inline std::uint16_t load_u16(const void* p) noexcept
{
    std::uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline std::uint32_t load_u32(const void* p) noexcept
{
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline std::uint64_t load_u64(const void* p) noexcept
{
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void store_u16(void* p, std::uint16_t v) noexcept { std::memcpy(p, &v, sizeof(v)); }
inline void store_u32(void* p, std::uint32_t v) noexcept { std::memcpy(p, &v, sizeof(v)); }
inline void store_u64(void* p, std::uint64_t v) noexcept { std::memcpy(p, &v, sizeof(v)); }

// Явная сериализация в little-endian.  Windows/x86 — little-endian, но
// независимость формата от хоста ничего не стоит.
inline void append_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

inline void append_u16le(std::vector<std::uint8_t>& out, std::uint16_t v)
{
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}

inline void append_u32le(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    for (unsigned shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

inline void append_u64le(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (unsigned shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

inline std::uint16_t read_u16le(const std::uint8_t*& p, const std::uint8_t* end, bool& ok) noexcept
{
    if (static_cast<std::size_t>(end - p) < 2) {
        ok = false;
        return 0;
    }
    const std::uint16_t v = static_cast<std::uint16_t>(p[0] | (p[1] << 8));
    p += 2;
    return v;
}

inline std::uint32_t read_u32le(const std::uint8_t*& p, const std::uint8_t* end, bool& ok) noexcept
{
    if (static_cast<std::size_t>(end - p) < 4) {
        ok = false;
        return 0;
    }
    const std::uint32_t v = static_cast<std::uint32_t>(p[0]) |
                            (static_cast<std::uint32_t>(p[1]) << 8) |
                            (static_cast<std::uint32_t>(p[2]) << 16) |
                            (static_cast<std::uint32_t>(p[3]) << 24);
    p += 4;
    return v;
}

inline std::uint64_t read_u64le(const std::uint8_t*& p, const std::uint8_t* end, bool& ok) noexcept
{
    if (static_cast<std::size_t>(end - p) < 8) {
        ok = false;
        return 0;
    }
    std::uint64_t v = 0;
    for (unsigned k = 0; k < 8; ++k) {
        v |= static_cast<std::uint64_t>(p[k]) << (8 * k);
    }
    p += 8;
    return v;
}

// ------------------------------------------------------ целые переменной длины (varint)

inline void append_varint(std::vector<std::uint8_t>& out, std::uint64_t value)
{
    while (value >= 0x80) {
        out.push_back(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

inline bool read_varint(const std::uint8_t*& p, const std::uint8_t* end, std::uint64_t& value) noexcept
{
    value = 0;
    for (unsigned byte_index = 0; byte_index < 10; ++byte_index) {
        if (p == end) {
            return false;
        }
        const std::uint8_t byte = *p++;
        const std::uint64_t payload = byte & 0x7F;
        // В десятом байте помещается только один бит 64-битного значения:
        // остальные биты полезной нагрузки означали бы переполнение, которое
        // нельзя молча отбрасывать (иначе повреждённый поток выглядел бы как
        // корректный с другим значением).
        if (byte_index == 9 && payload > 1) {
            return false;
        }
        value |= payload << (byte_index * 7);
        if ((byte & 0x80) == 0) {
            return true;
        }
    }
    return false;
}

// --------------------------------------------------------------------- XXH64

// Потоковый XXH64.  Используется и как контрольная сумма целостности, и как
// дешёвый отпечаток содержимого для инструмента обучения.
class Xxh64 {
public:
    explicit Xxh64(std::uint64_t seed = 0) noexcept { reset(seed); }

    void reset(std::uint64_t seed = 0) noexcept
    {
        seed_ = seed;
        v_[0] = seed + prime1 + prime2;
        v_[1] = seed + prime2;
        v_[2] = seed;
        v_[3] = seed - prime1;
        total_ = 0;
        buffered_ = 0;
    }

    void update(const void* data, std::size_t size) noexcept
    {
        const auto* p = static_cast<const std::uint8_t*>(data);

        if (buffered_ != 0) {
            const std::size_t need = 32 - buffered_;
            const std::size_t take = std::min(size, need);
            std::memcpy(buffer_ + buffered_, p, take);
            buffered_ += take;
            p += take;
            size -= take;
            total_ += take;
            if (buffered_ == 32) {
                consume_stripe(buffer_);
                buffered_ = 0;
            }
        }

        while (size >= 32) {
            consume_stripe(p);
            p += 32;
            size -= 32;
            total_ += 32;
        }

        if (size != 0) {
            std::memcpy(buffer_, p, size);
            buffered_ = size;
            total_ += size;
        }
    }

    [[nodiscard]] std::uint64_t digest() const noexcept
    {
        std::uint64_t h;
        if (total_ >= 32) {
            h = rotl(v_[0], 1) + rotl(v_[1], 7) + rotl(v_[2], 12) + rotl(v_[3], 18);
            h = merge_round(h, v_[0]);
            h = merge_round(h, v_[1]);
            h = merge_round(h, v_[2]);
            h = merge_round(h, v_[3]);
        } else {
            h = seed_ + prime5;
        }
        h += total_;

        const std::uint8_t* p = buffer_;
        std::size_t left = buffered_;
        while (left >= 8) {
            h ^= round(0, load_u64(p));
            h = rotl(h, 27) * prime1 + prime4;
            p += 8;
            left -= 8;
        }
        if (left >= 4) {
            h ^= static_cast<std::uint64_t>(load_u32(p)) * prime1;
            h = rotl(h, 23) * prime2 + prime3;
            p += 4;
            left -= 4;
        }
        while (left != 0) {
            h ^= static_cast<std::uint64_t>(*p++) * prime5;
            h = rotl(h, 11) * prime1;
            --left;
        }

        h ^= h >> 33;
        h *= prime2;
        h ^= h >> 29;
        h *= prime3;
        h ^= h >> 32;
        return h;
    }

private:
    static constexpr std::uint64_t prime1 = 11400714785074694791ULL;
    static constexpr std::uint64_t prime2 = 14029467366897019727ULL;
    static constexpr std::uint64_t prime3 = 1609587929392839161ULL;
    static constexpr std::uint64_t prime4 = 9650029242287828579ULL;
    static constexpr std::uint64_t prime5 = 2870177450012600261ULL;

    static std::uint64_t rotl(std::uint64_t x, int r) noexcept
    {
        return std::rotl(x, r);
    }

    static std::uint64_t round(std::uint64_t acc, std::uint64_t input) noexcept
    {
        acc += input * prime2;
        acc = rotl(acc, 31);
        acc *= prime1;
        return acc;
    }

    static std::uint64_t merge_round(std::uint64_t acc, std::uint64_t val) noexcept
    {
        val = round(0, val);
        acc ^= val;
        acc = acc * prime1 + prime4;
        return acc;
    }

    void consume_stripe(const std::uint8_t* p) noexcept
    {
        v_[0] = round(v_[0], load_u64(p + 0));
        v_[1] = round(v_[1], load_u64(p + 8));
        v_[2] = round(v_[2], load_u64(p + 16));
        v_[3] = round(v_[3], load_u64(p + 24));
    }

    std::uint64_t seed_{0};
    std::uint64_t v_[4]{};
    std::uint64_t total_{0};
    std::uint8_t buffer_[32]{};
    std::size_t buffered_{0};
};

inline std::uint64_t xxh64(const void* data, std::size_t size, std::uint64_t seed = 0) noexcept
{
    Xxh64 h(seed);
    h.update(data, size);
    return h.digest();
}

// --------------------------------------------------------------------- пути

inline std::filesystem::path path_from_utf8(std::string_view text)
{
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
#else
    return std::filesystem::u8path(text.begin(), text.end());
#endif
}

inline std::string path_to_utf8(const std::filesystem::path& path)
{
#if defined(__cpp_lib_char8_t)
    const std::u8string s = path.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
#else
    return path.u8string();
#endif
}

// ASCII-версия символа в верхнем регистре.  Локаль не участвует: имена устройств
// Windows сравниваются именно по ASCII, а полная раскладка тут не нужна.
constexpr char ascii_upper(char ch) noexcept
{
    return ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
}

// Зарезервированное имя устройства Windows (CON, PRN, AUX, NUL, COM1..COM9,
// LPT1..LPT9).  Расширение не спасает: "nul.txt" открывает то же устройство,
// что и "nul", поэтому базой считается часть имени до первой точки.
inline bool is_reserved_windows_name(std::string_view part) noexcept
{
    const std::size_t dot = part.find('.');
    const std::string_view base = part.substr(0, dot == std::string_view::npos
                                                    ? part.size()
                                                    : dot);
    if (base.size() == 3) {
        const char c0 = ascii_upper(base[0]);
        const char c1 = ascii_upper(base[1]);
        const char c2 = ascii_upper(base[2]);
        return (c0 == 'C' && c1 == 'O' && c2 == 'N') ||
               (c0 == 'P' && c1 == 'R' && c2 == 'N') ||
               (c0 == 'A' && c1 == 'U' && c2 == 'X') ||
               (c0 == 'N' && c1 == 'U' && c2 == 'L');
    }
    if (base.size() == 4) {
        const char c0 = ascii_upper(base[0]);
        const char c1 = ascii_upper(base[1]);
        const char c2 = ascii_upper(base[2]);
        const char c3 = base[3];
        if (c3 < '1' || c3 > '9') {
            return false;
        }
        return (c0 == 'C' && c1 == 'O' && c2 == 'M') ||
               (c0 == 'L' && c1 == 'P' && c2 == 'T');
    }
    return false;
}

// Возвращает true, если `name` — безопасное имя члена архива: относительный путь
// без абсолютных компонентов, двоеточий, нулевых байтов и зарезервированных имён
// устройств Windows.  Такое имя при распаковке остаётся внутри каталога
// назначения и не превращается в устройство или альтернативный поток данных.
inline bool is_safe_member_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > 65535) {
        return false;
    }
    // Нулевой байт обрезал бы имя уже на уровне Win32 API, поэтому запись
    // "ok.txt\0.exe" распаковалась бы не туда, куда указывает имя в архиве.
    if (name.find('\0') != std::string_view::npos) {
        return false;
    }
    // Двоеточие открывает и букву диска ("C:evil"), и альтернативный поток
    // данных NTFS ("file.txt:stream"), поэтому запрещено в любой позиции.
    if (name.find(':') != std::string_view::npos) {
        return false;
    }
    if (name.front() == '/' || name.front() == '\\') {
        return false;
    }
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t slash = name.find_first_of("/\\", start);
        const std::size_t end = slash == std::string_view::npos ? name.size() : slash;
        const std::string_view part = name.substr(start, end - start);
        if (part == ".." || part == ".") {
            return false;
        }
        if (!part.empty()) {
            // Win32 молча отбрасывает хвостовые пробелы и точки, поэтому
            // "foo." и "foo " — тот же файл, что и "foo"; такой член архива
            // мог бы перезаписать соседний.
            const char last = part.back();
            if (last == ' ' || last == '.') {
                return false;
            }
            if (is_reserved_windows_name(part)) {
                return false;
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

} // namespace lza
