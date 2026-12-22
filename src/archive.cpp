#include "archive.h"

#include "entropy.h"
#include "lfsr128_wrap.h"
#include "lz.h"
#include "redundancy.h"
#include "simd.h"
#include "tuned_model.hpp"
#include "util.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <io.h>
#  include <windows.h>
#endif

namespace lza {
namespace {

constexpr std::size_t kArchiveHeaderSize = 40;
constexpr std::size_t kFileHeaderSize = 32;
constexpr std::size_t kBlockHeaderSize = 24;
constexpr std::size_t kStreamHeaderSize = 16;
constexpr std::size_t kFooterSize = 36;
constexpr char kFooterMagic[4] = {'L', 'Z', 'A', 'E'};

// Полный хвост архива: обычный футер, а начиная с версии с LFSR-хешем —
// ещё 16 байт хеша сразу после него.
std::size_t archive_trailer_size(std::uint8_t version)
{
    return kFooterSize +
           (version >= kArchiveHashVersion ? kArchiveHashSize : 0);
}
constexpr std::uint32_t kMaxStreams = 64;
constexpr std::uint32_t kMaxBlockOrig = 128u << 20;
// Верхняя граница разумного резерва под буфер, размер которого пришёл из
// заголовков недоверенного архива.  Вектор при необходимости вырастет сам.
constexpr std::uint64_t kMaxInitialReserve = 64ull << 20;
// Метка времени из архива не должна переполнять signed-длительности chrono
// (наносекунды system_clock/file_clock помещаются в int64 примерно до 2262 г.).
constexpr std::uint64_t kMaxRestorableSeconds = 4'000'000'000ull;

struct Entry {
    std::filesystem::path path;
    std::string name;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
    // Заполняется в mark_duplicates(): байты совпадают с более ранним
    // элементом `dup_of`, поэтому этот хранится как ссылка, а не как копия.
    bool is_dup = false;
    std::uint32_t dup_of = 0;
};

struct BlockStats {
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
};

struct EncodedBlock {
    BlockMethod method = BlockMethod::Store;
    std::uint8_t ctx_bits = 0;
    bool packed_distances = false;
    std::uint32_t orig_size = 0;
    std::uint64_t checksum = 0;
    std::uint32_t payload_size = 0;
    std::vector<EncodedStream> streams;
    std::vector<std::uint8_t> raw;
    BlockStats stats;

    [[nodiscard]] std::uint64_t header_size() const noexcept
    {
        return kBlockHeaderSize +
               kStreamHeaderSize * static_cast<std::uint64_t>(streams.size());
    }
};

std::uint64_t block_header_bytes(std::size_t streams) noexcept
{
    return kBlockHeaderSize + kStreamHeaderSize * streams;
}

// ---------------------------------------------------------------------- время

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

int resolve_threads(int requested)
{
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) {
        hw = 4;
    }
    const int wanted = requested <= 0 ? static_cast<int>(hw) : requested;
    return std::clamp(wanted, 1, 16);
}

// --------------------------------------------------------------- время файлов

std::uint64_t file_time_seconds(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return 0;
    }
    const auto sys = std::chrono::time_point_cast<std::chrono::seconds>(
        t - std::filesystem::file_time_type::clock::now() +
        std::chrono::system_clock::now());
    const auto count = sys.time_since_epoch().count();
    return count > 0 ? static_cast<std::uint64_t>(count) : 0;
}

void restore_file_time(const std::filesystem::path& path, std::uint64_t seconds)
{
    if (seconds == 0 || seconds > kMaxRestorableSeconds) {
        return;
    }
    std::error_code ec;
    const auto sys = std::chrono::system_clock::time_point(std::chrono::seconds(seconds));
    const auto ft = std::filesystem::file_time_type::clock::now() +
                    (sys - std::chrono::system_clock::now());
    std::filesystem::last_write_time(path, ft, ec);
}

// Создаёт (или усекает) файл для двоичной записи.  В Windows используется
// широкосимвольный путь, чтобы имена с не-ASCII работали без конвертации локали.
std::FILE* open_output_file(const std::filesystem::path& path)
{
#if defined(_WIN32)
    return ::_wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

// Ставит архивную метку времени через уже открытый дескриптор.  Повторное
// открытие файла по пути стоит ещё одной пары create/close, что заметно, когда
// в архиве десятки тысяч мелких файлов.  Возвращает false, если дескриптор
// использовать нельзя, чтобы вызывающий мог откатиться на restore_file_time().
bool set_file_time_handle(std::FILE* file, std::uint64_t seconds)
{
    if (seconds == 0 || file == nullptr) {
        return true;
    }
    if (seconds > kMaxRestorableSeconds) {
        return true; // некорректную метку времени просто не применяем
    }
#if defined(_WIN32)
    const intptr_t raw = ::_get_osfhandle(::_fileno(file));
    if (raw == -1) {
        return false;
    }
    ULARGE_INTEGER ticks;
    ticks.QuadPart = (seconds + 11644473600ull) * 10000000ull;
    FILETIME stamp;
    stamp.dwLowDateTime = ticks.LowPart;
    stamp.dwHighDateTime = ticks.HighPart;
    return ::SetFileTime(reinterpret_cast<HANDLE>(raw), nullptr, nullptr, &stamp) != 0;
#else
    (void)file;
    return false;
#endif
}

std::string path_key(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(path, ec);
    const std::filesystem::path& resolved = ec ? path : canonical;
#if defined(_WIN32)
    std::wstring text = resolved.native();
    if (!text.empty()) {
        ::CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    }
    return path_to_utf8(std::filesystem::path(text));
#else
    return path_to_utf8(resolved);
#endif
}

bool same_path(const std::filesystem::path& a, const std::filesystem::path& b)
{
    std::error_code ec;
    if (std::filesystem::exists(a, ec) && std::filesystem::exists(b, ec)) {
        if (std::filesystem::equivalent(a, b, ec)) {
            return true;
        }
        ec.clear();
    }
    return path_key(a) == path_key(b);
}

// Ключ целевого пути при распаковке.  Смысл тот же, что у path_key (Windows
// сравнивает имена без учёта регистра), но без обхода файловой системы: на
// момент проверки каталогов назначения может ещё не быть, а сравнивать нужно
// только имена, пришедшие из архива.
std::string destination_key(const std::filesystem::path& target)
{
#if defined(_WIN32)
    // NTFS сравнивает имена без учёта регистра не только для ASCII, поэтому
    // понижаем регистр всей широкой строки средствами Windows: иначе имена
    // вроде «Файл» и «файл» считались бы разными и два потока писали бы в
    // один и тот же файл.
    std::wstring text = target.lexically_normal().native();
    if (!text.empty()) {
        ::CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    }
    return path_to_utf8(std::filesystem::path(text));
#else
    return path_to_utf8(target.lexically_normal());
#endif
}

std::string unique_root_name(std::string name, std::unordered_set<std::string>& used)
{
    if (name.empty()) {
        name = "root";
    }
    if (used.insert(name).second) {
        return name;
    }
    const std::filesystem::path p = path_from_utf8(name);
    const std::string stem = path_to_utf8(p.stem());
    const std::string ext = path_to_utf8(p.extension());
    for (unsigned n = 2;; ++n) {
        const std::string candidate = stem + " (" + std::to_string(n) + ")" + ext;
        if (used.insert(candidate).second) {
            return candidate;
        }
    }
}

// ------------------------------------------------------------- сбор элементов

bool collect_entries(const std::vector<std::filesystem::path>& inputs,
                     const std::filesystem::path& output,
                     std::vector<Entry>& entries,
                     std::string& error)
{
    entries.clear();
    if (inputs.empty()) {
        error = "no input paths";
        return false;
    }

    std::unordered_set<std::string> used_roots;
    std::unordered_set<std::string> seen;
    const std::string output_key = path_key(output);

    for (const auto& input : inputs) {
        if (same_path(input, output)) {
            error = "output archive cannot also be an input";
            return false;
        }
    }

    std::function<bool(const std::filesystem::path&, const std::string&)> add;
    add = [&](const std::filesystem::path& path, const std::string& name) -> bool {
        if (name.size() > 65535) {
            error = "path is too long for the archive format: " + name;
            return false;
        }
        if (!is_safe_member_name(name)) {
            error = "unsafe member name: " + name;
            return false;
        }
        if (path_key(path) == output_key) {
            return true; // сам выходной файл в архив не попадает
        }

        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec) {
            error = "cannot stat " + path_to_utf8(path) + ": " + ec.message();
            return false;
        }
        if (std::filesystem::is_symlink(status)) {
            return true; // архив должен оставаться самодостаточным
        }

        const std::string key = path_key(path);
        if (!seen.insert(key).second) {
            return true; // один и тот же файл пришёл через разные входы
        }

        if (std::filesystem::is_directory(status)) {
            entries.push_back(Entry{path, name, true, 0, file_time_seconds(path)});

            std::vector<std::filesystem::path> children;
            std::filesystem::directory_iterator it(
                path, std::filesystem::directory_options::skip_permission_denied, ec);
            if (ec) {
                error = "cannot read directory " + path_to_utf8(path) + ": " +
                        ec.message();
                return false;
            }
            const std::filesystem::directory_iterator end;
            while (it != end) {
                children.push_back(it->path());
                it.increment(ec);
                if (ec) {
                    error = "cannot read directory " + path_to_utf8(path) + ": " +
                            ec.message();
                    return false;
                }
            }
            std::sort(children.begin(), children.end(),
                      [](const std::filesystem::path& a, const std::filesystem::path& b) {
                          return path_to_utf8(a.filename()) < path_to_utf8(b.filename());
                      });
            for (const auto& child : children) {
                const std::string child_name =
                    name + "/" + path_to_utf8(child.filename());
                if (!add(child, child_name)) {
                    return false;
                }
            }
            return true;
        }

        if (std::filesystem::is_regular_file(status)) {
            const std::uint64_t size = std::filesystem::file_size(path, ec);
            if (ec) {
                error = "cannot read size of " + path_to_utf8(path) + ": " + ec.message();
                return false;
            }
            entries.push_back(Entry{path, name, false, size, file_time_seconds(path)});
            return true;
        }

        // Устройства, сокеты и прочие специальные файлы пропускаются.
        return true;
    };

    for (const auto& input : inputs) {
        std::error_code ec;
        if (!std::filesystem::exists(input, ec)) {
            error = "input does not exist: " + path_to_utf8(input);
            return false;
        }
        std::string base = path_to_utf8(input.filename());
        if (base.empty() || base == "." || base == "..") {
            std::error_code canonical_ec;
            const std::filesystem::path canonical =
                std::filesystem::weakly_canonical(input, canonical_ec);
            if (!canonical_ec && !canonical.filename().empty()) {
                base = path_to_utf8(canonical.filename());
            } else {
                base = "root";
            }
        }
        if (base == "." || base == "..") {
            base = "root";
        }
        base = unique_root_name(base, used_roots);
        if (!add(input, base)) {
            return false;
        }
    }

    if (entries.empty()) {
        error = "nothing to archive";
        return false;
    }
    return true;
}

// ----------------------------------------------------------- поиск дубликатов

// Помечает каждый обычный файл, байты которого повторяют более ранний файл.
// Снятие отпечатков означает ещё одно чтение дерева, но ответ решает, будет ли
// файл вообще сжиматься: в дереве сборки Qt больше половины байтов — копии уже
// заархивированного, а копия стоит полного времени парсера.
bool mark_duplicates(std::vector<Entry>& entries, int threads, std::string& error)
{
    // Файл с уникальным в дереве размером не может быть чьей-либо копией,
    // поэтому хеширование лишь добавило бы полное чтение его байтов без ответа.
    // В типичном дереве сборки большая часть байтов лежит в файлах уникального
    // размера (DLL, кеши, медиа), так что предфильтр убирает большую часть
    // прохода отпечатков, не меняя в архиве ни одного байта.
    std::unordered_map<std::uint64_t, std::uint32_t> size_counts;
    size_counts.reserve(entries.size());
    for (const Entry& entry : entries) {
        if (!entry.is_dir && entry.size != 0) {
            ++size_counts[entry.size];
        }
    }

    std::vector<std::size_t> work;
    work.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Entry& entry = entries[i];
        if (!entry.is_dir && entry.size != 0 && size_counts[entry.size] > 1) {
            work.push_back(i);
        }
    }
    if (work.size() < 2) {
        return true;
    }

    std::vector<std::uint64_t> hashes(work.size(), 0);
    std::atomic<std::size_t> next{0};
    std::atomic_bool failed{false};
    std::mutex error_mutex;

    auto worker = [&] {
        std::vector<std::uint8_t> buffer(1u << 20);
        for (;;) {
            const std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
            if (k >= work.size() || failed.load(std::memory_order_relaxed)) {
                return;
            }
            const Entry& entry = entries[work[k]];
            std::ifstream in(entry.path, std::ios::binary);
            if (!in) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!failed.exchange(true, std::memory_order_relaxed)) {
                    error = "cannot open input file: " + path_to_utf8(entry.path);
                }
                return;
            }
            Xxh64 hash;
            std::uint64_t remaining = entry.size;
            while (remaining != 0) {
                const std::size_t chunk = static_cast<std::size_t>(
                    std::min<std::uint64_t>(buffer.size(), remaining));
                in.read(reinterpret_cast<char*>(buffer.data()),
                        static_cast<std::streamsize>(chunk));
                if (static_cast<std::size_t>(in.gcount()) != chunk) {
                    std::lock_guard<std::mutex> lock(error_mutex);
                    if (!failed.exchange(true, std::memory_order_relaxed)) {
                        error = "input file changed while reading: " +
                                path_to_utf8(entry.path);
                    }
                    return;
                }
                hash.update(buffer.data(), chunk);
                remaining -= chunk;
            }
            hashes[k] = hash.digest();
        }
    };

    const int count = std::max(1, std::min<int>(threads, static_cast<int>(work.size())));
    if (count <= 1) {
        worker();
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            pool.emplace_back(worker);
        }
        for (auto& thread : pool) {
            thread.join();
        }
    }
    if (failed.load(std::memory_order_relaxed)) {
        return false;
    }

    // Сначала группируем по размеру: сравнивать 64-битный отпечаток имеет смысл
    // только в пределах одной длины, да и таблица так остаётся небольшой.
    // Совпадение недокриптографического XXH64 — лишь повод проверить байты:
    // коллизия не должна молча подменять содержимое файла копией другого.
    std::unordered_map<std::uint64_t,
                       std::unordered_map<std::uint64_t, std::vector<std::uint32_t>>>
        seen;
    seen.reserve(work.size());
    std::vector<std::uint8_t> left_buffer(1u << 20);
    std::vector<std::uint8_t> right_buffer(1u << 20);

    auto same_contents = [&](std::uint32_t left_index,
                             std::uint32_t right_index,
                             bool& same) -> bool {
        same = false;
        const Entry& left_entry = entries[left_index];
        const Entry& right_entry = entries[right_index];
        if (left_entry.size != right_entry.size) {
            return true;
        }
        std::ifstream left(left_entry.path, std::ios::binary);
        if (!left) {
            error = "cannot open input file: " + path_to_utf8(left_entry.path);
            return false;
        }
        std::ifstream right(right_entry.path, std::ios::binary);
        if (!right) {
            error = "cannot open input file: " + path_to_utf8(right_entry.path);
            return false;
        }
        std::uint64_t remaining = left_entry.size;
        while (remaining != 0) {
            const std::size_t chunk = static_cast<std::size_t>(
                std::min<std::uint64_t>(left_buffer.size(), remaining));
            left.read(reinterpret_cast<char*>(left_buffer.data()),
                      static_cast<std::streamsize>(chunk));
            if (static_cast<std::size_t>(left.gcount()) != chunk) {
                error = "input file changed while reading: " +
                        path_to_utf8(left_entry.path);
                return false;
            }
            right.read(reinterpret_cast<char*>(right_buffer.data()),
                       static_cast<std::streamsize>(chunk));
            if (static_cast<std::size_t>(right.gcount()) != chunk) {
                error = "input file changed while reading: " +
                        path_to_utf8(right_entry.path);
                return false;
            }
            if (std::memcmp(left_buffer.data(), right_buffer.data(), chunk) != 0) {
                return true;
            }
            remaining -= chunk;
        }
        same = true;
        return true;
    };

    for (std::size_t k = 0; k < work.size(); ++k) {
        const std::size_t index = work[k];
        auto& bucket = seen[entries[index].size][hashes[k]];
        bool duplicate = false;
        for (const std::uint32_t candidate : bucket) {
            bool same = false;
            if (!same_contents(candidate, static_cast<std::uint32_t>(index), same)) {
                return false;
            }
            if (same) {
                entries[index].is_dup = true;
                entries[index].dup_of = candidate;
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            bucket.push_back(static_cast<std::uint32_t>(index));
        }
    }
    return true;
}

