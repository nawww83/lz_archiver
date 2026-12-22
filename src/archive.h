#pragma once

// Слой архива: сбор файлов, сериализация контейнера, планирование блоков,
// извлечение и in-memory API для тестов и инструмента обучения.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "format.h"

namespace lza {

struct Progress {
    // Protect и Recover — проходы Рида–Соломона по всему файлу: Protect
    // выполняется после записи архива, Recover — перед чтением.
    enum class Phase { Compress, Protect, Recover, Extract, List, Verify } phase =
        Phase::Compress;
    std::uint64_t input_done = 0;
    std::uint64_t input_total = 0;
    std::uint64_t output_done = 0;
    std::uint64_t output_total = 0;
    std::uint32_t file_index = 0;
    std::uint32_t file_count = 0;
    std::uint32_t block_index = 0;
    std::uint32_t block_count = 0;
    std::string current_name;
    double elapsed_seconds = 0.0;
};

using ProgressFn = std::function<void(const Progress&)>;

struct CompressOptions {
    Level level = Level::Balanced;
    CodecPolicy policy = CodecPolicy::Auto;
    int threads = 0; // 0 -> по числу аппаратных потоков
    // Блоки независимы, поэтому размер блока задаёт и окно поиска совпадений.
    // 1-2 МиБ удерживают таблицы совпадений в кэше CPU, что даёт куда больший
    // выигрыш по скорости, чем лишняя дистанция совпадений у крупного блока.
    std::uint32_t block_size = 2u << 20;
    // Упаковывает серии мелких файлов в общие («solid») блоки.  Без этого
    // дерево исходников из тысяч файлов по 4 КиБ сжимается как тысячи
    // независимых окон по 4 КиБ: это стоит примерно двукратной потери степени
    // сжатия и пятикратной — скорости.
    bool solid = true;
    // Хранит файл, побайтово совпадающий с более ранним, как ссылку на тот
    // элемент вместо второй копии.  На реальных деревьях бинарников Qt это
    // самый крупный выигрыш: сотни МиБ — точные дубликаты.
    bool dedup = true;
    bool verify = false;
    // Чётность всего файла.  Когда задана, готовый архив перечитывается и
    // заворачивается в кадры Рида–Соломона, так что испорченные сектора диска
    // можно исправить, а не только обнаружить.  Требуется процессор с AVX2.
    Redundancy redundancy = Redundancy::Off;
    ProgressFn progress;
    std::atomic_bool* cancel = nullptr;
};

/// Размер блока, когда вызывающий код его не выбрал.  Блоки независимы,
/// поэтому размер блока задаёт и окно поиска совпадений: малые блоки держат
/// таблицы совпадений в кэше CPU (намного быстрее), а крупные находят чуть
/// более длинные совпадения (незначительно лучше степень сжатия).
[[nodiscard]] constexpr std::uint32_t default_block_size(Level level) noexcept
{
    switch (level) {
    case Level::Fast: return 1u << 20;
    case Level::Balanced: return 2u << 20;
    case Level::Maximum: return 4u << 20;
    case Level::Store: return 1u << 20;
    }
    return 2u << 20;
}

struct ExtractOptions {
    bool overwrite = true;
    bool restore_times = true;
    // Проверять LFSR-хеш всего архива перед извлечением.  Отключается
    // самотестом, который уже проверил этот же подготовленный архив.
    bool verify_archive_hash = true;
    int threads = 0; // 0 -> по числу аппаратных потоков
    ProgressFn progress;
    std::atomic_bool* cancel = nullptr;
};

struct VerifyOptions {
    // Глубокая проверка декодирует каждый блок и сверяет его XXH64; быстрый
    // режим ограничивается заголовком, трейлером, размерами и (для версий с
    // LFSR-хешем) проверкой хеша всего архива, не декодируя блоки.
    bool deep = true;
    int threads = 0; // 0 -> по числу аппаратных потоков
    ProgressFn progress;
    std::atomic_bool* cancel = nullptr;
};

struct FileStat {
    std::string name;
    bool is_dir = false;
    std::uint64_t original_bytes = 0;
    std::uint64_t stored_bytes = 0;
    std::uint32_t blocks = 0;
};

struct ArchiveStats {
    std::uint64_t original_bytes = 0;
    std::uint64_t archive_bytes = 0;
    std::uint64_t payload_bytes = 0;
    std::uint64_t metadata_bytes = 0;

    std::uint64_t files = 0;
    std::uint64_t dirs = 0;
    std::uint64_t blocks = 0;

