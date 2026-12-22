#pragma once

// Общие перечисления и имена для формата на диске и API.
//
// Формат архива намеренно прост: заголовок, последовательность записей о
// файлах и независимо сжатые блоки.  Каждый блок самоописываем, поэтому
// повреждённый или обрезанный архив можно диагностировать, не угадывая, где
// начинается следующий блок.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lza {

inline constexpr char kArchiveMagic[8] = {'L', 'Z', 'A', 'R', 'C', 'H', '1', 0};
inline constexpr char kBufferMagic[8] = {'L', 'Z', 'B', 'U', 'F', 'F', '1', 0};
// Контейнер восстановления всего файла: обычный архив, обёрнутый в кадры
// чётности Рида–Соломона.  Магия лежит в первом (и в последнем) 512-байтном
// блоке файла, вне защищённых данных, чтобы читатель мог опознать обёртку
// раньше, чем узнает что-либо о лежащем внутри архиве.
inline constexpr char kRecoveryMagic[8] = {'L', 'Z', 'A', 'R', 'S', '1', 0};

// Версия 2 добавила solid-элементы: несколько мелких файлов делят один блок LZ.
// Версия 3 добавила дубликаты: файл, совпадающий с более ранним, хранит
// ссылку вместо второй копии.  Версия 4 добавила в конец файлового архива
// 128-битный хеш LFSR всего архива; версия 5 — упакованные биты расстояний
// (флаг в поле резерва заголовка блока).  Буферный API перешёл на версию 4
// по той же причине.  Старые архивы без флага по-прежнему читаются.
inline constexpr std::uint8_t kArchiveFormatVersion = 5;
inline constexpr std::uint8_t kBufferFormatVersion = 4;
inline constexpr std::uint8_t kOldestFormatVersion = 1;
inline constexpr std::uint8_t kArchiveHashVersion = 4;
inline constexpr std::size_t kArchiveHashSize = 16;

// Флаги записи о файле (байт 2 заголовка файла).
inline constexpr std::uint8_t kMemberFlagDirectory = 0x01;
// Байты элемента — срез блока, принадлежащего ближайшей предыдущей записи с
// kMemberFlagSolidOwner; slice_offset задаёт начало среза.
inline constexpr std::uint8_t kMemberFlagSolidMember = 0x02;
// Единственный блок элемента несёт также байты идущих за ним solid-элементов,
// поэтому блок больше самого элемента.
inline constexpr std::uint8_t kMemberFlagSolidOwner = 0x04;
// Байты элемента идентичны байтам элемента с индексом `ref_index` (последнее
// поле записи).  Запись не содержит блоков.
inline constexpr std::uint8_t kMemberFlagDuplicate = 0x08;
inline constexpr std::uint8_t kMemberFlagMask = kMemberFlagDirectory |
                                               kMemberFlagSolidMember |
                                               kMemberFlagSolidOwner |
                                               kMemberFlagDuplicate;

// Пользовательские уровни сжатия.  Store — настоящий уровень: он собирает
// контейнер, не трогая полезную нагрузку, что полезно для уже сжатых файлов и
// для измерения накладных расходов каркаса.
enum class Level : std::uint8_t {
    Store = 0,
    Fast = 1,
    Balanced = 2,
    Maximum = 3,
};

// Политика энтропийного кодирования.  Auto — обученная эвристика; остальные
// значения задают семейство (и всё равно откатываются к Store, если результат
// вырастет).
enum class CodecPolicy : std::uint8_t {
    Auto = 0,
    Huffman = 1,
    Rans = 2,
    Store = 3,
};

// Энтропийный кодек потока, записанный в заголовке блока.
enum class EntropyCodec : std::uint8_t {
    None = 0,
    Store = 1,
    Huffman = 2,
    Rans = 3,
};

// Способ представления блока.
enum class BlockMethod : std::uint8_t {
    Store = 0,      // сырые байты
    EntropyRaw = 1, // один энтропийно закодированный поток по сырым байтам
    Lz = 2,         // потоки токенов LZ, каждый кодируется независимо
};