// --------------------------------------------------------------------- сжатие

// Эвристики, удерживающие медленный LZ-парсер от данных, где ему нечего искать.
//
// Поиск по хеш-цепочкам — самый дорогой этап компрессора, а на данных без
// повторов он ещё и самый медленный: каждая позиция просматривает всю цепочку
// и отвергает её.  Такие блоки распознаются до разбора:
//
//   * энтропия байтовой гистограммы по выборке 64 KiB, разбросанной по блоку.
//     Плоская гистограмма (zip, jpeg, шифротекст) не оставляет ничего и
//     энтропийному этапу, поэтому блок сохраняется как есть;
//   * доля различных 4-грамм в четырёх окнах по 32 KiB, разбросанных по
//     блоку.  Высокоэнтропийные данные, не вполне плоские — например, шум
//     16-битного PCM, — оставляют гистограмму перекошенной на несколько
//     десятых бита, не давая ни одного повтора.  Несколько окон вместо одного
//     важны: сжатый архив может держать несжатый член в одном углу, и одно
//     окно его пропустит;
//   * если повторов нет совсем, LZ-этап не окупается, а байтовая гистограмма
//     ещё может.  Когда оценка Хаффмана по всему блоку предсказывает выигрыш,
//     блок кодируется только энтропийным этапом; иначе он сохраняется.
constexpr std::size_t kProbeMinBlock = 96 * 1024;
constexpr double kProbeGrayBits = 7.20;
constexpr double kProbeNoiseBits = 7.98;
constexpr std::size_t kProbeWindows = 4;
constexpr std::size_t kProbeWindowBytes = 32 * 1024;
constexpr double kProbeUniq4 = 0.95;
constexpr double kProbeMinEntropyGain = 1.02;

double sample_entropy(std::span<const std::uint8_t> src) noexcept
{
    constexpr std::size_t kChunks = 64;
    constexpr std::size_t kChunkBytes = 1024;
    std::array<std::uint32_t, 256> hist{};
    std::size_t sampled = 0;
    const std::size_t span = src.size() - kChunkBytes;
    for (std::size_t c = 0; c < kChunks; ++c) {
        const std::size_t offset = span * c / (kChunks - 1);
        for (std::size_t i = 0; i < kChunkBytes; ++i) {
            ++hist[src[offset + i]];
        }
        sampled += kChunkBytes;
    }

    double bits = 0.0;
    for (const std::uint32_t f : hist) {
        if (f != 0) {
            bits += static_cast<double>(f) *
                    std::log2(static_cast<double>(sampled) / static_cast<double>(f));
        }
    }
    return bits / static_cast<double>(sampled);
}

double sample_uniq4(std::span<const std::uint8_t> src)
{
    const std::size_t each = std::min(kProbeWindowBytes, src.size() / kProbeWindows);
    if (each < 8) {
        return 0.0;
    }
    std::vector<std::uint32_t> grams;
    grams.reserve(kProbeWindows * each);
    for (std::size_t w = 0; w < kProbeWindows; ++w) {
        const std::size_t offset = (src.size() - each) * w / (kProbeWindows - 1);
        for (std::size_t i = 0; i + 4 <= each; ++i) {
            std::uint32_t v;
            std::memcpy(&v, src.data() + offset + i, 4);
            grams.push_back(v);
        }
    }
    std::sort(grams.begin(), grams.end());
    const std::size_t distinct =
        static_cast<std::size_t>(std::unique(grams.begin(), grams.end()) - grams.begin());
    return static_cast<double>(distinct) / static_cast<double>(grams.size());
}

// Чего достиг бы один энтропийный этап на всём блоке, в виде отношения.
// Оценка Хаффмана точна для заданной гистограммы, поэтому кодировать не нужно.
double sample_entropy_gain(std::span<const std::uint8_t> src, Level level)
{
    const StreamEstimate est = estimate_stream(src, level, CodecPolicy::Huffman);
    if (est.huffman_bytes == 0 || est.chosen == EntropyCodec::Store) {
        return 1.0;
    }
    return static_cast<double>(src.size()) / static_cast<double>(est.huffman_bytes);
}

enum class ProbeVerdict {
    Parse,       // запустить LZ-парсер
    EntropyOnly, // повторов нет, но гистограмма ещё окупается
    Store,       // выигрыша нет
};

struct BlockProbe {
    ProbeVerdict verdict = ProbeVerdict::Parse;
    double bits = 0.0;
    double uniq4 = 0.0;
    double gain = 0.0;
};

BlockProbe probe_block(std::span<const std::uint8_t> src, Level level)
{
    BlockProbe probe;
    if (src.size() < kProbeMinBlock) {
        return probe;
    }
    probe.bits = sample_entropy(src);
    if (probe.bits <= kProbeGrayBits) {
        return probe; // явно сжимаемо
    }
    if (probe.bits > kProbeNoiseBits) {
        probe.verdict = ProbeVerdict::Store; // плоская гистограмма: моделировать нечего
        return probe;
    }
    probe.uniq4 = sample_uniq4(src);
    if (probe.uniq4 < kProbeUniq4) {
        return probe; // повторы есть: парсер их найдёт
    }
    probe.gain = sample_entropy_gain(src, level);
    if (probe.gain >= kProbeMinEntropyGain) {
        probe.verdict = ProbeVerdict::EntropyOnly;
        return probe;
    }
    probe.verdict = ProbeVerdict::Store;
    return probe;
}

EncodedBlock compress_block(std::span<const std::uint8_t> src,
                            Level level,
                            CodecPolicy policy,
                            std::uint32_t block_size,
                            lz::Scratchpad& scratch)
{
    EncodedBlock block;
    block.orig_size = static_cast<std::uint32_t>(src.size());
    block.checksum = xxh64(src.data(), src.size());
    block.stats.literal_bytes = src.size();

    if (src.empty() || level == Level::Store || policy == CodecPolicy::Store) {
        block.method = BlockMethod::Store;
        block.raw.assign(src.begin(), src.end());
        block.payload_size = static_cast<std::uint32_t>(src.size());
        return block;
    }

    const BlockProbe probe = probe_block(src, level);
    if (probe.verdict == ProbeVerdict::Store) {
        block.method = BlockMethod::Store;
        block.raw.assign(src.begin(), src.end());
        block.payload_size = static_cast<std::uint32_t>(src.size());
        block.stats = BlockStats{};
        block.stats.literal_bytes = src.size();
        return block;
    }

    if (probe.verdict == ProbeVerdict::EntropyOnly) {
        EncodedStream direct = encode_stream(src, level, policy);
        if (direct.codec != EntropyCodec::Store &&
            direct.data.size() + block_header_bytes(1) < src.size()) {
            block.method = BlockMethod::EntropyRaw;
            block.ctx_bits = 0;
            block.payload_size = static_cast<std::uint32_t>(direct.data.size());
            block.stats = BlockStats{};
            block.stats.literal_bytes = src.size();
            block.streams.push_back(std::move(direct));
            return block;
        }
        block.method = BlockMethod::Store;
        block.raw.assign(src.begin(), src.end());
        block.payload_size = static_cast<std::uint32_t>(src.size());
        block.stats = BlockStats{};
        block.stats.literal_bytes = src.size();
        return block;
    }

    lz::Params params = lz::params_for(level);
    params.max_match = std::min<std::uint32_t>(
        lz::kMaxMatchSearch,
        std::max<std::uint32_t>(4, block_size));

    lz::BlockStreams lz_streams;
    lz::compress(src.data(), src.size(), params, scratch, lz_streams);

    std::vector<std::span<const std::uint8_t>> raw_streams;
    raw_streams.reserve(lz_streams.stream_count());
    raw_streams.emplace_back(lz_streams.ctrl);
    for (const auto& lit : lz_streams.literals) {
        raw_streams.emplace_back(lit);
    }
    raw_streams.emplace_back(lz_streams.len);
    raw_streams.emplace_back(lz_streams.dslot);
    raw_streams.emplace_back(lz_streams.dbytes);
    raw_streams.emplace_back(lz_streams.rep);

    std::vector<EncodedStream> streams;
    streams.reserve(raw_streams.size());
    std::uint64_t lz_payload = 0;
    for (const auto raw : raw_streams) {
        EncodedStream encoded = encode_stream(raw, level, policy);
        lz_payload += encoded.data.size();
        streams.push_back(std::move(encoded));
    }

    block.stats.literal_bytes = lz_streams.literal_count;
    block.stats.match_bytes = lz_streams.match_bytes;
    block.stats.match_count = lz_streams.match_count;
    block.stats.rep_match_count = lz_streams.rep_count;
    block.ctx_bits = lz_streams.ctx_bits;

    const std::uint64_t lz_total = block_header_bytes(streams.size()) + lz_payload;

    // Сравнение с прямой упаковкой блока энтропийным этапом.  Это важно для
    // данных, которые не поддаются LZ, но имеют перекошенную гистограмму
    // байтов.  Порогом служит оценка Хаффмана, точная для заданной
    // гистограммы; кодировать блок второй раз только чтобы отвергнуть
    // результат — пустая работа, а оценка rANS для порога недостаточно надёжна.
    const StreamEstimate raw_est = estimate_stream(src, level, CodecPolicy::Huffman);
    if (raw_est.chosen != EntropyCodec::Store &&
        raw_est.huffman_bytes + block_header_bytes(1) + 8 < lz_total) {
        EncodedStream direct = encode_stream(src, level, policy);
        if (direct.codec != EntropyCodec::Store &&
            direct.data.size() + block_header_bytes(1) + 8 < lz_total) {
            block.method = BlockMethod::EntropyRaw;
            block.ctx_bits = 0;
            block.payload_size = static_cast<std::uint32_t>(direct.data.size());
            block.stats.literal_bytes = src.size();
            block.stats.match_bytes = 0;
            block.stats.match_count = 0;
            block.stats.rep_match_count = 0;
            block.streams.clear();
            block.streams.push_back(std::move(direct));
            return block;
        }
    }

    if (lz_total < src.size() + block_header_bytes(0)) {
        block.method = BlockMethod::Lz;
        block.packed_distances = lz_streams.packed_distances;
        block.payload_size = static_cast<std::uint32_t>(lz_payload);
        block.streams = std::move(streams);
        return block;
    }

    // Сохранение блока — самый безопасный запасной путь для несжимаемых
    // данных.
    block.method = BlockMethod::Store;
    block.ctx_bits = 0;
    block.streams.clear();
    block.raw.assign(src.begin(), src.end());
    block.payload_size = static_cast<std::uint32_t>(src.size());
    block.stats = BlockStats{};
    block.stats.literal_bytes = src.size();
    return block;
}

void collect_block_stats(const EncodedBlock& block, ArchiveStats& stats)
{
    ++stats.blocks;
    switch (block.method) {
    case BlockMethod::Store: ++stats.store_blocks; break;
    case BlockMethod::EntropyRaw: ++stats.entropy_blocks; break;
    case BlockMethod::Lz: ++stats.lz_blocks; break;
    }

    stats.literal_bytes += block.stats.literal_bytes;
    stats.match_bytes += block.stats.match_bytes;
    stats.match_count += block.stats.match_count;
    stats.rep_match_count += block.stats.rep_match_count;

    for (const auto& stream : block.streams) {
        switch (stream.codec) {
        case EntropyCodec::Huffman:
            ++stats.huffman_streams;
            stats.huffman_bytes += stream.data.size();
            break;
        case EntropyCodec::Rans:
            ++stats.rans_streams;
            stats.rans_bytes += stream.data.size();
            break;
        case EntropyCodec::Store:
            ++stats.stored_streams;
            stats.stored_bytes += stream.data.size();
            break;
        case EntropyCodec::None:
            break;
        }
    }
    if (block.method == BlockMethod::Store) {
        ++stats.stored_streams;
        stats.stored_bytes += block.raw.size();
    }
    stats.payload_bytes += block.payload_size;
}

// --------------------------------------------------------------- сериализация

void append_block(std::vector<std::uint8_t>& out, const EncodedBlock& block)
{
    append_u8(out, static_cast<std::uint8_t>(block.method));
    append_u8(out, block.ctx_bits);
    append_u16le(out, static_cast<std::uint16_t>(block.streams.size()));
    append_u32le(out, block.orig_size);
    append_u32le(out, block.payload_size);
    append_u32le(out, block.packed_distances ? 1u : 0u);
    append_u64le(out, block.checksum);
    for (const auto& stream : block.streams) {
        append_u8(out, static_cast<std::uint8_t>(stream.codec));
        append_u8(out, stream.rans_mode);
        append_u16le(out, 0);
        append_u32le(out, stream.raw_size);
        append_u32le(out, static_cast<std::uint32_t>(stream.data.size()));
        append_u32le(out, 0); // зарезервировано: заголовок потока — 16 байт
    }
    if (block.method == BlockMethod::Store) {
        out.insert(out.end(), block.raw.begin(), block.raw.end());
    } else {
        for (const auto& stream : block.streams) {
            out.insert(out.end(), stream.data.begin(), stream.data.end());
        }
    }
}

bool read_exact(std::istream& in, void* data, std::size_t size)
{
    if (size == 0) {
        return true;
    }
    in.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
    return in.good();
}