    std::uint64_t literal_bytes = 0;
    std::uint64_t match_bytes = 0;
    std::uint64_t match_count = 0;
    std::uint64_t rep_match_count = 0;

    std::uint64_t huffman_streams = 0;
    std::uint64_t rans_streams = 0;
    std::uint64_t stored_streams = 0;
    std::uint64_t huffman_bytes = 0;
    std::uint64_t rans_bytes = 0;
    std::uint64_t stored_bytes = 0;

    std::uint64_t lz_blocks = 0;
    std::uint64_t entropy_blocks = 0;
    std::uint64_t store_blocks = 0;

    // Solid-упаковка: общие блоки и файлы, хранящиеся внутри них.
    std::uint64_t solid_groups = 0;
    std::uint64_t solid_files = 0;

    // Дедупликация: файлы, заменённые ссылкой на более ранний элемент.
    std::uint64_t duplicate_files = 0;
    std::uint64_t duplicate_bytes = 0;

    // Контейнер Рида–Соломона для всего файла.  `redundancy_bytes` — всё, что
    // добавила обёртка (блок заголовка, чётность и трейлер); эти байты входят в
    // `metadata_bytes`, поэтому `ratio()` остаётся честным.
    Redundancy redundancy = Redundancy::Off;
    std::uint64_t redundancy_bytes = 0;
    double protect_seconds = 0.0;
    // Заполняется на стороне чтения, когда архив пришлось раскодировать из
    // контейнера восстановления, прежде чем разбирать.
    bool recovered = false;
    std::uint64_t recovery_frames = 0;
    std::uint64_t repaired_frames = 0;
    std::uint64_t repaired_bytes = 0;
    std::uint64_t unreadable_bytes = 0; // сектора, которые диск не отдал
    double recover_seconds = 0.0;
    bool header_from_trailer = false;

    // Только сжатие: реальное время на открытие, чтение и запись файлов.
    // Остаток `seconds` — работа компрессора, упирающаяся в CPU.
    double io_seconds = 0.0;

    double seconds = 0.0;
    int threads = 0;
    bool avx2 = false;

    std::vector<FileStat> file_stats;

    [[nodiscard]] double ratio() const noexcept
    {
        return original_bytes == 0
                   ? 0.0
                   : static_cast<double>(original_bytes) /
                         static_cast<double>(archive_bytes == 0 ? 1 : archive_bytes);
    }
    [[nodiscard]] double match_percent() const noexcept
    {
        return original_bytes == 0
                   ? 0.0
                   : 100.0 * static_cast<double>(match_bytes) /
                         static_cast<double>(original_bytes);
    }
};

struct ArchiveEntryInfo {
    std::string name;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
    std::uint32_t blocks = 0;
};

/// Один найденный дефект.  `member` пуст, когда проблема относится к самому
/// архиву (заголовок, трейлер, хвостовые байты).
struct VerifyProblem {
    std::string member;
    std::uint64_t block = 0;   // индекс блока внутри элемента
    std::uint64_t offset = 0;  // смещение заголовка блока в архиве
    std::string message;
};

struct VerifyReport {
    std::uint8_t version = 0;
    Level level = Level::Balanced;
    std::uint32_t block_size = 0;

    std::uint64_t archive_bytes = 0;
    std::uint64_t files = 0;
    std::uint64_t dirs = 0;
    std::uint64_t blocks = 0;
    std::uint64_t payload_bytes = 0;   // сжатые байты, покрытые блоками
    std::uint64_t original_bytes = 0;  // сумма, объявленная заголовком архива
    std::uint64_t verified_bytes = 0;  // реально проверенные декодированные байты

    std::uint64_t bad_blocks = 0;
    std::uint64_t bad_files = 0;
    std::uint64_t problems_total = 0;

    bool deep = true;
    bool footer_ok = false;
    // Для архивов версии 4 и новее: проверялся ли 128-битный LFSR-хеш всего
    // архива и совпал ли он.  У старых архивов поля остаются false.
    bool archive_hash_checked = false;
    bool archive_hash_ok = false;
    bool ok = false;

    // Контейнер Рида–Соломона: `redundancy` — уровень, записанный на диске,
    // `repaired_frames` считает кадры, которые пришлось исправить, прежде чем
    // разобрать лежащий внутри архив.  Для обычного `.lza` оба поля нулевые.
    Redundancy redundancy = Redundancy::Off;
    bool redundancy_container = false;
    std::uint64_t recovery_frames = 0;
    std::uint64_t repaired_frames = 0;
    std::uint64_t repaired_bytes = 0;
    // Байты, которые диск не отдал и которые были заменены нулями до декодирования.
    std::uint64_t unreadable_bytes = 0;
    bool header_from_trailer = false;