// Необязательная избыточность всего файла.  Когда она включена, готовый архив
// перечитывается и заворачивается в кадры Рида–Соломона, так что испорченный
// сектор диска можно исправить, а не только обнаружить.  Уровень задаёт число
// исправляемых ошибочных байт в перемежённом кодовом слове; сам кодек берётся из
// `third_party/rs_vec` и требует AVX2.
//
// Кадр разложен по диску полосами по 32 байта: смежные байты попадают в разные
// пачки, поэтому сплошная дыра размазывается по всем кодовым словам кадра и
// тратит примерно один байт чётности на байт повреждения.  Поэтому гарантия
// уровня выражается в байтах сплошной дыры (см. rs::contiguous_burst_bytes), а
// не в секторах: одиночный сектор 4Kn переживает даже «low».
enum class Redundancy : std::uint8_t {
    Off = 0,
    Low = 1,
    Medium = 2,
    High = 3,
    Maximum = 4,
};

struct RedundancySpec {
    std::uint8_t t = 0; // исправляемых ошибочных байт в кодовом слове
    std::uint8_t k = 0; // байт полезной нагрузки в кодовом слове
    const char* name = "Off";
    const char* summary = "without redundancy";

    [[nodiscard]] constexpr std::uint32_t parity() const noexcept
    {
        return static_cast<std::uint32_t>(t) * 2;
    }
    // Доля чётности в защищённых байтах (не считая заголовков и добивки).
    [[nodiscard]] constexpr double overhead() const noexcept
    {
        const std::uint32_t n = static_cast<std::uint32_t>(k) + parity();
        return n == 0 ? 0.0 : 100.0 * static_cast<double>(parity()) /
                                    static_cast<double>(n);
    }
};

// Пары (t, k) — константы времени компиляции: каждая из них инстанцируется в
// ядре AVX2, а n = k + 2t кратно 16, чтобы одна закодированная пачка занимала
// целое число 512-байтных секторов.
constexpr RedundancySpec redundancy_spec(Redundancy level) noexcept
{
    switch (level) {
    case Redundancy::Low: return {5, 214, "low", "one 24 KiB hole"};
    case Redundancy::Medium: return {8, 208, "medium", "one 40 KiB hole"};
    case Redundancy::High: return {16, 208, "high", "one 80 KiB hole"};
    case Redundancy::Maximum: return {32, 176, "maximum", "one 187 KiB hole"};
    case Redundancy::Off: break;
    }
    return RedundancySpec{};
}

inline const char* redundancy_name(Redundancy level) noexcept
{
    return redundancy_spec(level).name;
}

inline const char* level_name(Level level) noexcept
{
    switch (level) {
    case Level::Store: return "Store";
    case Level::Fast: return "Fast";
    case Level::Balanced: return "Balanced";
    case Level::Maximum: return "Maximum";
    }
    return "?";
}

inline const char* codec_policy_name(CodecPolicy policy) noexcept
{
    switch (policy) {
    case CodecPolicy::Auto: return "Auto";
    case CodecPolicy::Huffman: return "Huffman";
    case CodecPolicy::Rans: return "rANS";
    case CodecPolicy::Store: return "Store";
    }
    return "?";
}

inline const char* entropy_codec_name(EntropyCodec codec) noexcept
{
    switch (codec) {
    case EntropyCodec::None: return "None";
    case EntropyCodec::Store: return "Store";
    case EntropyCodec::Huffman: return "Huffman";
    case EntropyCodec::Rans: return "rANS";
    }
    return "?";
}

inline const char* block_method_name(BlockMethod method) noexcept
{
    switch (method) {
    case BlockMethod::Store: return "Store";
    case BlockMethod::EntropyRaw: return "Entropy";
    case BlockMethod::Lz: return "LZ";
    }
    return "?";
}

// Принимает имена уровней и числа 0..4, чтобы работали и `--redundancy high`,
// и `--redundancy 3`.
inline bool parse_redundancy(std::string_view text, Redundancy& level) noexcept
{
    if (text == "off" || text == "none" || text == "0") {
        level = Redundancy::Off;
        return true;
    }
    if (text == "low" || text == "1") {
        level = Redundancy::Low;
        return true;
    }
    if (text == "medium" || text == "med" || text == "2") {
        level = Redundancy::Medium;
        return true;
    }
    if (text == "high" || text == "3") {
        level = Redundancy::High;
        return true;
    }
    if (text == "maximum" || text == "max" || text == "4") {
        level = Redundancy::Maximum;
        return true;
    }
    return false;
}

} // namespace lza