// Проверяет, что до конца файла действительно есть `need` байт, прежде чем
// вектор потока будет увеличен под заявленный размер.  Иначе крошечный
// обрезанный архив мог бы заставить выделить сотни мегабайт до того, как
// read_exact() обнаружит конец файла.
bool enough_stream_bytes(std::istream& in, std::uint64_t need, std::string& error)
{
    const std::streampos pos = in.tellg();
    if (pos < 0) {
        error = "cannot determine stream position";
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streampos end = in.tellg();
    const bool ok =
        end >= pos &&
        static_cast<std::uint64_t>(end - pos) >= need;
    in.clear();
    in.seekg(pos, std::ios::beg);
    if (!ok) {
        error = "truncated block payload";
        return false;
    }
    if (!in.good()) {
        error = "cannot seek in archive";
        return false;
    }
    return true;
}

bool read_block(std::istream& in, EncodedBlock& block, std::string& error)
{
    std::uint8_t header[kBlockHeaderSize];
    if (!read_exact(in, header, sizeof(header))) {
        error = "truncated block header";
        return false;
    }
    const std::uint8_t* p = header;
    const std::uint8_t* end = header + sizeof(header);
    bool ok = true;
    const auto method = static_cast<BlockMethod>(*p++);
    block.ctx_bits = *p++;
    const std::uint16_t stream_count = read_u16le(p, end, ok);
    block.orig_size = read_u32le(p, end, ok);
    block.payload_size = read_u32le(p, end, ok);
    const std::uint32_t flags = read_u32le(p, end, ok);
    block.checksum = read_u64le(p, end, ok);

    if (!ok || method > BlockMethod::Lz || stream_count > kMaxStreams ||
        block.orig_size > kMaxBlockOrig ||
        block.payload_size > (256u << 20) || block.ctx_bits > 8 ||
        flags > 1u || (flags != 0 && method != BlockMethod::Lz)) {
        error = "invalid block header";
        return false;
    }
    block.method = method;
    block.packed_distances = flags != 0;
    block.streams.clear();
    block.raw.clear();

    if (method == BlockMethod::Store) {
        if (stream_count != 0 || block.payload_size != block.orig_size) {
            error = "invalid stored block";
            return false;
        }
        if (!enough_stream_bytes(in, block.payload_size, error)) {
            error = "truncated stored block";
            return false;
        }
        block.raw.resize(block.payload_size);
        if (!read_exact(in, block.raw.data(), block.raw.size())) {
            error = "truncated stored block";
            return false;
        }
        return true;
    }

    if (stream_count == 0) {
        error = "invalid block stream table";
        return false;
    }

    struct Item {
        EntropyCodec codec;
        std::uint8_t rans_mode;
        std::uint32_t raw_size;
        std::uint32_t comp_size;
    };
    std::vector<Item> items(stream_count);
    std::uint64_t total = 0;
    for (auto& item : items) {
        std::uint8_t sh[kStreamHeaderSize];
        if (!read_exact(in, sh, sizeof(sh))) {
            error = "truncated stream header";
            return false;
        }
        const std::uint8_t* q = sh;
        const std::uint8_t* qe = sh + sizeof(sh);
        bool qok = true;
        const auto codec = static_cast<EntropyCodec>(*q++);
        item.rans_mode = *q++;
        (void)read_u16le(q, qe, qok);
        item.raw_size = read_u32le(q, qe, qok);
        item.comp_size = read_u32le(q, qe, qok);
        if (!qok || codec > EntropyCodec::Rans || item.raw_size > kMaxBlockOrig ||
            item.comp_size > (256u << 20)) {
            error = "invalid stream header";
            return false;
        }
        item.codec = codec;
        total += item.comp_size;
    }
    if (total != block.payload_size) {
        error = "stream table does not match payload size";
        return false;
    }
    if (!enough_stream_bytes(in, block.payload_size, error)) {
        return false;
    }

    block.streams.resize(stream_count);
    for (std::size_t k = 0; k < stream_count; ++k) {
        auto& stream = block.streams[k];
        stream.codec = items[k].codec;
        stream.rans_mode = items[k].rans_mode;
        stream.raw_size = items[k].raw_size;
        stream.data.resize(items[k].comp_size);
        if (!read_exact(in, stream.data.data(), stream.data.size())) {
            error = "truncated stream payload";
            return false;
        }
    }
    return true;
}

struct BlockHeaderInfo {
    BlockMethod method = BlockMethod::Store;
    std::uint32_t orig_size = 0;
    std::uint32_t payload_size = 0;
    std::uint16_t stream_count = 0;
};

// Читает заголовок блока и пропускает его полезную нагрузку, чтобы вызывающий
// код мог обойти архив, не выделяя память под содержимое блоков.
bool skip_block(std::istream& in, std::string& error, BlockHeaderInfo* info = nullptr)
{
    std::uint8_t header[kBlockHeaderSize];
    if (!read_exact(in, header, sizeof(header))) {
        error = "truncated block header";
        return false;
    }
    const std::uint8_t* p = header;
    const std::uint8_t* end = header + sizeof(header);
    bool ok = true;
    const auto method = static_cast<BlockMethod>(*p++);
    const std::uint8_t ctx_bits = *p++;
    const std::uint16_t stream_count = read_u16le(p, end, ok);
    const std::uint32_t orig_size = read_u32le(p, end, ok);
    const std::uint32_t payload_size = read_u32le(p, end, ok);
    const std::uint32_t flags = read_u32le(p, end, ok);
    (void)read_u64le(p, end, ok);
    if (!ok || method > BlockMethod::Lz || stream_count > kMaxStreams ||
        orig_size > kMaxBlockOrig || payload_size > (256u << 20) ||
        ctx_bits > 8 || flags > 1u ||
        (flags != 0 && method != BlockMethod::Lz)) {
        error = "invalid block header while listing";
        return false;
    }
    if (method == BlockMethod::Store) {
        if (stream_count != 0 || payload_size != orig_size) {
            error = "invalid stored block";
            return false;
        }
    } else {
        if (stream_count == 0) {
            error = "invalid block stream table";
            return false;
        }
        if (method == BlockMethod::EntropyRaw && stream_count != 1) {
            error = "invalid entropy block stream count";
            return false;
        }
        if (method == BlockMethod::Lz &&
            stream_count !=
                static_cast<std::uint32_t>(1 + (1u << ctx_bits) + 4)) {
            error = "invalid LZ block stream count";
            return false;
        }
    }
    const std::uint64_t skip = static_cast<std::uint64_t>(stream_count) * kStreamHeaderSize +
                               payload_size;
    in.seekg(static_cast<std::streamoff>(skip), std::ios::cur);
    if (!in.good()) {
        error = "truncated block while listing";
        return false;
    }
    if (info != nullptr) {
        info->method = method;
        info->orig_size = orig_size;
        info->payload_size = payload_size;
        info->stream_count = stream_count;
    }
    return true;
}

bool decode_block(const EncodedBlock& block,
                  std::vector<std::uint8_t>& out,
                  std::string& error)
{
    if (block.method == BlockMethod::EntropyRaw) {
        if (block.streams.size() != 1) {
            error = "entropy block must have one stream";
            return false;
        }
        if (block.streams[0].raw_size != block.orig_size) {
            error = "entropy block stream size mismatch";
            return false;
        }
    } else if (block.method == BlockMethod::Lz) {
        if (block.ctx_bits > 8) {
            error = "invalid LZ context count";
            return false;
        }
        const std::size_t ctx_count = std::size_t{1} << block.ctx_bits;
        if (block.streams.size() != 1 + ctx_count + 4) {
            error = "LZ block stream count mismatch";
            return false;
        }
        // Сумма сырых размеров потоков ограничена размером блока.  Иначе
        // крошечный подделанный LZ-блок с десятками потоков и завышенными
        // raw_size заставил бы decode_stream() выделить гигабайты до того,
        // как декодер LZ обнаружит несоответствие.  Худший корректный поток
        // (литералы + управление + длины + слоты/байты расстояний + индексы
        // rep-совпадений) занимает меньше 2.1 * orig, поэтому запас 3x.
        if (block.orig_size == 0) {
            for (const auto& stream : block.streams) {
                if (stream.raw_size != 0) {
                    error = "empty LZ block has non-empty streams";
                    return false;
                }
            }
        } else {
            const std::uint64_t raw_budget =
                static_cast<std::uint64_t>(block.orig_size) * 3 + 4096;
            std::uint64_t total_raw = 0;
            for (const auto& stream : block.streams) {
                if (total_raw > raw_budget ||
                    stream.raw_size > raw_budget - total_raw) {
                    error = "LZ block streams are larger than the block";
                    return false;
                }
                total_raw += stream.raw_size;
            }
        }
    }

    out.resize(block.orig_size);

    if (block.method == BlockMethod::Store) {
        if (block.raw.size() != block.orig_size) {
            error = "stored block size mismatch";
            return false;
        }
        std::copy(block.raw.begin(), block.raw.end(), out.begin());
    } else if (block.method == BlockMethod::EntropyRaw) {
        if (!decode_stream(block.streams[0], out, error)) {
            return false;
        }
        if (out.size() != block.orig_size) {
            error = "entropy block decoded size mismatch";
            return false;
        }
    } else if (block.method == BlockMethod::Lz) {
        const std::size_t ctx_count = std::size_t{1} << block.ctx_bits;
        std::vector<std::vector<std::uint8_t>> decoded(block.streams.size());
        for (std::size_t k = 0; k < block.streams.size(); ++k) {
            if (!decode_stream(block.streams[k], decoded[k], error)) {
                return false;
            }
        }

        lz::BlockStreams streams;
        streams.ctx_bits = block.ctx_bits;
        streams.packed_distances = block.packed_distances;
        streams.ctrl = std::move(decoded[0]);
        streams.literals.resize(ctx_count);
        for (std::size_t k = 0; k < ctx_count; ++k) {
            streams.literals[k] = std::move(decoded[1 + k]);
        }
        streams.len = std::move(decoded[1 + ctx_count]);
        streams.dslot = std::move(decoded[2 + ctx_count]);
        streams.dbytes = std::move(decoded[3 + ctx_count]);
        streams.rep = std::move(decoded[4 + ctx_count]);

        if (!lz::decompress(streams, block.orig_size, out.data())) {
            error = "LZ stream is invalid";
            return false;
        }
    } else {
        error = "unknown block method";
        return false;
    }

    if (xxh64(out.data(), out.size()) != block.checksum) {
        error = "block checksum mismatch";
        return false;
    }
    return true;
}

// ----------------------------------------------------------- заголовок архива

struct ArchiveHeader {
    std::uint8_t version = kArchiveFormatVersion;
    Level level = Level::Balanced;
    CodecPolicy policy = CodecPolicy::Auto;
    std::uint32_t block_size = 4u << 20;
    std::uint64_t file_count = 0;
    std::uint64_t total_original = 0;
};

std::vector<std::uint8_t> make_archive_header(const ArchiveHeader& header)
{
    std::vector<std::uint8_t> out;
    out.reserve(kArchiveHeaderSize);
    out.insert(out.end(), std::begin(kArchiveMagic), std::end(kArchiveMagic));
    append_u8(out, kArchiveFormatVersion);
    append_u8(out, static_cast<std::uint8_t>(header.level));
    append_u8(out, static_cast<std::uint8_t>(header.policy));
    append_u8(out, 0);
    append_u32le(out, header.block_size);
    append_u64le(out, header.file_count);
    append_u64le(out, header.total_original);
    append_u32le(out, 0);
    const std::uint32_t checksum =
        static_cast<std::uint32_t>(xxh64(out.data(), out.size()));
    append_u32le(out, checksum);
    return out;
}

bool read_archive_header(std::istream& in, ArchiveHeader& header, std::string& error)
{
    std::uint8_t bytes[kArchiveHeaderSize];
    if (!read_exact(in, bytes, sizeof(bytes))) {
        error = "file is shorter than the archive header";
        return false;
    }
    if (std::memcmp(bytes, kArchiveMagic, sizeof(kArchiveMagic)) != 0) {
        error = "not a LZ Archiver archive";
        return false;
    }
    if (bytes[8] < kOldestFormatVersion || bytes[8] > kArchiveFormatVersion) {
        error = "unsupported archive version";
        return false;
    }
    const std::uint8_t* p = bytes;
    const std::uint8_t* end = bytes + sizeof(bytes);
    bool ok = true;
    p += 8;
    header.version = *p++;
    header.level = static_cast<Level>(*p++);
    header.policy = static_cast<CodecPolicy>(*p++);
    (void)*p++;
    header.block_size = read_u32le(p, end, ok);
    header.file_count = read_u64le(p, end, ok);
    header.total_original = read_u64le(p, end, ok);
    (void)read_u32le(p, end, ok);
    const std::uint32_t checksum = read_u32le(p, end, ok);
    if (!ok || checksum != static_cast<std::uint32_t>(xxh64(bytes, 36))) {
        error = "archive header is corrupted";
        return false;
    }
    if (header.level > Level::Maximum || header.policy > CodecPolicy::Store) {
        error = "invalid compression level or codec in archive";
        return false;
    }
    if (header.block_size < (64u << 10) || header.block_size > (64u << 20)) {
        error = "invalid block size in archive";
        return false;
    }
    if (header.file_count > 10'000'000ull) {
        error = "unreasonable file count in archive";
        return false;
    }
    return true;
}

// Проверяет 128-битный хеш, который в версии 4 и новее лежит последними
// 16 байтами файла и покрывает всё, что стоит до него.  Для старых версий
// поля нет, и проверка считается успешной (не применимой).
bool verify_archive_hash(const std::filesystem::path& archive,
                         std::uint8_t version,
                         std::uint64_t file_size,
                         std::string& error)
{
    if (version < kArchiveHashVersion) {
        return true;
    }
    if (file_size < kArchiveHeaderSize + kFooterSize + kArchiveHashSize) {
        error = "archive hash is missing or truncated";
        return false;
    }

    const std::uint64_t hash_offset = file_size - kArchiveHashSize;
    ArchiveHash stored{};
    std::ifstream in(archive, std::ios::binary);
    if (!in) {
        error = "cannot open archive";
        return false;
    }
    in.seekg(static_cast<std::streamoff>(hash_offset), std::ios::beg);
    if (!in || !read_exact(in, stored.data(), stored.size())) {
        error = "cannot read archive hash";
        return false;
    }

    ArchiveHash actual{};
    std::string hash_error;
    if (!lfsr128_hash_file_prefix(archive, hash_offset, actual, hash_error)) {
        error = "cannot verify archive hash: " + hash_error;
        return false;
    }
    if (stored != actual) {
        error = "archive hash mismatch (LFSR-128): archive is corrupted or "
                "was modified";
        return false;
    }
    return true;
}

struct FileHeader {
    std::uint16_t name_len = 0;
    bool is_dir = false;
    bool is_solid_member = false;
    bool is_solid_owner = false;
    bool is_duplicate = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
    std::uint32_t block_count = 0;
    std::uint32_t slice_offset = 0; // смещение члена внутри блока владельца
    std::uint32_t ref_index = 0;    // индекс исходного члена, для дубликатов
    std::string name;
};

std::vector<std::uint8_t> make_file_header(const Entry& entry,
                                           std::uint32_t block_count,
                                           std::uint8_t flags = 0,
                                           std::uint32_t slice_offset = 0,
                                           std::uint32_t ref_index = 0)
{
    std::vector<std::uint8_t> out;
    out.reserve(kFileHeaderSize + entry.name.size());
    append_u16le(out, static_cast<std::uint16_t>(entry.name.size()));
    append_u8(out, static_cast<std::uint8_t>(flags | (entry.is_dir ? kMemberFlagDirectory : 0)));
    append_u8(out, 0);
    append_u64le(out, entry.size);
    append_u64le(out, entry.mtime);
    append_u32le(out, block_count);
    append_u32le(out, slice_offset);
    append_u32le(out, ref_index);
    out.insert(out.end(), entry.name.begin(), entry.name.end());
    return out;
}

bool read_file_header(std::istream& in, FileHeader& header, std::string& error)
{
    std::uint8_t bytes[kFileHeaderSize];
    if (!read_exact(in, bytes, sizeof(bytes))) {
        error = "truncated file header";
        return false;
    }
    const std::uint8_t* p = bytes;
    const std::uint8_t* end = bytes + sizeof(bytes);
    bool ok = true;
    header.name_len = read_u16le(p, end, ok);
    const std::uint8_t flags = *p++;
    (void)*p++;
    header.size = read_u64le(p, end, ok);
    header.mtime = read_u64le(p, end, ok);
    header.block_count = read_u32le(p, end, ok);
    header.slice_offset = read_u32le(p, end, ok);
    header.ref_index = read_u32le(p, end, ok);
    if (!ok || header.name_len == 0 || (flags & ~kMemberFlagMask) != 0) {
        error = "invalid file header";
        return false;
    }
    header.is_dir = (flags & kMemberFlagDirectory) != 0;
    header.is_solid_member = (flags & kMemberFlagSolidMember) != 0;
    header.is_solid_owner = (flags & kMemberFlagSolidOwner) != 0;
    header.is_duplicate = (flags & kMemberFlagDuplicate) != 0;
    if (header.is_dir && (header.is_solid_member || header.is_solid_owner ||
                          header.is_duplicate)) {
        error = "directory entry is marked solid";
        return false;
    }
    if (header.is_solid_member && header.is_solid_owner) {
        error = "member is both a solid owner and a solid slice";
        return false;
    }
    if (header.is_solid_member && header.block_count != 0) {
        error = "solid member carries its own blocks";
        return false;
    }
    if (header.is_duplicate &&
        (header.is_solid_member || header.is_solid_owner || header.block_count != 0)) {
        error = "duplicate member carries its own blocks";
        return false;
    }
    header.name.resize(header.name_len);
    if (!read_exact(in, header.name.data(), header.name.size())) {
        error = "truncated file name";
        return false;
    }
    if (!is_safe_member_name(header.name)) {
        error = "unsafe member name in archive";
        return false;
    }
    if (header.block_count > 10'000'000u) {
        error = "unreasonable block count";
        return false;
    }
    return true;
}

// ------------------------------------------------------------------- прогресс

void report(const ProgressFn& fn, const Progress& progress)
{
    if (fn) {
        fn(progress);
    }
}

// -------------------------------------------------------------- разбор буфера

bool read_block_mem(const std::uint8_t*& p,
                    const std::uint8_t* end,
                    EncodedBlock& block,
                    std::string& error)
{
    if (static_cast<std::size_t>(end - p) < kBlockHeaderSize) {
        error = "truncated block header";
        return false;
    }
    const std::uint8_t* header = p;
    p += kBlockHeaderSize;
    const std::uint8_t* q = header;
    const std::uint8_t* qe = header + kBlockHeaderSize;
    bool ok = true;
    const auto method = static_cast<BlockMethod>(*q++);
    block.ctx_bits = *q++;
    const std::uint16_t stream_count = read_u16le(q, qe, ok);
    block.orig_size = read_u32le(q, qe, ok);
    block.payload_size = read_u32le(q, qe, ok);
    const std::uint32_t flags = read_u32le(q, qe, ok);
    block.checksum = read_u64le(q, qe, ok);
    if (!ok || method > BlockMethod::Lz || stream_count > kMaxStreams ||
        block.orig_size > kMaxBlockOrig ||
        block.payload_size > (256u << 20) || block.ctx_bits > 8 ||
        flags > 1u || (flags != 0 && method != BlockMethod::Lz)) {
        error = "invalid block header";
        return false;
    }
    block.method = method;
    block.packed_distances = flags != 0;
    block.streams.clear();
    block.raw.clear();

    if (method == BlockMethod::Store) {
        if (stream_count != 0 || block.payload_size != block.orig_size ||
            static_cast<std::size_t>(end - p) < block.payload_size) {
            error = "invalid stored block";
            return false;
        }
        block.raw.assign(p, p + block.payload_size);
        p += block.payload_size;
        return true;
    }

    if (stream_count == 0 ||
        static_cast<std::size_t>(end - p) <
            static_cast<std::size_t>(stream_count) * kStreamHeaderSize) {
        error = "truncated stream table";
        return false;
    }
    block.streams.resize(stream_count);

    // Заголовки потоков лежат таблицей перед любыми байтами нагрузки, поэтому
    // сначала читаем всю таблицу и лишь затем копируем полезные нагрузки.
    std::vector<std::uint32_t> comp_sizes(stream_count);
    std::uint64_t total = 0;
    for (std::size_t k = 0; k < stream_count; ++k) {
        const std::uint8_t* sh = p;
        p += kStreamHeaderSize;
        const std::uint8_t* sq = sh;
        const std::uint8_t* sqe = sh + kStreamHeaderSize;
        bool sok = true;
        auto& stream = block.streams[k];
        stream.codec = static_cast<EntropyCodec>(*sq++);
        stream.rans_mode = *sq++;
        (void)read_u16le(sq, sqe, sok);
        stream.raw_size = read_u32le(sq, sqe, sok);
        comp_sizes[k] = read_u32le(sq, sqe, sok);
        if (!sok || stream.codec > EntropyCodec::Rans ||
            stream.raw_size > kMaxBlockOrig || comp_sizes[k] > (256u << 20)) {
            error = "invalid stream header";
            return false;
        }
        total += comp_sizes[k];
    }
    if (total != block.payload_size) {
        error = "stream table does not match payload size";
        return false;
    }
    if (static_cast<std::size_t>(end - p) < block.payload_size) {
        error = "truncated stream payload";
        return false;
    }
    for (std::size_t k = 0; k < stream_count; ++k) {
        auto& stream = block.streams[k];
        stream.data.resize(comp_sizes[k]);
        if (comp_sizes[k] != 0) {
            std::memcpy(stream.data.data(), p, comp_sizes[k]);
            p += comp_sizes[k];
        }
    }
    return true;
}

// ---------------------------------------------------------------- ядро сжатия

// Выполняет fn(i, worker) для всех i < count.  Второй аргумент — номер
// рабочего потока, чтобы вызывающий мог держать по буферу на поток.
template <typename Fn>
void parallel_for(std::size_t count, int threads, Fn&& fn)
{
    if (count == 0) {
        return;
    }
    if (threads <= 1 || count == 1) {
        for (std::size_t i = 0; i < count; ++i) {
            fn(i, std::size_t{0});
        }
        return;
    }
    const int workers = std::min<int>(threads, static_cast<int>(count));
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(workers));
    for (int t = 0; t < workers; ++t) {
        pool.emplace_back([&, t] {
            for (;;) {
                const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= count) {
                    break;
                }
                fn(i, static_cast<std::size_t>(t));
            }
        });
    }
    for (auto& thread : pool) {
        thread.join();
    }
}

