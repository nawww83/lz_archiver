#pragma once

// Позиционное чтение файла с явной обработкой ошибок ввода-вывода.
//
// `std::ifstream` не различает «файл закончился» и «диск не отдал сектор»: в
// обоих случаях выставляется failbit, а код ошибки ОС теряется.  Для контейнера
// с чётностью это принципиально: нечитаемый сектор можно исправить, если знать,
// какие байты не пришли, и подставить вместо них нули — для кода Рида–Соломона
// такая замена эквивалентна порче в известных позициях.  Поэтому чтение идёт
// через платформенный API (ReadFile / pread), код ошибки сохраняется, а при
// сбое диапазон перечитывается по 512-байтным секторам, чтобы заменить нулями
// только нечитаемые сектора, а не весь кадр.
//
// Пишущая сторона по-прежнему может пользоваться потоком: там ошибка записи
// проверяется по состоянию потока и коду возврата, а «нулей вместо данных»
// допускать нельзя — чётность по несуществующим данным бессмысленна.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace lza::fileio {

// Сектор — минимальная единица, которую диск отдаёт или не отдаёт целиком.
inline constexpr std::size_t kSectorBytes = 512;

// Что получилось из одного чтения.
struct ReadResult {
    std::uint64_t bytes = 0;        // сколько байт записано в буфер (включая нули)
    std::uint64_t erased_bytes = 0; // сколько из них не прочитано и заменено нулями
    std::uint32_t os_error = 0;     // код ошибки ОС (0 — сбоев не было)
};

// Низкоуровневое чтение по смещению.  Возвращает ложь при ошибке ОС и заполняет
// `os_error`; короткое чтение тоже считается ошибкой.
using RawReadFn = bool (*)(void* context,
                           std::uint64_t offset,
                           void* data,
                           std::size_t size,
                           std::uint32_t& os_error);

// Читает `size` байт по смещению `offset` через `raw`.
//
// Если чтение упало с ошибкой ввода-вывода и `allow_erasure` истинно, диапазон
// перечитывается по секторам: нечитаемые сектора заполняются нулями и
// учитываются в `result.erased_bytes`.  Если `allow_erasure` ложно (писатель
// чётности), ошибка возвращается как есть: кодировать нули вместо реальных
// данных нельзя.  Выход за конец файла — всегда ошибка «файл обрезан», а не
// попытка что-то дочитать.
[[nodiscard]] bool read_region(RawReadFn raw,
                               void* context,
                               std::uint64_t file_size,
                               std::uint64_t offset,
                               void* data,
                               std::size_t size,
                               bool allow_erasure,
                               ReadResult& result,
                               std::string& error);

// Текст ошибки ОС для сообщений пользователю.
[[nodiscard]] std::string describe_os_error(std::uint32_t code);

// Открытый файл для позиционного чтения.  Дескриптор не разделяется между
// потоками, но позиция не хранится в объекте, поэтому параллельные чтения по
// разным смещениям безопасны.
class FileReader {
public:
    FileReader() = default;
    ~FileReader();
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    [[nodiscard]] bool open(const std::filesystem::path& path, std::string& error);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

    // Читает диапазон; см. read_region.  `error` заполняется при ошибке.
    [[nodiscard]] bool read(std::uint64_t offset,
                            void* data,
                            std::size_t size,
                            bool allow_erasure,
                            ReadResult& result,
                            std::string& error);

private:
    static bool raw_read(void* context,
                         std::uint64_t offset,
                         void* data,
                         std::size_t size,
                         std::uint32_t& os_error);

    std::filesystem::path path_; // нужно только чтобы привязать тестовый сбой к файлу

#if defined(_WIN32)
    void* handle_ = nullptr; // HANDLE
#else
    int fd_ = -1;
#endif
    std::uint64_t size_ = 0;
};

// Тестовый крючок: заставляет чтения, пересекающие диапазон [offset, offset+size),
// падать с ошибкой ввода-вывода, как это делает диск с нечитаемым сектором.
// Нужен, чтобы прогнать восстановление без реального сбойного носителя; в
// рабочем режиме не включается.  `os_error == 0` означает «ошибка CRC/EIO».
//
// `only_for` ограничивает сбой одним файлом.  Без ограничения страдает любой
// файл с теми же смещениями, а восстановление пишет промежуточные файлы, которые
// читаются потом — сбой обязан принадлежать конкретному повреждённому носителю,
// а не «всему диску, где эти байты встречаются».
void inject_read_fault(std::uint64_t offset,
                       std::uint64_t size,
                       std::uint32_t os_error = 0,
                       const std::filesystem::path& only_for = {});
void clear_read_faults();

} // namespace lza::fileio