    // Список ограничен: полное число остаётся в `problems_total`.
    std::vector<VerifyProblem> problems;

    double seconds = 0.0;
    int threads = 0;
    bool avx2 = false;
};

struct TestOptions {
    int threads = 0; // 0 -> по числу аппаратных потоков
    ProgressFn progress;
    std::atomic_bool* cancel = nullptr;
};

/// Результат полного самотеста: глубокая проверка, затем пробное извлечение во
/// временный каталог.  `verify` несёт подробные счётчики проверки и список
/// проблем.
struct TestReport {
    VerifyReport verify;
    bool extracted = false;
    std::uint64_t extracted_files = 0;
    std::uint64_t extracted_dirs = 0;
    std::uint64_t extracted_bytes = 0;
    double extract_seconds = 0.0;
    double seconds = 0.0;
    bool ok = false;
};

struct RepairOptions {
    ProgressFn progress;
    std::atomic_bool* cancel = nullptr;
};

/// Результат перезаписи повреждённого контейнера восстановления.
/// `repaired_frames` считает кадры, которые пришлось исправить; `rewritten`
/// говорит, был ли архив действительно заменён (если ничего не повреждено,
/// файл остаётся нетронутым).
struct RepairReport {
    Redundancy level = Redundancy::Off;
    std::uint64_t frames = 0;
    std::uint64_t repaired_frames = 0;
    std::uint64_t repaired_bytes = 0;
    std::uint64_t unreadable_bytes = 0; // сектора, которые диск не отдал
    bool header_from_trailer = false;
    bool rewritten = false;
    double seconds = 0.0;
};

// Сжимает файлы и каталоги в `output`.
[[nodiscard]] bool compress_paths(const std::vector<std::filesystem::path>& inputs,
                                  const std::filesystem::path& output,
                                  const CompressOptions& options,
                                  ArchiveStats& stats,
                                  std::string& error);

// Перечисляет элементы, не декодируя полезную нагрузку.
[[nodiscard]] bool list_archive(const std::filesystem::path& archive,
                                std::vector<ArchiveEntryInfo>& entries,
                                std::string& error);

// Извлекает архив в `destination`.
[[nodiscard]] bool extract_archive(const std::filesystem::path& archive,
                                   const std::filesystem::path& destination,
                                   const ExtractOptions& options,
                                   ArchiveStats& stats,
                                   std::string& error);

/// Проверяет архив на структурные повреждения и (в глубоком режиме) сверяет
/// контрольную сумму каждого блока, декодируя его.  Возвращает true, если
/// ничего не найдено; тогда и `report.ok` равен true.  При ошибке `error`
/// содержит однострочное резюме, а `report.problems` — до нескольких десятков
/// деталей; фатальная ошибка, мешающая прочитать архив, оставляет
/// `report.problems` пустым.
[[nodiscard]] bool verify_archive(const std::filesystem::path& archive,
                                  const VerifyOptions& options,
                                  VerifyReport& report,
                                  std::string& error);

/// Полный самотест: глубокая проверка, затем извлечение архива во временный
/// каталог и сверка извлечённого дерева с проверенной таблицей элементов.
/// Временный каталог после этого удаляется.  Возвращает true, только когда
/// прошли оба этапа.
[[nodiscard]] bool test_archive(const std::filesystem::path& archive,
                                const TestOptions& options,
                                TestReport& report,
                                std::string& error);

/// Раскодирует контейнер Рида–Соломона, восстанавливает чётность, потраченную на
/// исправление, и заменяет файл.  У обычного `.lza` восстанавливать нечего — это
/// ошибка.  Ложь возвращается только когда повреждение выходит за выбранный
/// уровень избыточности или файл не удаётся перезаписать.
[[nodiscard]] bool repair_archive(const std::filesystem::path& archive,
                                  const RepairOptions& options,
                                  RepairReport& report,
                                  std::string& error);

// Однократное in-memory API (используется тестами и `lzatool`).
[[nodiscard]] bool compress_buffer(std::span<const std::uint8_t> input,
                                   const CompressOptions& options,
                                   std::vector<std::uint8_t>& output,
                                   ArchiveStats* stats,
                                   std::string& error);

[[nodiscard]] bool decompress_buffer(std::span<const std::uint8_t> input,
                                     std::vector<std::uint8_t>& output,
                                     std::string& error);

} // namespace lza