struct BlockJob {
    std::vector<std::uint8_t> input;
    EncodedBlock block;
    std::exception_ptr failure;
};

void compress_jobs(std::vector<BlockJob>& jobs,
                   Level level,
                   CodecPolicy policy,
                   std::uint32_t block_size,
                   int threads)
{
    // Таблицы парсера занимают до 20 МиБ на поток, поэтому живут столько же,
    // сколько рабочие потоки: блок берёт их готовыми, а не выделяет и не
    // обнуляет заново.  Ячеек на поток не больше, чем потоков.
    std::vector<lz::Scratchpad> scratches(
        static_cast<std::size_t>(std::max(1, threads)));
    parallel_for(jobs.size(), threads, [&](std::size_t index, std::size_t worker) {
        try {
            BlockJob& job = jobs[index];
            job.block =
                compress_block(job.input, level, policy, block_size, scratches[worker]);
        } catch (...) {
            jobs[index].failure = std::current_exception();
        }
    });
}

bool write_bytes(std::ostream& out, const void* data, std::size_t size)
{
    if (size == 0) {
        return true;
    }
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return out.good();
}

// Пишет блок сразу в поток: в памяти собирается только небольшой заголовок, а
// полезная нагрузка уходит из буферов кодера.  Предыдущая версия сначала
// копировала каждую нагрузку во временный вектор, что без всякой пользы
// удваивало трафик памяти при записи.
bool write_block(std::ostream& out, const EncodedBlock& block)
{
    std::vector<std::uint8_t> header;
    header.reserve(kBlockHeaderSize + kStreamHeaderSize * block.streams.size());
    append_u8(header, static_cast<std::uint8_t>(block.method));
    append_u8(header, block.ctx_bits);
    append_u16le(header, static_cast<std::uint16_t>(block.streams.size()));
    append_u32le(header, block.orig_size);
    append_u32le(header, block.payload_size);
    append_u32le(header, block.packed_distances ? 1u : 0u);
    append_u64le(header, block.checksum);
    for (const auto& stream : block.streams) {
        append_u8(header, static_cast<std::uint8_t>(stream.codec));
        append_u8(header, stream.rans_mode);
        append_u16le(header, 0);
        append_u32le(header, stream.raw_size);
        append_u32le(header, static_cast<std::uint32_t>(stream.data.size()));
        append_u32le(header, 0); // зарезервировано: заголовок потока — 16 байт
    }
    if (!write_bytes(out, header.data(), header.size())) {
        return false;
    }
    if (block.method == BlockMethod::Store) {
        return write_bytes(out, block.raw.data(), block.raw.size());
    }
    for (const auto& stream : block.streams) {
        if (!write_bytes(out, stream.data.data(), stream.data.size())) {
            return false;
        }
    }
    return true;
}

// ------------------------------------------------------------------- проверка

// Отчёт хранит ограниченный список подробностей; счётчики остаются точными,
// даже если архив повреждён в тысячах мест.
constexpr std::size_t kMaxVerifyProblems = 64;
constexpr std::size_t kNoFile = std::numeric_limits<std::size_t>::max();

// Потокобезопасный сборщик проблем, общий для потоков проверки.
struct VerifySink {
    std::mutex mutex;
    std::vector<VerifyProblem> problems;
    std::vector<std::uint8_t> file_bad;
    std::uint64_t total = 0;
    std::uint64_t bad_blocks = 0;
    std::uint64_t bad_file_count = 0;

    void reset(std::size_t file_count) { file_bad.assign(file_count, 0); }

    // `file_index` помечает член как повреждённый (считается один раз);
    // `block_level` увеличивает счётчик повреждённых блоков.
    void add(const std::string& member,
             std::uint64_t block,
             std::uint64_t offset,
             std::string message,
             std::size_t file_index = kNoFile,
             bool block_level = false)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++total;
        if (block_level) {
            ++bad_blocks;
        }
        if (file_index != kNoFile && file_index < file_bad.size() &&
            file_bad[file_index] == 0) {
            file_bad[file_index] = 1;
            ++bad_file_count;
        }
        if (problems.size() < kMaxVerifyProblems) {
            problems.push_back(
                VerifyProblem{member, block, offset, std::move(message)});
        }
    }
};

} // namespace

// -------------------------------------------------------------- пролог чтения

// Взгляд читателя на архив на диске.  Обычный `.lza` читается на месте;
// контейнер Рида–Соломона сначала раскодируется во временный обычный архив,
// чтобы все парсеры ниже работали с одними и теми же байтами и повреждение было
// исправлено до того, как его увидит хоть один из них.  Временный файл удаляет
// деструктор, в том числе на путях ошибок.
struct PreparedArchive {
    std::filesystem::path path;
    std::filesystem::path temporary;
    bool redundancy_container = false;
    std::uint64_t file_bytes = 0; // размер файла на диске вместе с обёрткой
    rs::RecoverReport recovery;

    PreparedArchive() = default;
    PreparedArchive(const PreparedArchive&) = delete;
    PreparedArchive& operator=(const PreparedArchive&) = delete;
    ~PreparedArchive()
    {
        if (!temporary.empty()) {
            std::error_code ec;
            std::filesystem::remove(temporary, ec);
        }
    }
};

namespace {

bool prepare_archive(const std::filesystem::path& archive,
                     PreparedArchive& prepared,
                     const ProgressFn& progress,
                     std::atomic_bool* cancel,
                     std::string& error)
{
    prepared.path = archive;
    std::error_code ec;
    const std::uint64_t size = std::filesystem::file_size(archive, ec);
    if (!ec) {
        prepared.file_bytes = size;
    }

    bool wrapped = false;
    if (!rs::sniff(archive, wrapped, error)) {
        return false;
    }
    if (!wrapped) {
        return true;
    }
    if (!rs::available()) {
        error = "the archive carries Reed-Solomon parity, but this CPU has no "
                "AVX2 support to check and repair it";
        return false;
    }

    prepared.temporary = rs::temporary_path("lza_recover");
    if (!rs::recover_file(archive, prepared.temporary, prepared.recovery, progress,
                          cancel, error)) {
        return false;
    }
    prepared.redundancy_container = true;
    prepared.path = prepared.temporary;
    return true;
}

} // namespace

// ------------------------------------------------------------- файловый архив

