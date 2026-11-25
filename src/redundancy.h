#pragma once

// Управляемая избыточность архивных файлов.
//
// Архиватор сначала пишет обычный контейнер `.lza`, а затем оборачивает весь
// файл в независимые кадры Рида–Соломона (уровень задаётся `Redundancy` в
// format.h).  Каждый кадр защищает примерно один МиБ архива, а внутри
// защищённых данных лежат его длина и XXH64, поэтому читатель отличает
// восстановленный кадр от молча подменённого.  Повреждённый сектор внутри кадра
// исправляется на лету, и исправленные байты не доходят до вызывающего кода.
//
// Почему защищается весь файл, а не отдельные блоки: заголовок архива, таблица
// членов, записи файлов и футер так же уязвимы к плохому сектору, как и сжатые
// данные, а общий код оставляет один путь восстановления для всего сразу.
//
// Кадры выровнены так, что одна закодированная пачка занимает целое число
// секторов по 512 байт.  Полностью испорченный сектор превращается в 16
// ошибочных байт в каждом из 32 перемежённых кодовых слов: это ровно то, что
// исправляет уровень «high» (t = 16), а «maximum» (t = 32) исправляет два
// соседних сектора.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "archive.h"
#include "format.h"

namespace lza::rs {

// Что защищённый файл говорит о себе.  Заполняется в sniff() и recover_file().
struct ProtectedInfo {
    bool protected_file = false;
    Redundancy level = Redundancy::Off;
    std::uint8_t t = 0;
    std::uint8_t k = 0;
    std::uint32_t frame_batches = 0;
    std::uint64_t plain_bytes = 0;
    std::uint64_t encoded_bytes = 0;
    // Истина для контейнеров версии 2: кадр разложен по диску полосами по 32
    // байта (см. redundancy.cpp), поэтому сплошная дыра размазывается по всем
    // пачкам кадра.  Версия 1 читается, но не создаётся: там пачки лежали
    // подряд, и одиночный сектор 4Kn не покрывал ни один уровень.
    bool striped = true;
    // Истина, когда ведущий блок заголовка прочитать не удалось и пришлось
    // взять копию из трейлера (то есть первый сектор испорчен, но восстановим).
    bool header_from_trailer = false;
    // Ложь, когда копия в трейлере не читается; ведущая копия остаётся
    // главной, но repair_file() перепишет контейнер, чтобы её восстановить.
    bool trailer_valid = true;
};

struct RecoverReport {
    ProtectedInfo info;
    std::uint64_t frames = 0;
    std::uint64_t repaired_frames = 0;
    std::uint64_t repaired_batches = 0;
    std::uint64_t repaired_bytes = 0;   // объём данных в исправленных кадрах
    std::uint64_t unreadable_bytes = 0; // байты, которые диск не отдал (заменены нулями)
    double seconds = 0.0;
};

// Истина, когда сборка содержит ядро AVX2 и процессор его поддерживает.
[[nodiscard]] bool available() noexcept;

// Самый длинный сплошной пакет повреждений, который уровень исправляет в полном
// кадре (~1 МиБ).  Полосы по 32 байта размазаны по всем пачкам кадра, поэтому
// дыра тратит примерно один байт чётности на байт повреждения, а не
// концентрируется в одной пачке.  Хвостовой кадр короче, но за счёт добивки до
// минимума пачек (см. minimum_batches в redundancy.cpp) любой кадр переживает
// хотя бы один сектор 4Kn.
[[nodiscard]] std::uint64_t contiguous_burst_bytes(Redundancy level) noexcept;

// Читает ровно столько файла, чтобы сказать, является ли он контейнером
// восстановления.  Ложь возвращается только при ошибке ввода-вывода или когда
// магия контейнера есть, но обе копии заголовка разрушены.
[[nodiscard]] bool sniff(const std::filesystem::path& file,
                         bool& protected_file,
                         std::string& error);

// Оборачивает `plain` в `out` с избыточностью `level`.  В `extra_bytes`
// возвращается объём, который добавила обёртка (заголовок, чётность, трейлер).
// `progress` и `cancel` могут быть null.  `frame_batches` задаёт нестандартное
// число пачек в кадре (ноль — стандартная геометрия уровня); значение пишется в
// заголовок и читается обратно, поэтому контейнер остаётся самодостаточным.
[[nodiscard]] bool protect_file(const std::filesystem::path& plain,
                                const std::filesystem::path& out,
                                Redundancy level,
                                const ProgressFn& progress,
                                std::atomic_bool* cancel,
                                std::uint64_t& extra_bytes,
                                std::string& error,
                                std::uint32_t frame_batches = 0);

// Декодирует контейнер в `out`, исправляя повреждённые кадры.  Ложь означает,
// что повреждение выходит за выбранный уровень избыточности или файл обрезан.
// При ошибке `out` удаляется.
[[nodiscard]] bool recover_file(const std::filesystem::path& encoded,
                                const std::filesystem::path& out,
                                RecoverReport& report,
                                const ProgressFn& progress,
                                std::atomic_bool* cancel,
                                std::string& error);

// Декодирует контейнер, заново кодирует его только при обнаружении
// повреждений и в этом случае атомарно подменяет файл.  `report` получает те же
// счётчики, что и recover_file(), плюс `info`; `rewritten` говорит, был ли файл
// заменён (если ни один кадр не потребовал исправления, файл не трогается).
[[nodiscard]] bool repair_file(const std::filesystem::path& file,
                               RecoverReport& report,
                               bool& rewritten,
                               const ProgressFn& progress,
                               std::atomic_bool* cancel,
                               std::string& error);

// Уникальный путь во временном каталоге системы; используется для промежуточных
// файлов recover_file() и читателями, которым нужен обычный архив.
[[nodiscard]] std::filesystem::path temporary_path(const char* tag);

} // namespace lza::rs
