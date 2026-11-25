#include "fileio.h"

#include "util.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <system_error>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace lza::fileio {
namespace {

#if defined(_WIN32)
constexpr std::uint32_t kDefaultReadError = 23; // ERROR_CRC: «плохой сектор»
constexpr std::uint32_t kShortReadError = 38;   // ERROR_HANDLE_EOF
#else
constexpr std::uint32_t kDefaultReadError = 5; // EIO
constexpr std::uint32_t kShortReadError = 5;   // EIO
#endif

// Внедрённый сбой чтения.  Один глобальный диапазон достаточно: тесты гоняют
// восстановление последовательно, а сам крючок защищён мьютексом.
struct ReadFault {
    std::mutex mutex;
    bool active = false;
    bool scoped = false;             // сбой ограничен одним файлом
    std::filesystem::path path;      // файл, к которому привязан сбой
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::uint32_t os_error = kDefaultReadError;
};

ReadFault& read_fault()
{
    static ReadFault state;
    return state;
}

// Истина, когда запрошенный диапазон пересекает внедрённый сбой.
bool fault_hits(std::uint64_t offset,
                std::uint64_t size,
                std::uint32_t& os_error,
                const std::filesystem::path* path)
{
    ReadFault& state = read_fault();
    const std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.active || size == 0) {
        return false;
    }
    if (state.scoped && (path == nullptr || *path != state.path)) {
        return false;
    }
    if (offset >= state.offset + state.size || state.offset >= offset + size) {
        return false;
    }
    os_error = state.os_error;
    return true;
}

} // namespace

std::string describe_os_error(std::uint32_t code)
{
    if (code == 0) {
        return "unknown error";
    }
#if defined(_WIN32)
    return std::system_category().message(static_cast<int>(code));
#else
    return std::generic_category().message(static_cast<int>(code));
#endif
}

bool read_region(RawReadFn raw,
                 void* context,
                 std::uint64_t file_size,
                 std::uint64_t offset,
                 void* data,
                 std::size_t size,
                 bool allow_erasure,
                 ReadResult& result,
                 std::string& error)
{
    result = ReadResult{};
    if (size == 0) {
        return true;
    }
    if (raw == nullptr) {
        error = "no read function";
        return false;
    }
    // Смещения внутри файла проверяются до чтения: так обрезанный архив
    // отличается от нечитаемого сектора, и ни один из случаев не выглядит как
    // «тихо дочитали нулями».
    if (offset > file_size || static_cast<std::uint64_t>(size) > file_size - offset) {
        error = "unexpected end of file at offset " + std::to_string(offset) +
                ": the archive is truncated";
        return false;
    }

    std::uint32_t code = 0;
    if (raw(context, offset, data, size, code)) {
        result.bytes = size;
        return true;
    }
    result.os_error = code;

    if (!allow_erasure) {
        // Писатель чётности обязан упасть: кодировать нули вместо реальных
        // данных означало бы записать «исправление» несуществующего содержимого.
        error = "I/O error at offset " + std::to_string(offset) + ": " +
                describe_os_error(code);
        return false;
    }

    // Диск не отдал весь диапазон.  Перечитываем по секторам: нечитаемые
    // сектора заменяем нулями, остальные оставляем как есть.  Повреждение
    // остаётся локальным (один-два сектора), поэтому укладывается в радиус
    // выбранного уровня избыточности.
    auto* bytes = static_cast<std::uint8_t*>(data);
    for (std::uint64_t done = 0; done < size;) {
        const std::size_t chunk = static_cast<std::size_t>(
            std::min<std::uint64_t>(kSectorBytes, static_cast<std::uint64_t>(size) - done));
        std::uint32_t chunk_code = 0;
        if (!raw(context, offset + done, bytes + done, chunk, chunk_code)) {
            std::memset(bytes + done, 0, chunk);
            result.erased_bytes += chunk;
            if (result.os_error == 0) {
                result.os_error = chunk_code;
            }
        }
        done += chunk;
    }
    result.bytes = size;
    return true;
}

FileReader::~FileReader()
{
    close();
}