bool compress_paths(const std::vector<std::filesystem::path>& inputs,
                    const std::filesystem::path& output,
                    const CompressOptions& options,
                    ArchiveStats& stats,
                    std::string& error)
{
    const auto start = Clock::now();
    stats = ArchiveStats{};
    stats.avx2 = simd::has_avx2();
    stats.threads = resolve_threads(options.threads);

    std::vector<Entry> entries;
    if (!collect_entries(inputs, output, entries, error)) {
        return false;
    }

    // Снятие отпечатков читает дерево заново, поэтому это время I/O.
    const auto hash_start = Clock::now();
    if (options.dedup && !mark_duplicates(entries, stats.threads, error)) {
        return false;
    }
    const double hash_seconds = seconds_since(hash_start);

    std::uint64_t total_original = 0;
    for (const auto& entry : entries) {
        if (!entry.is_dir) {
            total_original += entry.size;
        }
    }
    stats.original_bytes = total_original;
    stats.files = static_cast<std::uint64_t>(
        std::count_if(entries.begin(), entries.end(),
                      [](const Entry& e) { return !e.is_dir; }));
    stats.dirs = static_cast<std::uint64_t>(entries.size()) - stats.files;

    std::error_code ec;
    const auto parent = output.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            error = "cannot create output directory: " + ec.message();
            return false;
        }
    }

    std::filesystem::path temp = output;
    temp += ".tmp";
    std::filesystem::remove(temp, ec);
    ec.clear();

    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot open output archive for writing";
        return false;
    }

    ArchiveHeader header;
    header.level = options.level;
    header.policy = options.policy;
    header.block_size = std::clamp<std::uint32_t>(options.block_size, 64u << 10, 64u << 20);
    header.file_count = entries.size();
    header.total_original = total_original;

    const auto header_bytes = make_archive_header(header);
    if (!write_bytes(out, header_bytes.data(), header_bytes.size())) {
        error = "cannot write archive header";
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
    }

    Progress progress;
    progress.phase = Progress::Phase::Compress;
    progress.input_total = total_original;
    progress.file_count = static_cast<std::uint32_t>(entries.size());
    progress.current_name = entries.front().name;
    report(options.progress, progress);

    const std::uint32_t block_size = header.block_size;
    const auto thread_count = static_cast<std::uint32_t>(std::max(1, stats.threads));
    bool cancelled = false;

    std::uint64_t blocks_done = 0;
    // Полное время, потраченное на открытие, чтение и запись файлов.  Всё
    // остальное — собственно сжатие, упирающееся в CPU; такое разделение
    // показывает, медленный прогон из-за I/O (холодный кеш, антивирус) или
    // из-за компрессора.
    double io_seconds = hash_seconds;

    auto fail = [&]() {
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
    };

    // ---------------------------------------------------------------- единицы
    //
    // Единица — один элемент записи: каталог, файл со своими блоками или
    // сплошная группа (один общий блок плюс мелкие файлы внутри него).
    // Упаковка серий мелких файлов позволяет окну LZ охватывать сразу много
    // файлов вместо перезапуска на каждом члене в 4 KiB.
    struct Unit {
        enum class Kind { Directory, File, Solid, Duplicate } kind = Kind::Directory;
        const Entry* owner = nullptr;
        std::vector<const Entry*> members; // сплошная группа: файлы после владельца
        std::uint32_t block_count = 0;
        std::uint64_t bytes = 0;    // байты нагрузки, вносимые единицей
        std::size_t owner_entry = 0; // индекс `owner` в `entries`
        std::size_t last_entry = 0; // индекс в `entries`, для прогресса
    };

    // Член размером больше половины блока вытеснил бы всё остальное, а блок,
    // уже достаточно большой, ничего не выигрывает от новых соседей.
    const std::uint32_t solid_member_limit =
        std::max<std::uint32_t>(block_size / 2, 4096);
    constexpr std::size_t kSolidMaxMembers = 8192;

    std::vector<Unit> units;
    units.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Entry& entry = entries[i];
        if (entry.is_dir) {
            Unit unit;
            unit.kind = Unit::Kind::Directory;
            unit.owner = &entry;
            unit.owner_entry = i;
            unit.last_entry = i;
            units.push_back(std::move(unit));
            continue;
        }
        if (entry.is_dup) {
            // Байты уже есть в архиве; запись лишь указывает на член, который
            // их несёт.  `bytes` всё равно учитывается в прогрессе, чтобы
            // итог по входу оставался честным.
            Unit unit;
            unit.kind = Unit::Kind::Duplicate;
            unit.owner = &entry;
            unit.owner_entry = i;
            unit.bytes = entry.size;
            unit.last_entry = i;
            units.push_back(std::move(unit));
            continue;
        }
        if (options.solid && entry.size != 0 && entry.size <= solid_member_limit) {
            // Продлеваем последнюю сплошную группу, пропуская записи
            // каталогов: подкаталог не должен разрывать серию мелких файлов.
            bool extended = false;
            for (std::size_t back = units.size(); back-- > 0;) {
                Unit& last = units[back];
                if (last.kind == Unit::Kind::Directory ||
                    last.kind == Unit::Kind::Duplicate) {
                    continue;
                }
                if (last.kind == Unit::Kind::Solid &&
                    last.bytes + entry.size <= block_size &&
                    last.members.size() + 1 < kSolidMaxMembers) {
                    last.members.push_back(&entry);
                    last.bytes += entry.size;
                    last.last_entry = i;
                    extended = true;
                }
                break;
            }
            if (!extended) {
                Unit unit;
                unit.kind = Unit::Kind::Solid;
                unit.owner = &entry;
                unit.owner_entry = i;
                unit.block_count = 1;
                unit.bytes = entry.size;
                unit.last_entry = i;
                units.push_back(std::move(unit));
            }
            continue;
        }
        Unit unit;
        unit.kind = Unit::Kind::File;
        unit.owner = &entry;
        unit.owner_entry = i;
        unit.block_count =
            static_cast<std::uint32_t>((entry.size + block_size - 1) / block_size);
        unit.bytes = entry.size;
        unit.last_entry = i;
        units.push_back(std::move(unit));
    }

    // Сплошная группа из одного члена — просто файл; без флага архив
    // получается аккуратнее, и это ничего не стоит.
    for (Unit& unit : units) {
        if (unit.kind == Unit::Kind::Solid && unit.members.empty()) {
            unit.kind = Unit::Kind::File;
            unit.block_count = 1;
        }
    }

    // Каждый элемент даёт ровно одну запись, но сплошная группа пишет записи
    // своих членов сразу после записи владельца, а дубликат вообще не владеет
    // блоками.  Поэтому индексы элемента и записи расходятся, и запись
    // дубликата должна указывать на запись оригинала, а не на элемент.
    std::vector<std::uint32_t> record_of(entries.size(), 0);
    {
        std::uint32_t record = 0;
        for (const Unit& unit : units) {
            record_of[unit.owner_entry] = record++;
            if (unit.kind == Unit::Kind::Solid) {
                for (const Entry* member : unit.members) {
                    record_of[static_cast<std::size_t>(member - entries.data())] =
                        record++;
                }
            }
        }
    }

    std::uint64_t total_blocks = 0;
    for (const Unit& unit : units) {
        total_blocks += unit.block_count;
    }
    progress.block_count = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(total_blocks, 0xFFFF'FFFFull));

    auto write_job = [&](BlockJob& job) -> bool {
        if (job.failure) {
            try {
                std::rethrow_exception(job.failure);
            } catch (const std::exception& e) {
                error = std::string("compression failed: ") + e.what();
            } catch (...) {
                error = "compression failed";
            }
            return false;
        }
        if (!write_block(out, job.block)) {
            error = "cannot write compressed block";
            return false;
        }
        collect_block_stats(job.block, stats);
        return true;
    };

    std::size_t index = 0;
    while (index < units.size()) {
        if (options.cancel != nullptr && options.cancel->load(std::memory_order_relaxed)) {
            cancelled = true;
            break;
        }

        Unit& first = units[index];

        // Файл с числом блоков больше числа потоков обрабатывается пакетами,
        // чтобы многогигабайтный вход не нужно было держать в памяти целиком.
        if (first.kind == Unit::Kind::File && first.block_count > thread_count) {
            const Entry& entry = *first.owner;
            const std::uint64_t file_start = static_cast<std::uint64_t>(out.tellp());
            const auto file_header = make_file_header(entry, first.block_count);
            if (!write_bytes(out, file_header.data(), file_header.size())) {
                error = "cannot write file header";
                return fail();
            }

            std::ifstream in(entry.path, std::ios::binary);
            if (!in) {
                error = "cannot open input file: " + path_to_utf8(entry.path);
                return fail();
            }

            std::uint64_t remaining = entry.size;
            for (std::uint32_t b = 0; b < first.block_count; b += thread_count) {
                if (options.cancel != nullptr &&
                    options.cancel->load(std::memory_order_relaxed)) {
                    cancelled = true;
                    break;
                }
                const std::uint32_t count =
                    std::min<std::uint32_t>(thread_count, first.block_count - b);
                std::vector<BlockJob> jobs(count);
                std::uint64_t batch_bytes = 0;
                bool read_failed = false;
                const auto read_start = Clock::now();
                for (std::uint32_t k = 0; k < count; ++k) {
                    const std::uint64_t expected =
                        std::min<std::uint64_t>(block_size, remaining);
                    jobs[k].input.resize(static_cast<std::size_t>(expected));
                    if (expected != 0 &&
                        !read_exact(in, jobs[k].input.data(), jobs[k].input.size())) {
                        read_failed = true;
                        break;
                    }
                    remaining -= expected;
                    batch_bytes += expected;
                }
                io_seconds += seconds_since(read_start);
                if (read_failed) {
                    error = "input file changed while reading: " + path_to_utf8(entry.path);
                    return fail();
                }

                compress_jobs(jobs, options.level, options.policy, block_size,
                              stats.threads);

                const auto write_start = Clock::now();
                for (auto& job : jobs) {
                    if (!write_job(job)) {
                        return fail();
                    }
                }
                io_seconds += seconds_since(write_start);

                blocks_done += count;
                progress.input_done += batch_bytes;
                progress.block_index = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(blocks_done, 0xFFFF'FFFFull));
                progress.current_name = entry.name;
                progress.file_index = static_cast<std::uint32_t>(first.last_entry);
                progress.output_done = static_cast<std::uint64_t>(out.tellp());
                progress.elapsed_seconds = seconds_since(start);
                report(options.progress, progress);
            }
            if (cancelled) {
                break;
            }
            if (remaining != 0) {
                error = "input file was truncated while reading";
                return fail();
            }

            FileStat stat;
            stat.name = entry.name;
            stat.original_bytes = entry.size;
            stat.blocks = first.block_count;
            stat.stored_bytes = static_cast<std::uint64_t>(out.tellp()) - file_start;
            stats.file_stats.push_back(std::move(stat));

            progress.output_done = static_cast<std::uint64_t>(out.tellp());
            progress.elapsed_seconds = seconds_since(start);
            report(options.progress, progress);
            ++index;
            continue;
        }

        // Набираем пакет подряд идущих единиц, затем читаем и сжимаем их все
        // параллельно.  Предел по байтам ограничивает буфер, по блокам —
        // длину списка задач; в пакете всегда есть хотя бы одна единица.
        // Пакет должен давать хотя бы по блоку на поток, иначе потоки стоят на
        // барьере, пока один большой блок сжимается в одиночку.
        const std::uint64_t batch_byte_limit = std::max<std::uint64_t>(
            8ull << 20, static_cast<std::uint64_t>(thread_count) * block_size);
        constexpr std::uint64_t kBatchMaxBlocks = 2048;
        std::size_t next = index;
        std::uint64_t batch_bytes = 0;
        std::uint64_t batch_blocks = 0;
        while (next < units.size()) {
            const Unit& unit = units[next];
            if (next > index &&
                (batch_bytes + unit.bytes > batch_byte_limit ||
                 batch_blocks + unit.block_count > kBatchMaxBlocks)) {
                break;
            }
            batch_bytes += unit.bytes;
            batch_blocks += unit.block_count;
            ++next;
        }

        std::vector<BlockJob> jobs(static_cast<std::size_t>(batch_blocks));
        std::size_t job_index = 0;
        bool read_failed = false;
        const auto read_start = Clock::now();
        for (std::size_t u = index; u < next && !read_failed; ++u) {
            Unit& unit = units[u];
            if (unit.kind == Unit::Kind::Directory || unit.block_count == 0) {
                continue;
            }
            if (unit.kind == Unit::Kind::Solid) {
                // Один общий блок: байты владельца, затем байты каждого члена
                // в порядке записей.
                std::vector<std::uint8_t> buffer;
                buffer.reserve(static_cast<std::size_t>(unit.bytes));
                std::vector<const Entry*> files;
                files.reserve(unit.members.size() + 1);
                files.push_back(unit.owner);
                files.insert(files.end(), unit.members.begin(), unit.members.end());
                for (const Entry* file : files) {
                    std::ifstream in(file->path, std::ios::binary);
                    if (!in) {
                        error = "cannot open input file: " + path_to_utf8(file->path);
                        read_failed = true;
                        break;
                    }
                    const std::size_t offset = buffer.size();
                    buffer.resize(offset + static_cast<std::size_t>(file->size));
                    if (file->size != 0 &&
                        !read_exact(in, buffer.data() + offset,
                                    static_cast<std::size_t>(file->size))) {
                        error = "input file changed while reading: " +
                                path_to_utf8(file->path);
                        read_failed = true;
                        break;
                    }
                }
                if (read_failed) {
                    break;
                }
                jobs[job_index++].input = std::move(buffer);
                continue;
            }

            const Entry& entry = *unit.owner;
            std::ifstream in(entry.path, std::ios::binary);
            if (!in) {
                error = "cannot open input file: " + path_to_utf8(entry.path);
                read_failed = true;
                break;
            }
            std::uint64_t remaining = entry.size;
            for (std::uint32_t b = 0; b < unit.block_count; ++b) {
                const std::uint64_t expected =
                    std::min<std::uint64_t>(block_size, remaining);
                BlockJob& job = jobs[job_index++];
                job.input.resize(static_cast<std::size_t>(expected));
                if (expected != 0 &&
                    !read_exact(in, job.input.data(), job.input.size())) {
                    error = "input file changed while reading: " +
                            path_to_utf8(entry.path);
                    read_failed = true;
                    break;
                }
                remaining -= expected;
            }
            if (!read_failed && remaining != 0) {
                error = "input file was truncated while reading";
                read_failed = true;
            }
        }
        if (read_failed) {
            return fail();
        }
        io_seconds += seconds_since(read_start);

        compress_jobs(jobs, options.level, options.policy, block_size, stats.threads);

        // Пишем пакет в порядке архива: каталоги — чистыми записями, файлы —
        // заголовком и своими блоками, сплошные группы — записью владельца,
        // общим блоком и по записи на каждый член.
        job_index = 0;
        const auto write_start = Clock::now();
        for (std::size_t u = index; u < next; ++u) {
            Unit& unit = units[u];
            const std::uint64_t unit_start = static_cast<std::uint64_t>(out.tellp());
            if (unit.kind == Unit::Kind::Directory) {
                const auto header = make_file_header(*unit.owner, 0);
                if (!write_bytes(out, header.data(), header.size())) {
                    error = "cannot write file header";
                    return fail();
                }
                FileStat stat;
                stat.name = unit.owner->name;
                stat.is_dir = true;
                stat.blocks = 0;
                stat.stored_bytes = static_cast<std::uint64_t>(out.tellp()) - unit_start;
                stats.file_stats.push_back(std::move(stat));
                continue;
            }
            if (unit.kind == Unit::Kind::Duplicate) {
                const std::uint32_t ref = record_of[unit.owner->dup_of];
                const auto header = make_file_header(*unit.owner, 0, kMemberFlagDuplicate,
                                                     0, ref);
                if (!write_bytes(out, header.data(), header.size())) {
                    error = "cannot write file header";
                    return fail();
                }
                FileStat stat;
                stat.name = unit.owner->name;
                stat.original_bytes = unit.owner->size;
                stat.blocks = 0;
                stat.stored_bytes = static_cast<std::uint64_t>(out.tellp()) - unit_start;
                stats.file_stats.push_back(std::move(stat));
                ++stats.duplicate_files;
                stats.duplicate_bytes += unit.owner->size;
                continue;
            }
            if (unit.kind == Unit::Kind::File) {
                const auto header = make_file_header(*unit.owner, unit.block_count);
                if (!write_bytes(out, header.data(), header.size())) {
                    error = "cannot write file header";
                    return fail();
                }
                for (std::uint32_t b = 0; b < unit.block_count; ++b) {
                    if (!write_job(jobs[job_index++])) {
                        return fail();
                    }
                }
                FileStat stat;
                stat.name = unit.owner->name;
                stat.original_bytes = unit.owner->size;
                stat.blocks = unit.block_count;
                stat.stored_bytes = static_cast<std::uint64_t>(out.tellp()) - unit_start;
                stats.file_stats.push_back(std::move(stat));
                continue;
            }

            // Сплошная группа: запись владельца несёт общий блок, записи
            // членов — только своё смещение среза.
            const auto owner_header =
                make_file_header(*unit.owner, 1, kMemberFlagSolidOwner, 0);
            if (!write_bytes(out, owner_header.data(), owner_header.size())) {
                error = "cannot write file header";
                return fail();
            }
            if (!write_job(jobs[job_index++])) {
                return fail();
            }
            std::uint32_t slice_offset = static_cast<std::uint32_t>(unit.owner->size);
            for (const Entry* member : unit.members) {
                const auto header =
                    make_file_header(*member, 0, kMemberFlagSolidMember, slice_offset);
                if (!write_bytes(out, header.data(), header.size())) {
                    error = "cannot write file header";
                    return fail();
                }
                slice_offset += static_cast<std::uint32_t>(member->size);
            }

            // Показатель "stored" на файл — пропорциональная доля общего блока;
            // остаток от округления поглощает последний член, чтобы сумма
            // совпадала с реально записанными байтами.
            const std::uint64_t total_stored =
                static_cast<std::uint64_t>(out.tellp()) - unit_start;
            std::vector<const Entry*> files;
            files.reserve(unit.members.size() + 1);
            files.push_back(unit.owner);
            files.insert(files.end(), unit.members.begin(), unit.members.end());
            std::uint64_t assigned = 0;
            for (std::size_t f = 0; f < files.size(); ++f) {
                FileStat stat;
                stat.name = files[f]->name;
                stat.original_bytes = files[f]->size;
                // Члены сплошной группы занимают часть одного общего блока.
                stat.blocks = 1;
                if (f + 1 == files.size() || unit.bytes == 0) {
                    stat.stored_bytes =
                        total_stored > assigned ? total_stored - assigned : 0;
                } else {
                    stat.stored_bytes = static_cast<std::uint64_t>(
                        static_cast<long double>(total_stored) *
                        static_cast<long double>(files[f]->size) /
                        static_cast<long double>(unit.bytes));
                    assigned += stat.stored_bytes;
                }
                stats.file_stats.push_back(std::move(stat));
            }
            ++stats.solid_groups;
            stats.solid_files += static_cast<std::uint64_t>(unit.members.size()) + 1;
        }

        index = next;
        blocks_done += batch_blocks;
        io_seconds += seconds_since(write_start);
        progress.input_done += batch_bytes;
        progress.block_index = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blocks_done, 0xFFFF'FFFFull));
        progress.current_name = units[next - 1].owner->name;
        progress.file_index = static_cast<std::uint32_t>(units[next - 1].last_entry);
        progress.output_done = static_cast<std::uint64_t>(out.tellp());
        progress.elapsed_seconds = seconds_since(start);
        report(options.progress, progress);
    }

    if (cancelled) {
        error = "cancelled";
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
    }

    // Футер.  Для старых читателей он необязателен, но даёт дешёвую проверку
    // усечения и делает файл самоописывающимся.
    std::vector<std::uint8_t> footer;
    footer.insert(footer.end(), std::begin(kFooterMagic), std::end(kFooterMagic));
    append_u64le(footer, stats.original_bytes);
    append_u64le(footer, stats.files);
    append_u64le(footer, stats.blocks);
    append_u64le(footer, stats.payload_bytes);
    if (!write_bytes(out, footer.data(), footer.size())) {
        error = "cannot write archive footer";
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
    }

    out.flush();
    if (!out.good()) {
        error = "failed to flush archive";
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
    }
    out.close();

    std::uint64_t plain_size = std::filesystem::file_size(temp, ec);
    if (ec) {
        error = "cannot determine archive size";
        std::filesystem::remove(temp, ec);
        return false;
    }

    // Хеш версии 4 покрывает заголовок, таблицу членов, блоки и футер, то
    // есть все байты, записанные к этому моменту.  Он дописывается последним
    // 16 байтами и попадает внутрь контейнера Рида–Соломона, если тот включён.
    ArchiveHash archive_hash{};
    std::string hash_error;
    if (!lfsr128_hash_file_prefix(temp, plain_size, archive_hash, hash_error)) {
        error = "cannot compute archive hash: " + hash_error;
        std::filesystem::remove(temp, ec);
        return false;
    }
    {
        std::ofstream hash_out(temp, std::ios::binary | std::ios::app);
        bool hash_written =
            static_cast<bool>(hash_out) &&
            write_bytes(hash_out, archive_hash.data(), archive_hash.size());
        if (hash_written) {
            hash_out.flush();
            hash_written = hash_out.good();
        }
        hash_out.close();
        if (!hash_written) {
            error = "cannot write archive hash";
            std::filesystem::remove(temp, ec);
            return false;
        }
    }
    plain_size += kArchiveHashSize;

    // Необязательная чётность всего файла.  К этому моменту архив уже дописан и
    // сброшен на диск, поэтому обёртка видит только готовый `.lza`; кадры
    // защищают заголовок, таблицу членов и футер ровно так же, как и сжатые
    // данные.
    std::filesystem::path final_temp = temp;
    std::uint64_t archive_size = plain_size;
    if (redundancy_spec(options.redundancy).t != 0) {
        std::filesystem::path coded = output;
        coded += ".rstmp";
        std::filesystem::remove(coded, ec);
        ec.clear();

        const auto protect_start = Clock::now();
        std::uint64_t extra = 0;
        if (!rs::protect_file(temp, coded, options.redundancy, options.progress,
                              options.cancel, extra, error)) {
            std::filesystem::remove(temp, ec);
            std::filesystem::remove(coded, ec);
            return false;
        }
        stats.protect_seconds = seconds_since(protect_start);
        stats.redundancy = options.redundancy;
        stats.redundancy_bytes = extra;

        const auto coded_size = std::filesystem::file_size(coded, ec);
        if (ec) {
            error = "cannot determine the recovery container size";
            std::filesystem::remove(temp, ec);
            std::filesystem::remove(coded, ec);
            return false;
        }
        archive_size = coded_size;
        std::filesystem::remove(temp, ec);
        final_temp = coded;
    }

    stats.archive_bytes = archive_size;
    stats.metadata_bytes =
        archive_size > stats.payload_bytes ? archive_size - stats.payload_bytes : 0;

    std::filesystem::remove(output, ec);
    ec.clear();
    std::filesystem::rename(final_temp, output, ec);
    if (ec) {
        error = "cannot move archive into place: " + ec.message();
        std::filesystem::remove(temp, ec);
        std::filesystem::remove(final_temp, ec);
        return false;
    }

    stats.seconds = seconds_since(start);
    stats.io_seconds = io_seconds;
    progress.input_done = progress.input_total;
    progress.output_done = stats.archive_bytes;
    progress.elapsed_seconds = stats.seconds;
    progress.block_index = progress.block_count;
    report(options.progress, progress);
    return true;
}

// --------------------------------------------------------------------- список

bool list_archive(const std::filesystem::path& archive,
                  std::vector<ArchiveEntryInfo>& entries,
                  std::string& error)
{
    entries.clear();
    PreparedArchive prepared;
    if (!prepare_archive(archive, prepared, ProgressFn{}, nullptr, error)) {
        return false;
    }
    std::ifstream in(prepared.path, std::ios::binary);
    if (!in) {
        error = "cannot open archive";
        return false;
    }
    ArchiveHeader header;
    if (!read_archive_header(in, header, error)) {
        return false;
    }

    for (std::uint64_t i = 0; i < header.file_count; ++i) {
        FileHeader file;
        if (!read_file_header(in, file, error)) {
            return false;
        }
        if (!file.is_dir) {
            for (std::uint32_t b = 0; b < file.block_count; ++b) {
                if (!skip_block(in, error)) {
                    return false;
                }
            }
        }
        entries.push_back(ArchiveEntryInfo{
            file.name, file.is_dir, file.size, file.mtime,
            // У членов сплошной группы нет своих блоков; показываем один,
            // чтобы список оставался осмысленным (их байты — в общем блоке).
            file.is_solid_member ? 1u : file.block_count});
    }
    return true;
}

// ------------------------------------------------------------------- проверка

namespace {

bool verify_prepared(const PreparedArchive& prepared,
                     const VerifyOptions& options,
                     VerifyReport& result,
                     std::string& error)
{
    const auto start = Clock::now();
    result = VerifyReport{};
    result.deep = options.deep;
    result.avx2 = simd::has_avx2();
    const std::filesystem::path& archive = prepared.path;
    result.archive_bytes = prepared.file_bytes;

    // Смещения внутри контейнера относятся к раскодированному архиву, поэтому
    // структурные проверки ниже используют его размер, а не файла на диске.
    std::error_code size_ec;
    const std::uint64_t file_size = std::filesystem::file_size(archive, size_ec);
    if (size_ec) {
        error = "cannot open archive";
        return false;
    }

    if (prepared.redundancy_container) {
        result.redundancy_container = true;
        result.redundancy = prepared.recovery.info.level;
        result.recovery_frames = prepared.recovery.frames;
        result.repaired_frames = prepared.recovery.repaired_frames;
        result.repaired_bytes = prepared.recovery.repaired_bytes;
        result.unreadable_bytes = prepared.recovery.unreadable_bytes;
        result.header_from_trailer = prepared.recovery.info.header_from_trailer;
    }

    std::ifstream in(archive, std::ios::binary);
    if (!in) {
        error = "cannot open archive";
        return false;
    }

    ArchiveHeader header;
    if (!read_archive_header(in, header, error)) {
        // Заголовок — корень всех смещений: без него не остаётся ничего,
        // чему можно доверять в отчёте.
        return false;
    }
    result.version = header.version;
    result.level = header.level;
    result.block_size = header.block_size;
    result.original_bytes = header.total_original;
    const std::uint64_t trailer_size = archive_trailer_size(header.version);

    struct BlockRef {
        std::size_t member = 0;
        std::uint32_t index = 0;
        std::uint64_t offset = 0;
        std::uint32_t orig_size = 0;
    };

    VerifySink sink;
    std::vector<FileHeader> members;
    std::vector<BlockRef> blocks;
    // Каждая запись члена занимает минимум 32 байта заголовка и имя, поэтому
    // размер файла ограничивает число реально возможных членов.  Без этого
    // подделанный заголовок с миллионами членов вызывал бы огромную аллокацию
    // ещё до чтения первого из них.
    const std::uint64_t max_members = file_size / (kFileHeaderSize + 1);
    const std::size_t member_reserve = static_cast<std::size_t>(
        std::min<std::uint64_t>(header.file_count, max_members));
    members.reserve(member_reserve);
    sink.reset(member_reserve);

    std::uint64_t declared_blocks = 0;
    std::uint64_t payload_bytes = 0;
    std::uint64_t total_file_bytes = 0;
    std::uint64_t scanned_files = 0;
    // Ближайший предшествующий владелец сплошной группы: от него члены
    // отсчитывают свой срез, а любая другая запись его сбрасывает.
    std::size_t solid_owner = kNoFile;
    std::uint64_t solid_owner_bytes = 0;
    bool scan_failed = false;
    std::streamoff data_end = 0;

    // Проход 1: последовательно обходим таблицу членов.  Полезные нагрузки
    // блоков пропускаются, поэтому быстрая проверка касается только
    // заголовков; собранные здесь смещения использует глубокий проход.
    for (std::uint64_t index = 0; index < header.file_count; ++index) {
        if (options.cancel != nullptr &&
            options.cancel->load(std::memory_order_relaxed)) {
            result.seconds = seconds_since(start);
            error = "cancelled";
            return false;
        }

        FileHeader file;
        if (!read_file_header(in, file, error)) {
            sink.add({}, index, 0, "file header: " + error);
            error.clear();
            scan_failed = true;
            break;
        }

        const std::size_t member_index = members.size();
        members.push_back(std::move(file));
        const FileHeader& member = members.back();

        std::uint64_t block_sum = 0;
        for (std::uint32_t b = 0; b < member.block_count; ++b) {
            const std::streamoff offset = in.tellg();
            BlockHeaderInfo info;
            std::string block_error;
            if (offset < 0 || !skip_block(in, block_error, &info)) {
                sink.add(member.name, b,
                         offset < 0 ? 0 : static_cast<std::uint64_t>(offset),
                         "block header: " + block_error, member_index);
                scan_failed = true;
                break;
            }
            const std::streamoff after = in.tellg();
            if (after < 0 ||
                static_cast<std::uint64_t>(after) + trailer_size > file_size) {
                sink.add(member.name, b, static_cast<std::uint64_t>(offset),
                         "block payload is truncated", member_index);
                scan_failed = true;
                break;
            }
            block_sum += info.orig_size;
            payload_bytes += info.payload_size;
            ++declared_blocks;
            if (options.deep) {
                blocks.push_back(BlockRef{member_index, b,
                                          static_cast<std::uint64_t>(offset),
                                          info.orig_size});
            }
        }
        if (scan_failed) {
            break;
        }

        if (member.is_dir) {
            if (member.block_count != 0 || member.size != 0) {
                sink.add(member.name, 0, 0, "directory entry carries data",
                         member_index);
            }
            // Каталог завершает любую серию членов сплошной группы.
            solid_owner = kNoFile;
        } else {
            ++scanned_files;
            total_file_bytes += member.size;
            if (member.is_solid_member) {
                // Член сплошной группы: его байты — срез общего блока,
                // принадлежащего ближайшей предшествующей записи владельца.
                if (member.block_count != 0) {
                    sink.add(member.name, 0, 0,
                             "solid member carries its own blocks", member_index);
                } else if (solid_owner == kNoFile) {
                    sink.add(member.name, 0, 0,
                             "solid member has no preceding owner", member_index);
                } else {
                    const std::uint64_t slice_offset = member.slice_offset;
                    if (slice_offset > solid_owner_bytes ||
                        member.size > solid_owner_bytes - slice_offset) {
                        const std::string slice_end =
                            slice_offset > solid_owner_bytes
                                ? std::to_string(slice_offset) + "+" +
                                      std::to_string(member.size)
                                : std::to_string(slice_offset + member.size);
                        sink.add(member.name, 0, 0,
                                 "solid slice ends at " + slice_end +
                                     " bytes, the shared block holds " +
                                     std::to_string(solid_owner_bytes),
                                 member_index);
                    }
                }
            } else if (member.is_solid_owner) {
                if (member.block_count != 1) {
                    sink.add(member.name, 0, 0,
                             "solid owner must carry exactly one block",
                             member_index);
                } else if (block_sum < member.size) {
                    sink.add(member.name, 0, 0,
                             "shared block holds " + std::to_string(block_sum) +
                                 " bytes, the owner alone declares " +
                                 std::to_string(member.size),
                             member_index);
                }
                solid_owner = member_index;
                solid_owner_bytes = block_sum;
            } else if (member.is_duplicate) {
                // У дубликата нет блоков: его байты берутся из более раннего
                // члена, поэтому проверять нужно только ссылку.
                solid_owner = kNoFile;
                if (member.ref_index >= member_index) {
                    sink.add(member.name, 0, 0,
                             "duplicate references a later member", member_index);
                } else if (members[member.ref_index].is_dir ||
                           members[member.ref_index].size != member.size) {
                    sink.add(member.name, 0, 0,
                             "duplicate does not match its original", member_index);
                }
            } else {
                solid_owner = kNoFile;
                if (member.block_count == 0 && member.size != 0) {
                    sink.add(member.name, 0, 0,
                             "file declares " + std::to_string(member.size) +
                                 " bytes but has no blocks",
                             member_index);
                } else if (block_sum != member.size) {
                    sink.add(member.name, 0, 0,
                             "blocks hold " + std::to_string(block_sum) +
                                 " bytes, file declares " +
                                 std::to_string(member.size),
                             member_index);
                }
            }
        }
    }

    if (total_file_bytes != header.total_original) {
        sink.add({}, 0, 0,
                 "member sizes add up to " + std::to_string(total_file_bytes) +
                     " bytes, header declares " +
                     std::to_string(header.total_original),
                 kNoFile);
    }

    // Где кончается цепочка блоков: за ней должен идти ровно один футер.
    if (!scan_failed) {
        data_end = in.tellg();
        if (data_end < 0) {
            sink.add({}, 0, 0, "cannot determine the end of the block data");
        } else {
            const std::uint64_t end = static_cast<std::uint64_t>(data_end);
            if (end > file_size || end + trailer_size > file_size) {
                sink.add({}, 0, end, "archive is truncated: the footer is missing");
            } else if (end + trailer_size < file_size) {
                sink.add({}, 0, end + trailer_size,
                         "archive has " +
                             std::to_string(file_size - end - trailer_size) +
                             " trailing bytes");
            }
        }
    }

    // Значения футера повторяют итоги заголовка и обхода, поэтому любое
    // расхождение означает повреждение футера или описанных им данных.  Если
    // цепочка блоков обойдена успешно, её конец задаёт достоверную позицию
    // футера; иначе берём конец файла.
    bool footer_ok = false;
    const bool have_footer_position = !scan_failed && data_end > 0;
    const std::uint64_t footer_offset =
        have_footer_position
            ? static_cast<std::uint64_t>(data_end)
            : (file_size >= trailer_size ? file_size - trailer_size : 0);

    if (footer_offset + trailer_size > file_size) {
        // Об отсутствующем футере уже сообщила проверка цепочки блоков.
        footer_ok = false;
    } else {
        in.clear();
        in.seekg(static_cast<std::streamoff>(footer_offset), std::ios::beg);
        std::uint8_t footer[kFooterSize];
        if (!in || !read_exact(in, footer, sizeof(footer))) {
            sink.add({}, 0, footer_offset, "cannot read the archive footer");
        } else {
            const std::uint8_t* p = footer;
            const std::uint8_t* end = footer + sizeof(footer);
            bool ok = true;
            const bool magic_ok =
                std::memcmp(p, kFooterMagic, sizeof(kFooterMagic)) == 0;
            p += sizeof(kFooterMagic);
            const std::uint64_t f_original = read_u64le(p, end, ok);
            const std::uint64_t f_files = read_u64le(p, end, ok);
            const std::uint64_t f_blocks = read_u64le(p, end, ok);
            const std::uint64_t f_payload = read_u64le(p, end, ok);

            if (!magic_ok) {
                sink.add({}, 0, footer_offset,
                         "archive footer magic is missing or damaged");
            } else if (!ok) {
                sink.add({}, 0, footer_offset, "archive footer is truncated");
            } else {
                footer_ok = true;
                auto expect = [&](std::uint64_t actual, std::uint64_t expected,
                                  const char* what) {
                    if (actual == expected) {
                        return;
                    }
                    footer_ok = false;
                    sink.add({}, 0, footer_offset,
                             std::string("footer ") + what + " is " +
                                 std::to_string(actual) + ", expected " +
                                 std::to_string(expected));
                };
                expect(f_original, header.total_original, "original size");
                expect(f_files, scanned_files, "file count");
                expect(f_blocks, declared_blocks, "block count");
                expect(f_payload, payload_bytes, "payload size");
            }
        }
        if (footer_offset + trailer_size != file_size) {
            footer_ok = false;
        }
    }

    // Проход 2: декодируем все блоки в несколько потоков.  Каждый поток держит
    // свой дескриптор архива, чтобы чтения не сериализовались на общем потоке.
    std::uint64_t verified_bytes = 0;
    bool aborted = false;
    const int threads = options.deep ? resolve_threads(options.threads) : 0;
    result.threads = threads;

    if (options.deep && !blocks.empty()) {
        std::atomic<std::size_t> next{0};
        std::atomic_bool stop{false};
        std::atomic_bool cancelled{false};
        std::atomic<std::uint64_t> verified{0};
        std::mutex progress_mutex;
        auto last_report = start;

        Progress progress;
        progress.phase = Progress::Phase::Verify;
        progress.input_total = header.total_original;
        progress.output_total = header.total_original;
        progress.file_count = static_cast<std::uint32_t>(header.file_count);
        progress.block_count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(declared_blocks, 0xFFFFFFFFull));
        report(options.progress, progress);

        auto run_worker = [&] {
            try {
            std::ifstream archive_in(archive, std::ios::binary);
            if (!archive_in) {
                sink.add({}, 0, 0, "cannot open archive");
                stop = true;
                return;
            }

            EncodedBlock block;
            std::vector<std::uint8_t> data;
            for (;;) {
                if (stop.load(std::memory_order_relaxed)) {
                    break;
                }
                if (options.cancel != nullptr &&
                    options.cancel->load(std::memory_order_relaxed)) {
                    cancelled = true;
                    stop = true;
                    break;
                }
                const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= blocks.size()) {
                    break;
                }

                const BlockRef& ref = blocks[i];
                const std::string& member_name = members[ref.member].name;
                std::string block_error;
                archive_in.clear();
                archive_in.seekg(static_cast<std::streamoff>(ref.offset), std::ios::beg);
                const bool block_ok = read_block(archive_in, block, block_error) &&
                                      decode_block(block, data, block_error);
                if (!block_ok) {
                    sink.add(member_name, ref.index, ref.offset,
                             block_error.empty() ? "block is damaged" : block_error,
                             ref.member, true);
                } else if (block.orig_size != ref.orig_size) {
                    sink.add(member_name, ref.index, ref.offset,
                             "block decodes to a different size than its header",
                             ref.member, true);
                } else {
                    verified.fetch_add(block.orig_size, std::memory_order_relaxed);
                }

                if (options.progress) {
                    std::lock_guard<std::mutex> lock(progress_mutex);
                    const auto now = Clock::now();
                    if (now - last_report >= std::chrono::milliseconds(50)) {
                        last_report = now;
                        progress.input_done = verified.load(std::memory_order_relaxed);
                        progress.output_done = progress.input_done;
                        progress.block_index = static_cast<std::uint32_t>(
                            std::min<std::size_t>(i + 1, 0xFFFFFFFFull));
                        progress.current_name = member_name;
                        progress.elapsed_seconds = seconds_since(start);
                        report(options.progress, progress);
                    }
                }
            }
            } catch (const std::exception& e) {
                sink.add({}, 0, 0,
                         std::string("verification failed: ") + e.what());
                stop = true;
            } catch (...) {
                sink.add({}, 0, 0, "verification failed: unknown error");
                stop = true;
            }
        };

        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(std::max(threads - 1, 0)));
        for (int t = 1; t < threads; ++t) {
            pool.emplace_back(run_worker);
        }
        run_worker();
        for (auto& thread : pool) {
            thread.join();
        }

        verified_bytes = verified.load();

        if (cancelled.load()) {
            result.seconds = seconds_since(start);
            error = "cancelled";
            return false;
        }
        aborted = stop.load();

        if (!aborted) {
            progress.input_done = verified_bytes;
            progress.output_done = verified_bytes;
            progress.block_index = progress.block_count;
            progress.elapsed_seconds = seconds_since(start);
            report(options.progress, progress);
        }
    }

    // Хеш читает весь архив ещё раз, поэтому проверяем его после прохода по
    // блокам: при повреждении полезной нагрузки первым в отчёте остаётся
    // конкретный дефект блока, а несовпадение хеша его дополняет.
    if (header.version >= kArchiveHashVersion) {
        result.archive_hash_checked = true;
        std::string hash_error;
        if (verify_archive_hash(archive, header.version, file_size, hash_error)) {
            result.archive_hash_ok = true;
        } else {
            const std::uint64_t hash_offset =
                file_size >= kArchiveHashSize ? file_size - kArchiveHashSize : 0;
            sink.add({}, 0, hash_offset, hash_error);
        }
    }

    result.verified_bytes = verified_bytes;
    result.files = 0;
    result.dirs = 0;
    for (const FileHeader& member : members) {
        if (member.is_dir) {
            ++result.dirs;
        } else {
            ++result.files;
        }
    }
    result.blocks = declared_blocks;
    result.payload_bytes = payload_bytes;
    result.bad_blocks = sink.bad_blocks;
    result.bad_files = sink.bad_file_count;
    result.problems_total = sink.total;
    result.footer_ok = footer_ok;
    result.archive_hash_ok =
        result.archive_hash_checked && result.archive_hash_ok;
    result.problems = std::move(sink.problems);
    result.seconds = seconds_since(start);

    result.ok = result.problems_total == 0 && !aborted;
    if (result.ok) {
        error.clear();
        return true;
    }

    if (result.problems_total == 0) {
        error = "verification aborted";
        return false;
    }
    error = "archive integrity check failed: " +
            std::to_string(result.problems_total) + " problem(s)";
    if (!result.problems.empty()) {
        error += " — " + result.problems.front().message;
    }
    return false;
}

} // namespace

bool verify_archive(const std::filesystem::path& archive,
                    const VerifyOptions& options,
                    VerifyReport& result,
                    std::string& error)
{
    PreparedArchive prepared;
    if (!prepare_archive(archive, prepared, options.progress, options.cancel, error)) {
        result = VerifyReport{};
        result.deep = options.deep;
        result.avx2 = simd::has_avx2();
        return false;
    }
    return verify_prepared(prepared, options, result, error);
}

// ----------------------------------------------------------------- извлечение

namespace {

bool extract_prepared(const PreparedArchive& prepared,
                      const std::filesystem::path& destination,
                      const ExtractOptions& options,
                      ArchiveStats& stats,
                      std::string& error)
{
    const auto start = Clock::now();
    stats = ArchiveStats{};
    stats.avx2 = simd::has_avx2();
    const std::filesystem::path& archive = prepared.path;
    stats.archive_bytes = prepared.file_bytes;
    if (prepared.redundancy_container) {
        stats.recovered = true;
        stats.redundancy = prepared.recovery.info.level;
        stats.recovery_frames = prepared.recovery.frames;
        stats.repaired_frames = prepared.recovery.repaired_frames;
        stats.repaired_bytes = prepared.recovery.repaired_bytes;
        stats.unreadable_bytes = prepared.recovery.unreadable_bytes;
        stats.recover_seconds = prepared.recovery.seconds;
        stats.header_from_trailer = prepared.recovery.info.header_from_trailer;
    }

    std::ifstream in(archive, std::ios::binary);
    if (!in) {
        error = "cannot open archive";
        return false;
    }
    ArchiveHeader header;
    if (!read_archive_header(in, header, error)) {
        return false;
    }
    stats.original_bytes = header.total_original;
    stats.files = 0;
    stats.dirs = 0;

    std::error_code size_ec;
    const std::uint64_t archive_size = std::filesystem::file_size(archive, size_ec);
    if (options.verify_archive_hash && header.version >= kArchiveHashVersion) {
        if (size_ec) {
            error = "cannot determine archive size";
            return false;
        }
        std::string hash_error;
        if (!verify_archive_hash(archive, header.version, archive_size, hash_error)) {
            error = hash_error;
            return false;
        }
    }
    const std::uint64_t max_members =
        size_ec ? 0 : archive_size / (kFileHeaderSize + 1);
    const std::size_t member_reserve = static_cast<std::size_t>(
        std::min<std::uint64_t>(header.file_count, max_members));
    const std::uint64_t max_blocks =
        size_ec ? 0 : archive_size / kBlockHeaderSize;

    std::error_code ec;
    if (!destination.empty()) {
        std::filesystem::create_directories(destination, ec);
        if (ec) {
            error = "cannot create destination: " + ec.message();
            return false;
        }
    }

    Progress progress;
    progress.phase = Progress::Phase::Extract;
    progress.input_total = header.total_original;
    progress.output_total = header.total_original;
    progress.file_count = static_cast<std::uint32_t>(header.file_count);
    report(options.progress, progress);

    // Проход 1: обходим архив и запоминаем, где лежит каждый блок.  Полезные
    // нагрузки остаются на диске, чтобы второй проход мог читать и декодировать
    // их из нескольких потоков с независимыми дескрипторами.
    struct Member {
        FileHeader header;
        std::vector<std::uint64_t> blocks; // смещения заголовков блоков
        std::uint64_t block_bytes = 0;     // сумма декодированных размеров блоков
    };

    // Задача — единица работы: она декодирует серию блоков, а затем пишет из
    // результата один или несколько файлов.  Сплошная группа — одна задача,
    // поэтому её общий блок декодируется один раз, а не на каждого члена; копии
    // дедуплицированного файла по той же причине входят в задачу оригинала.
    struct Slice {
        std::size_t member = 0;   // индекс в `members`
        std::uint64_t offset = 0; // где начинается член в декодированных данных
        std::uint64_t size = 0;
    };
    struct Job {
        std::vector<std::uint64_t> blocks;
        std::vector<Slice> slices;
        std::uint64_t bytes = 0; // сколько байтов дают блоки после декодирования
    };

    std::vector<Member> members;
    std::vector<Job> jobs;
    // Какая задача декодирует байты каждого члена и где они начинаются в
    // декодированных данных.  Дубликат переиспользует и то и другое, не
    // сохраняя копию.
    struct Produced {
        std::size_t job = kNoFile;
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
    };
    std::vector<Produced> produced;
    members.reserve(member_reserve);
    jobs.reserve(member_reserve);
    produced.reserve(member_reserve);
    // Задача-владелец блока, общего для следующих за ней членов.
    std::size_t solid_job = kNoFile;

    // Целевые пути не-каталогов.  Два члена с одинаковым путём означали бы два
    // потока, пишущих (и при ошибке удаляющих) один и тот же файл: гонка
    // проявляется и потерей данных, и «успешной» распаковкой мусора.
    std::unordered_set<std::string> destinations;
    destinations.reserve(member_reserve);

    for (std::uint64_t index = 0; index < header.file_count; ++index) {
        if (options.cancel != nullptr &&
            options.cancel->load(std::memory_order_relaxed)) {
            error = "cancelled";
            return false;
        }
        Member member;
        if (!read_file_header(in, member.header, error)) {
            return false;
        }
        if (path_from_utf8(member.header.name).is_absolute()) {
            error = "absolute member path in archive";
            return false;
        }
        member.blocks.reserve(static_cast<std::size_t>(
            std::min<std::uint64_t>(member.header.block_count, max_blocks)));
        for (std::uint32_t b = 0; b < member.header.block_count; ++b) {
            const std::streamoff offset = in.tellg();
            if (offset < 0) {
                error = "cannot read archive position";
                return false;
            }
            BlockHeaderInfo info;
            member.blocks.push_back(static_cast<std::uint64_t>(offset));
            if (!skip_block(in, error, &info)) {
                return false;
            }
            member.block_bytes += info.orig_size;
        }
        const std::size_t member_index = members.size();
        members.push_back(std::move(member));
        const FileHeader& file = members.back().header;

        if (file.is_dir) {
            produced.push_back(Produced{});
            solid_job = kNoFile;
            continue;
        }
        // Проверка дубликатов идёт до запуска рабочих потоков: иначе два файла
        // с одним путём писались бы одновременно.
        if (!destinations
                 .insert(destination_key(destination / path_from_utf8(file.name)))
                 .second) {
            error = "duplicate destination path in archive: " + file.name;
            return false;
        }
        if (file.is_solid_member) {
            if (solid_job == kNoFile) {
                error = "solid member without a preceding owner: " + file.name;
                return false;
            }
            jobs[solid_job].slices.push_back(
                Slice{member_index, file.slice_offset, file.size});
            produced.push_back(
                Produced{solid_job, file.slice_offset, file.size});
            continue;
        }
        if (file.is_duplicate) {
            if (file.ref_index >= member_index) {
                error = "duplicate member references a later member: " + file.name;
                return false;
            }
            const Produced source = produced[file.ref_index];
            if (source.job == kNoFile || members[file.ref_index].header.is_dir) {
                error = "duplicate member references a directory: " + file.name;
                return false;
            }
            if (members[file.ref_index].header.size != file.size) {
                error = "duplicate member has a different size than its original: " +
                        file.name;
                return false;
            }
            // Копия добавляет срез в задачу, которая уже декодирует эти байты,
            // вместо собственной задачи: блок декодируется один раз и пишется
            // в каждый нужный файл.
            jobs[source.job].slices.push_back(
                Slice{member_index, source.offset, source.size});
            // Новый член указывает туда же, куда и запись, на которую он
            // ссылается, поэтому цепочка ссылок всё равно приводит к байтам
            // первой копии, а не к началу общего блока.
            produced.push_back(source);
            solid_job = kNoFile;
            continue;
        }

        Job job;
        job.blocks = std::move(members.back().blocks);
        job.bytes = members.back().block_bytes;
        job.slices.push_back(Slice{member_index, 0, file.size});
        produced.push_back(Produced{jobs.size(), 0, file.size});
        solid_job = file.is_solid_owner ? jobs.size() : kNoFile;
        jobs.push_back(std::move(job));
    }

    // Задача, пишущая файлы целиком, передаёт блоки потоком и по ходу питает
    // каждую копию, что стоит одного открытого дескриптора на копию.  Крайний
    // случай разделяем, чтобы патологический архив (сотни копий одного большого
    // файла) не исчерпал потоки stdio и не заставил держать файл целиком в
    // памяти: лишние копии получают свои задачи, ровно как без объединения.
    // 16 копий на задачу держат 16 × потоков ниже предела stdio в 512 потоков.
    constexpr std::size_t kMaxStreamFiles = 16;
    const std::size_t merged_jobs = jobs.size();
    for (std::size_t i = 0; i < merged_jobs; ++i) {
        const std::vector<Slice>& slices = jobs[i].slices;
        const bool whole = std::all_of(
            slices.begin(), slices.end(), [&](const Slice& slice) {
                return slice.offset == 0 && slice.size == jobs[i].bytes;
            });
        if (!whole || slices.size() <= kMaxStreamFiles) {
            continue;
        }
        const std::vector<std::uint64_t> blocks = jobs[i].blocks;
        const std::uint64_t bytes = jobs[i].bytes;
        const std::vector<Slice> extra(slices.begin() + kMaxStreamFiles,
                                       slices.end());
        jobs[i].slices.resize(kMaxStreamFiles);
        for (const Slice& slice : extra) {
            Job job;
            job.blocks = blocks;
            job.bytes = bytes;
            job.slices.push_back(slice);
            jobs.push_back(std::move(job));
        }
    }

    // Дерево каталогов строится последовательно, поэтому потоки только
    // создают файлы.
    for (const Member& member : members) {
        const std::filesystem::path target =
            destination / path_from_utf8(member.header.name);
        const std::filesystem::path dir =
            member.header.is_dir ? target : target.parent_path();
        if (dir.empty()) {
            continue;
        }
        std::error_code dir_ec;
        std::filesystem::create_directories(dir, dir_ec);
        if (dir_ec && !std::filesystem::is_directory(dir, dir_ec)) {
            error = "cannot create directory: " + dir_ec.message();
            return false;
        }
    }

    stats.file_stats.resize(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) {
        FileStat& file_stat = stats.file_stats[i];
        file_stat.name = members[i].header.name;
        file_stat.is_dir = members[i].header.is_dir;
        file_stat.original_bytes = members[i].header.size;
        // У членов сплошной группы нет своих блоков; они лежат в общем.
        file_stat.blocks =
            members[i].header.is_solid_member ? 1 : members[i].header.block_count;
    }

    const int threads = resolve_threads(options.threads);
    stats.threads = threads;

    std::atomic<std::size_t> next{0};
    std::atomic_bool failed{false};
    std::mutex error_mutex;
    std::mutex progress_mutex;
    std::uint64_t done_bytes = 0;
    std::uint32_t done_files = 0;

    auto fail = [&](std::string message) {
        std::lock_guard<std::mutex> lock(error_mutex);
        if (!failed.exchange(true, std::memory_order_relaxed)) {
            error = std::move(message);
        }
    };

    auto note_progress = [&](const std::string& name, std::uint64_t bytes) {
        if (!options.progress) {
            return;
        }
        std::lock_guard<std::mutex> lock(progress_mutex);
        done_bytes += bytes;
        ++done_files;
        progress.input_done = done_bytes;
        progress.output_done = done_bytes;
        progress.file_index = done_files;
        progress.block_index = done_files;
        progress.current_name = name;
        progress.elapsed_seconds = seconds_since(start);
        report(options.progress, progress);
    };

    // Применяет метку времени, сбрасывает и закрывает файл, затем фиксирует
    // результат.  При любой ошибке возвращает false и удаляет неполный файл.
    auto finish_slice = [&](const Slice& slice,
                            std::unique_ptr<std::FILE, int (*)(std::FILE*)>& out,
                            const std::filesystem::path& target,
                            std::uint64_t written, std::string& job_error) {
        const Member& member = members[slice.member];
        if (job_error.empty() && written != slice.size) {
            job_error = "extracted size mismatch for " + member.header.name;
        }
        if (job_error.empty() && std::fflush(out.get()) != 0) {
            job_error = "failed to flush output file";
        }
        // Метка времени ставится через уже открытый дескриптор: повторное
        // открытие файла ради mtime удваивает накладные расходы на файл.
        bool time_by_path = false;
        if (job_error.empty() && options.restore_times) {
            time_by_path = !set_file_time_handle(out.get(), member.header.mtime);
        }
        if (std::fclose(out.release()) != 0 && job_error.empty()) {
            job_error = "failed to close output file";
        }
        if (!job_error.empty()) {
            std::error_code remove_ec;
            std::filesystem::remove(target, remove_ec);
            return false;
        }
        if (time_by_path) {
            restore_file_time(target, member.header.mtime);
        }
        stats.file_stats[slice.member].stored_bytes = written;
        return true;
    };

    // Создаёт выходной файл для среза с учётом политики перезаписи.
    auto open_slice = [&](const Slice& slice, std::filesystem::path& target,
                          std::unique_ptr<std::FILE, int (*)(std::FILE*)>& out) {
        target = destination / path_from_utf8(members[slice.member].header.name);
        std::error_code file_ec;
        if (!options.overwrite && std::filesystem::exists(target, file_ec)) {
            fail("destination already exists: " + path_to_utf8(target));
            return false;
        }
        // Дескриптор C stdio заметно дешевле в создании, чем std::ofstream,
        // что важно, когда в архиве много мелких файлов: тогда время
        // извлечения определяется созданием файлов.
        out.reset(open_output_file(target));
        if (!out) {
            fail("cannot create output file: " + path_to_utf8(target));
            return false;
        }
        return true;
    };

    auto run_worker = [&] {
        try {
        std::ifstream archive_in(archive, std::ios::binary);
        if (!archive_in) {
            fail("cannot open archive");
            return;
        }

        EncodedBlock block;
        std::vector<std::uint8_t> data;
        std::vector<std::uint8_t> buffer;

        for (;;) {
            if (failed.load(std::memory_order_relaxed)) {
                break;
            }
            if (options.cancel != nullptr &&
                options.cancel->load(std::memory_order_relaxed)) {
                fail("cancelled");
                break;
            }
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) {
                break;
            }

            const Job& job = jobs[i];
            std::string job_error;
            // Задача, все срезы которой покрывают блоки целиком (обычный файл
            // и его копии), идёт блок за блоком и по ходу питает каждый выход:
            // одна декодировка, N файлов.  Всё остальное (сплошная группа или
            // срез файла) нужно буферизовать, потому что несколько файлов
            // вырезаются из одних и тех же декодированных байтов.
            const bool streaming = std::all_of(
                job.slices.begin(), job.slices.end(), [&](const Slice& slice) {
                    return slice.offset == 0 && slice.size == job.bytes;
                });

            if (streaming) {
                struct Sink {
                    Slice slice;
                    std::filesystem::path target;
                    std::unique_ptr<std::FILE, int (*)(std::FILE*)> out;
                };
                std::vector<Sink> sinks;
                sinks.reserve(job.slices.size());
                bool opened = true;
                for (const Slice& slice : job.slices) {
                    Sink sink{slice, {}, {nullptr, &std::fclose}};
                    if (!open_slice(slice, sink.target, sink.out)) {
                        opened = false;
                        break;
                    }
                    sinks.push_back(std::move(sink));
                }
                if (!opened) {
                    // Копию создать не удалось: убираем уже созданные.
                    for (Sink& sink : sinks) {
                        std::fclose(sink.out.release());
                        std::error_code remove_ec;
                        std::filesystem::remove(sink.target, remove_ec);
                    }
                    break;
                }
                std::uint64_t written = 0;
                for (const std::uint64_t offset : job.blocks) {
                    archive_in.clear();
                    archive_in.seekg(static_cast<std::streamoff>(offset),
                                     std::ios::beg);
                    if (!read_block(archive_in, block, job_error) ||
                        !decode_block(block, data, job_error)) {
                        break;
                    }
                    if (data.size() != 0) {
                        for (Sink& sink : sinks) {
                            if (std::fwrite(data.data(), 1, data.size(),
                                            sink.out.get()) != data.size()) {
                                job_error = "cannot write extracted data";
                                break;
                            }
                        }
                        if (!job_error.empty()) {
                            break;
                        }
                    }
                    written += data.size();
                }
                std::size_t finished = 0;
                for (; finished < sinks.size(); ++finished) {
                    Sink& sink = sinks[finished];
                    if (!finish_slice(sink.slice, sink.out, sink.target, written,
                                      job_error)) {
                        break;
                    }
                    note_progress(members[sink.slice.member].header.name,
                                  written);
                }
                // finish_slice уже убрал свой файл; следующие выходы ещё
                // открыты и усечены, поэтому удаляем и их, чтобы рядом с
                // целыми не оставалась недописанная копия.
                for (std::size_t k = finished + 1; k < sinks.size(); ++k) {
                    std::fclose(sinks[k].out.release());
                    std::error_code remove_ec;
                    std::filesystem::remove(sinks[k].target, remove_ec);
                }
                if (!job_error.empty()) {
                    fail(std::move(job_error));
                    break;
                }
                continue;
            }

            buffer.clear();
            buffer.reserve(static_cast<std::size_t>(
                std::min<std::uint64_t>(job.bytes, kMaxInitialReserve)));
            for (const std::uint64_t offset : job.blocks) {
                archive_in.clear();
                archive_in.seekg(static_cast<std::streamoff>(offset),
                                 std::ios::beg);
                if (!read_block(archive_in, block, job_error) ||
                    !decode_block(block, data, job_error)) {
                    break;
                }
                if (buffer.size() > job.bytes ||
                    data.size() > job.bytes - buffer.size()) {
                    job_error = "decoded block data exceeds the expected "
                                "shared block size";
                    break;
                }
                buffer.insert(buffer.end(), data.begin(), data.end());
            }
            if (job_error.empty() && buffer.size() != job.bytes) {
                job_error = "shared block decoded to " +
                            std::to_string(buffer.size()) + " bytes, expected " +
                            std::to_string(job.bytes);
            }

            for (const Slice& slice : job.slices) {
                if (!job_error.empty()) {
                    break;
                }
                if (slice.offset > buffer.size() ||
                    slice.size > buffer.size() - slice.offset) {
                    job_error = "solid slice is outside the shared block: " +
                                members[slice.member].header.name;
                    break;
                }
                std::filesystem::path target;
                std::unique_ptr<std::FILE, int (*)(std::FILE*)> out(nullptr,
                                                                   &std::fclose);
                if (!open_slice(slice, target, out)) {
                    break;
                }
                const std::uint8_t* begin =
                    buffer.data() + static_cast<std::size_t>(slice.offset);
                if (slice.size != 0 &&
                    std::fwrite(begin, 1, static_cast<std::size_t>(slice.size),
                                out.get()) != slice.size) {
                    job_error = "cannot write extracted data";
                }
                if (!finish_slice(slice, out, target, slice.size, job_error)) {
                    break;
                }
                note_progress(members[slice.member].header.name, slice.size);
            }

            if (!job_error.empty()) {
                fail(std::move(job_error));
                break;
            }
        }
        } catch (const std::exception& e) {
            fail(std::string("extraction failed: ") + e.what());
        } catch (...) {
            fail("extraction failed: unknown error");
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(std::max(threads - 1, 0)));
    for (int t = 1; t < threads; ++t) {
        pool.emplace_back(run_worker);
    }
    run_worker();
    for (auto& thread : pool) {
        thread.join();
    }

    if (failed.load(std::memory_order_relaxed)) {
        return false;
    }

    stats.files = 0;
    stats.dirs = 0;
    // Суммируем реально записанные байты, а не объявленный заголовком итог:
    // так самопроверка test_archive() сравнивает две независимо полученные
    // величины, а не одно и то же поле заголовка само с собой.
    stats.original_bytes = 0;
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (members[i].header.is_dir) {
            ++stats.dirs;
        } else {
            ++stats.files;
            stats.original_bytes += stats.file_stats[i].stored_bytes;
        }
    }