bool FileReader::open(const std::filesystem::path& path, std::string& error)
{
    close();
#if defined(_WIN32)
    const HANDLE handle =
        ::CreateFileW(path.c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = "cannot open " + path_to_utf8(path) + ": " +
                describe_os_error(::GetLastError());
        return false;
    }
    LARGE_INTEGER length{};
    if (!::GetFileSizeEx(handle, &length) || length.QuadPart < 0) {
        const std::uint32_t code = ::GetLastError();
        ::CloseHandle(handle);
        error = "cannot read the size of " + path_to_utf8(path) + ": " +
                describe_os_error(code);
        return false;
    }
    handle_ = handle;
    size_ = static_cast<std::uint64_t>(length.QuadPart);
    path_ = path;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = "cannot open " + path_to_utf8(path) + ": " +
                describe_os_error(static_cast<std::uint32_t>(errno));
        return false;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || info.st_size < 0) {
        const std::uint32_t code = static_cast<std::uint32_t>(errno);
        ::close(fd);
        error = "cannot read the size of " + path_to_utf8(path) + ": " +
                describe_os_error(code);
        return false;
    }
    fd_ = fd;
    size_ = static_cast<std::uint64_t>(info.st_size);
    path_ = path;
#endif
    return true;
}

void FileReader::close() noexcept
{
#if defined(_WIN32)
    if (handle_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
    size_ = 0;
}

bool FileReader::is_open() const noexcept
{
#if defined(_WIN32)
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

bool FileReader::read(std::uint64_t offset,
                      void* data,
                      std::size_t size,
                      bool allow_erasure,
                      ReadResult& result,
                      std::string& error)
{
    if (!is_open()) {
        error = "the file is not open";
        return false;
    }
    return read_region(&FileReader::raw_read, this, size_, offset, data, size,
                       allow_erasure, result, error);
}

bool FileReader::raw_read(void* context,
                          std::uint64_t offset,
                          void* data,
                          std::size_t size,
                          std::uint32_t& os_error)
{
    auto* self = static_cast<FileReader*>(context);
    if (!self->is_open()) {
        os_error = kShortReadError;
        return false;
    }
    if (fault_hits(offset, size, os_error, &self->path_)) {
        return false;
    }
#if defined(_WIN32)
    // Синхронный дескриптор плюс OVERLAPPED: ReadFile берёт смещение из
    // структуры и блокируется до конца операции, позиция файла не участвует.
    // Размер передачи у ReadFile — DWORD, поэтому диапазоны больше 2 ГиБ
    // режутся на куски: прямое приведение size к DWORD переполнилось бы и
    // прочитало не тот объём.
    constexpr std::size_t kMaxReadChunk = 0x7FFF'FFFFu;
    auto* bytes = static_cast<std::uint8_t*>(data);
    for (std::size_t done = 0; done < size;) {
        const std::size_t chunk = std::min(kMaxReadChunk, size - done);
        const std::uint64_t at = offset + done;
        OVERLAPPED position{};
        position.Offset = static_cast<DWORD>(at & 0xFFFFFFFFull);
        position.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(self->handle_), bytes + done,
                        static_cast<DWORD>(chunk), &got, &position)) {
            os_error = ::GetLastError();
            return false;
        }
        if (static_cast<std::size_t>(got) != chunk) {
            os_error = kShortReadError;
            return false;
        }
        done += chunk;
    }
    return true;
#else
    ssize_t got = 0;
    do {
        got = ::pread(self->fd_, data, size, static_cast<off_t>(offset));
    } while (got < 0 && errno == EINTR);
    if (got < 0) {
        os_error = static_cast<std::uint32_t>(errno);
        return false;
    }
    if (static_cast<std::size_t>(got) != size) {
        os_error = kShortReadError;
        return false;
    }
    return true;
#endif
}

void inject_read_fault(std::uint64_t offset,
                       std::uint64_t size,
                       std::uint32_t os_error,
                       const std::filesystem::path& only_for)
{
    ReadFault& state = read_fault();
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.active = true;
    state.scoped = !only_for.empty();
    state.path = only_for;
    state.offset = offset;
    state.size = size;
    state.os_error = os_error == 0 ? kDefaultReadError : os_error;
}

void clear_read_faults()
{
    ReadFault& state = read_fault();
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.active = false;
    state.scoped = false;
    state.path.clear();
    state.offset = 0;
    state.size = 0;
    state.os_error = kDefaultReadError;
}

} // namespace lza::fileio