    stats.seconds = seconds_since(start);
    progress.input_done = progress.input_total;
    progress.output_done = progress.output_total;
    progress.file_index = progress.file_count;
    progress.elapsed_seconds = stats.seconds;
    report(options.progress, progress);
    return true;
}

} // namespace

bool extract_archive(const std::filesystem::path& archive,
                     const std::filesystem::path& destination,
                     const ExtractOptions& options,
                     ArchiveStats& stats,
                     std::string& error)
{
    PreparedArchive prepared;
    if (!prepare_archive(archive, prepared, options.progress, options.cancel, error)) {
        stats = ArchiveStats{};
        stats.avx2 = simd::has_avx2();
        return false;
    }
    return extract_prepared(prepared, destination, options, stats, error);
}

// ------------------------------------------------------------------- самотест

bool test_archive(const std::filesystem::path& archive,
                  const TestOptions& options,
                  TestReport& report,
                  std::string& error)
{
    const auto start = Clock::now();
    report = TestReport{};
    report.verify.deep = true;
    report.verify.threads = resolve_threads(options.threads);
    report.verify.avx2 = simd::has_avx2();

    VerifyOptions verify_options;
    verify_options.deep = true;
    verify_options.threads = options.threads;
    verify_options.progress = options.progress;
    verify_options.cancel = options.cancel;

    // Раскодируем контейнер восстановления один раз: обе стадии ниже читают один
    // и тот же исправленный обычный архив, поэтому повреждённый сектор
    // исправляется только однажды.
    PreparedArchive prepared;
    if (!prepare_archive(archive, prepared, options.progress, options.cancel, error)) {
        report.seconds = seconds_since(start);
        return false;
    }

    // Стадия 1: глубокая проверка авторитетна для контейнера и каждого блока.
    // Нет смысла писать гигабайты пробных данных из архива, который её уже
    // не прошёл.
    std::string verify_error;
    if (!verify_prepared(prepared, verify_options, report.verify, verify_error)) {
        error = verify_error;
        report.seconds = seconds_since(start);
        return false;
    }

    // Стадия 2: извлекаем в приватный каталог и сравниваем полученное дерево
    // с только что проверенной таблицей членов.
    static std::atomic<std::uint64_t> sequence{0};
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    std::error_code ec;
    const std::filesystem::path temp =
        std::filesystem::temp_directory_path(ec) /
        ("lza_test_" + std::to_string(stamp) + "_" +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
    if (ec) {
        error = "cannot locate the temporary directory";
        report.seconds = seconds_since(start);
        return false;
    }

    // Страж срабатывает и при отмене, и на путях ошибок, поэтому неудачный
    // тест никогда не оставляет недоделанное дерево.
    struct TempTree {
        std::filesystem::path path;
        ~TempTree()
        {
            std::error_code remove_ec;
            std::filesystem::remove_all(path, remove_ec);
        }
    } cleanup{temp};

    ExtractOptions extract_options;
    extract_options.overwrite = true;
    extract_options.restore_times = false;
    // Хеш уже проверен verify_prepared() на этом же подготовленном архиве.
    extract_options.verify_archive_hash = false;
    extract_options.threads = options.threads;
    extract_options.progress = options.progress;
    extract_options.cancel = options.cancel;

    ArchiveStats stats;
    std::string extract_error;
    const bool extracted =
        extract_prepared(prepared, temp, extract_options, stats, extract_error);
    report.extracted = extracted;
    report.extracted_files = stats.files;
    report.extracted_dirs = stats.dirs;
    report.extracted_bytes = stats.original_bytes;
    report.extract_seconds = stats.seconds;
    report.seconds = seconds_since(start);

    if (!extracted) {
        error = extract_error.empty() ? "trial extraction failed" : extract_error;
        return false;
    }

    if (stats.files != report.verify.files || stats.dirs != report.verify.dirs ||
        stats.original_bytes != report.verify.original_bytes) {
        error = "trial extraction produced " + std::to_string(stats.files) +
                " files, " + std::to_string(stats.dirs) + " directories and " +
                std::to_string(stats.original_bytes) +
                " bytes, expected " + std::to_string(report.verify.files) +
                " files, " + std::to_string(report.verify.dirs) + " directories and " +
                std::to_string(report.verify.original_bytes) + " bytes";
        return false;
    }

    report.ok = true;
    error.clear();
    return true;
}

// ------------------------------------------------------------- восстановление

bool repair_archive(const std::filesystem::path& archive,
                    const RepairOptions& options,
                    RepairReport& result,
                    std::string& error)
{
    const auto start = Clock::now();
    result = RepairReport{};

    bool wrapped = false;
    if (!rs::sniff(archive, wrapped, error)) {
        return false;
    }
    if (!wrapped) {
        error = "the archive has no Reed-Solomon container, so there is nothing to repair";
        return false;
    }
    if (!rs::available()) {
        error = "the archive carries Reed-Solomon parity, but this CPU has no "
                "AVX2 support to repair it";
        return false;
    }

    // Кадр, декодировавшийся без ошибок, ничего не стоит перезаписать, поэтому
    // файл заменяется только когда хотя бы одному кадру действительно
    // потребовалось исправление.
    rs::RecoverReport recovery;
    if (!rs::repair_file(archive, recovery, result.rewritten, options.progress,
                         options.cancel, error)) {
        return false;
    }
    result.level = recovery.info.level;
    result.frames = recovery.frames;
    result.repaired_frames = recovery.repaired_frames;
    result.repaired_bytes = recovery.repaired_bytes;
    result.unreadable_bytes = recovery.unreadable_bytes;
    result.header_from_trailer = recovery.info.header_from_trailer;
    result.seconds = seconds_since(start);
    return true;
}

// ----------------------------------------------------------------- API буфера

bool compress_buffer(std::span<const std::uint8_t> input,
                     const CompressOptions& options,
                     std::vector<std::uint8_t>& output,
                     ArchiveStats* stats_ptr,
                     std::string& error)
{
    const auto start = Clock::now();
    ArchiveStats stats;
    stats.avx2 = simd::has_avx2();
    stats.threads = options.threads <= 0 ? 1 : resolve_threads(options.threads);
    stats.original_bytes = input.size();
    stats.files = 1;

    const std::uint32_t block_size =
        std::clamp<std::uint32_t>(options.block_size, 64u << 10, 64u << 20);
    const std::uint32_t block_count = static_cast<std::uint32_t>(
        (input.size() + block_size - 1) / block_size);

    std::vector<BlockJob> jobs(block_count);
    for (std::uint32_t k = 0; k < block_count; ++k) {
        const std::size_t begin = static_cast<std::size_t>(k) * block_size;
        const std::size_t length =
            std::min<std::size_t>(block_size, input.size() - begin);
        jobs[k].input.assign(input.begin() + static_cast<std::ptrdiff_t>(begin),
                            input.begin() + static_cast<std::ptrdiff_t>(begin + length));
    }
    compress_jobs(jobs, options.level, options.policy, block_size, stats.threads);
    for (const auto& job : jobs) {
        if (job.failure) {
            try {
                std::rethrow_exception(job.failure);
            } catch (const std::exception& e) {
                error = std::string("compression failed: ") + e.what();
            } catch (...) {
                error = "compression failed";
            }
            return false;
        }
    }

    output.clear();
    output.reserve(64 + input.size());
    output.insert(output.end(), std::begin(kBufferMagic), std::end(kBufferMagic));
    append_u8(output, kBufferFormatVersion);
    append_u8(output, static_cast<std::uint8_t>(options.level));
    append_u8(output, static_cast<std::uint8_t>(options.policy));
    append_u8(output, 0);
    append_u32le(output, block_size);
    append_u64le(output, input.size());
    append_u32le(output, block_count);
    append_u32le(output, 0);
    const std::uint32_t checksum =
        static_cast<std::uint32_t>(xxh64(output.data(), output.size()));
    append_u32le(output, checksum);
    append_u32le(output, 0);

    for (const auto& job : jobs) {
        append_block(output, job.block);
        collect_block_stats(job.block, stats);
    }

    stats.seconds = seconds_since(start);
    stats.archive_bytes = output.size();
    stats.metadata_bytes =
        output.size() > stats.payload_bytes ? output.size() - stats.payload_bytes : 0;
    if (stats_ptr != nullptr) {
        *stats_ptr = std::move(stats);
    }
    return true;
}

bool decompress_buffer(std::span<const std::uint8_t> input,
                       std::vector<std::uint8_t>& output,
                       std::string& error)
{
    output.clear();
    if (input.size() < 40) {
        error = "buffer is shorter than the header";
        return false;
    }
    if (std::memcmp(input.data(), kBufferMagic, sizeof(kBufferMagic)) != 0) {
        error = "not a LZ Archiver buffer";
        return false;
    }
    const std::uint8_t* p = input.data();
    const std::uint8_t* end = input.data() + input.size();
    if (p[8] < kOldestFormatVersion || p[8] > kBufferFormatVersion) {
        error = "unsupported buffer version";
        return false;
    }
    const std::uint32_t checksum =
        static_cast<std::uint32_t>(xxh64(p, 32));
    const std::uint32_t stored_checksum =
        static_cast<std::uint32_t>(p[32]) |
        (static_cast<std::uint32_t>(p[33]) << 8) |
        (static_cast<std::uint32_t>(p[34]) << 16) |
        (static_cast<std::uint32_t>(p[35]) << 24);
    if (checksum != stored_checksum) {
        error = "buffer header is corrupted";
        return false;
    }
    const std::uint32_t block_size =
        static_cast<std::uint32_t>(p[12]) |
        (static_cast<std::uint32_t>(p[13]) << 8) |
        (static_cast<std::uint32_t>(p[14]) << 16) |
        (static_cast<std::uint32_t>(p[15]) << 24);
    std::uint64_t original_size = 0;
    for (unsigned k = 0; k < 8; ++k) {
        original_size |= static_cast<std::uint64_t>(p[16 + k]) << (8 * k);
    }
    const std::uint32_t block_count =
        static_cast<std::uint32_t>(p[24]) |
        (static_cast<std::uint32_t>(p[25]) << 8) |
        (static_cast<std::uint32_t>(p[26]) << 16) |
        (static_cast<std::uint32_t>(p[27]) << 24);

    if (block_size < (64u << 10) || block_size > (64u << 20) ||
        original_size > (1ull << 40) || block_count > 10'000'000u ||
        original_size >
            static_cast<std::uint64_t>(block_count) * block_size) {
        error = "invalid buffer header";
        return false;
    }

    p += 40;
    // Не резервируем память по одному лишь заявленному размеру: подделанный
    // заголовок с корректной контрольной суммой мог бы запросить гигабайты
    // до того, как обнаружится, что блоки не декодируются.  Вектор вырастет
    // сам, если данные действительно такие большие.
    output.reserve(static_cast<std::size_t>(
        std::min<std::uint64_t>(original_size, kMaxInitialReserve)));
    for (std::uint32_t k = 0; k < block_count; ++k) {
        EncodedBlock block;
        if (!read_block_mem(p, end, block, error)) {
            return false;
        }
        std::vector<std::uint8_t> data;
        if (!decode_block(block, data, error)) {
            return false;
        }
        if (output.size() + data.size() > original_size) {
            error = "decoded data exceeds the declared size";
            return false;
        }
        output.insert(output.end(), data.begin(), data.end());
    }
    if (output.size() != original_size || p != end) {
        error = "decoded size or trailing data mismatch";
        return false;
    }
    return true;
}

} // namespace lza
