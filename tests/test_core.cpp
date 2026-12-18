// Базовые тесты.  Намеренно без зависимостей: всё здесь проверяет компрессор,
// энтропийный слой и формат контейнера напрямую, без Qt.

#include "archive.h"
#include "entropy.h"
#include "fileio.h"
#include "format.h"
#include "huffman/huffman.hpp"
#include "lfsr128_wrap.h"
#include "lz.h"
#include "redundancy.h"
#include "simd.h"
#include "test_check.h"
#include "util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using lza::test::check;

std::vector<std::uint8_t> random_bytes(std::size_t size, std::uint32_t seed = 12345)
{
    std::mt19937 rng(seed);
    std::vector<std::uint8_t> data(size);
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(rng());
    }
    return data;
}

std::vector<std::uint8_t> text_bytes(std::size_t size)
{
    static constexpr std::string_view words[] = {
        "the quick brown fox jumps over the lazy dog. ",
        "compression is a tradeoff between ratio and speed. ",
        "QML Quick Controls Material dark theme; ",
        "lorem ipsum dolor sit amet, consectetur adipiscing elit. ",
        "0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ ",
    };
    std::vector<std::uint8_t> data;
    data.reserve(size);
    std::size_t k = 0;
    while (data.size() < size) {
        const std::string_view word = words[k++ % (sizeof(words) / sizeof(words[0]))];
        data.insert(data.end(), word.begin(), word.end());
    }
    data.resize(size);
    return data;
}

std::vector<std::uint8_t> pattern_bytes(std::size_t size)
{
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>((i * 37u + (i >> 8) * 11u) & 0xFFu);
    }
    return data;
}

std::vector<std::uint8_t> run_bytes(std::size_t size)
{
    std::vector<std::uint8_t> data(size);
    std::size_t i = 0;
    std::uint8_t value = 0;
    while (i < size) {
        const std::size_t run = std::min<std::size_t>(size - i, 1 + (i % 97));
        std::memset(data.data() + i, value, run);
        i += run;
        ++value;
    }
    return data;
}

void test_lz_roundtrip()
{
    struct Sample {
        const char* name;
        std::vector<std::uint8_t> data;
    };
    std::vector<Sample> samples;
    samples.push_back({"empty", {}});
    samples.push_back({"one", {42}});
    samples.push_back({"three", {'a', 'b', 'a'}});
    samples.push_back({"text-1k", text_bytes(1024)});
    samples.push_back({"text-70k", text_bytes(70 * 1024)});
    samples.push_back({"text-1m", text_bytes(1u << 20)});
    samples.push_back({"runs-300k", run_bytes(300 * 1024)});
    samples.push_back({"pattern-200k", pattern_bytes(200 * 1024)});
    samples.push_back({"random-128k", random_bytes(128 * 1024)});

    for (const auto& sample : samples) {
        for (const lza::Level level : {lza::Level::Fast, lza::Level::Balanced,
                                       lza::Level::Maximum}) {
            const lza::lz::Params params = lza::lz::params_for(level);
            lza::lz::BlockStreams streams;
            lza::lz::compress(sample.data.data(), sample.data.size(), params, streams);
            std::vector<std::uint8_t> decoded(sample.data.size());
            const bool ok = lza::lz::decompress(streams, sample.data.size(), decoded.data());
            std::string label = std::string("lz roundtrip ") + sample.name + " " +
                                lza::level_name(level);
            check(ok, label);
            check(decoded == sample.data, label + " bytes");
        }
    }
}

void test_entropy_roundtrip()
{
    struct Sample {
        const char* name;
        std::vector<std::uint8_t> data;
    };
    const std::vector<Sample> samples = {
        {"empty", {}},
        {"one", {7}},
        {"two", {7, 7}},
        {"text", text_bytes(20000)},
        {"random", random_bytes(5000, 7)},
        {"skewed", [] {
             std::vector<std::uint8_t> v(30000);
             std::mt19937 rng(3);
             for (auto& b : v) {
                 b = static_cast<std::uint8_t>(rng() % 5 == 0 ? rng() & 0xFF : 0x41);
             }
             return v;
         }()},
    };

    for (const auto& sample : samples) {
        for (const lza::Level level : {lza::Level::Fast, lza::Level::Balanced,
                                       lza::Level::Maximum}) {
            for (const lza::CodecPolicy policy : {lza::CodecPolicy::Auto,
                                                  lza::CodecPolicy::Huffman,
                                                  lza::CodecPolicy::Rans}) {
                const lza::EncodedStream encoded =
                    lza::encode_stream(sample.data, level, policy);
                std::vector<std::uint8_t> decoded;
                std::string error;
                const bool ok = lza::decode_stream(encoded, decoded, error);
                std::string label = std::string("entropy ") + sample.name + " " +
                                    lza::level_name(level) + " " +
                                    lza::codec_policy_name(policy);
                check(ok, label + ": " + error);
                check(decoded == sample.data, label + " bytes");
            }
        }
    }
}

void test_buffer_roundtrip()
{
    struct Sample {
        const char* name;
        std::vector<std::uint8_t> data;
    };
    std::vector<Sample> samples;
    samples.push_back({"empty", {}});
    samples.push_back({"one", {0xAB}});
    samples.push_back({"short", text_bytes(97)});
    samples.push_back({"text-16k", text_bytes(16 * 1024)});
    samples.push_back({"text-300k", text_bytes(300 * 1024)});
    samples.push_back({"runs-300k", run_bytes(300 * 1024)});
    samples.push_back({"zeros-1m", std::vector<std::uint8_t>(1u << 20, 0)});
    samples.push_back({"random-300k", random_bytes(300 * 1024, 99)});

    for (const auto& sample : samples) {
        for (const lza::Level level : {lza::Level::Store, lza::Level::Fast,
                                       lza::Level::Balanced, lza::Level::Maximum}) {
            for (const lza::CodecPolicy policy : {lza::CodecPolicy::Auto,
                                                  lza::CodecPolicy::Huffman,
                                                  lza::CodecPolicy::Rans,
                                                  lza::CodecPolicy::Store}) {
                lza::CompressOptions options;
                options.level = level;
                options.policy = policy;
                options.threads = 2;
                options.block_size = 128u << 10;

                std::vector<std::uint8_t> compressed;
                lza::ArchiveStats stats;
                std::string error;
                const bool compressed_ok =
                    lza::compress_buffer(sample.data, options, compressed, &stats, error);
                std::string label = std::string("buffer compress ") + sample.name + " " +
                                    lza::level_name(level) + " " +
                                    lza::codec_policy_name(policy);
                check(compressed_ok, label + ": " + error);
                if (!compressed_ok) {
                    continue;
                }
                check(stats.original_bytes == sample.data.size(), label + " stats");

                std::vector<std::uint8_t> decoded;
                const bool decoded_ok =
                    lza::decompress_buffer(compressed, decoded, error);
                check(decoded_ok, label + " decompress: " + error);
                check(decoded == sample.data, label + " bytes");
            }
        }
    }
}

void test_corruption_detection()
{
    const std::vector<std::uint8_t> input = text_bytes(100000);
    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 1;
    options.block_size = 64u << 10;

    std::vector<std::uint8_t> compressed;
    std::string error;
    check(lza::compress_buffer(input, options, compressed, nullptr, error),
          "corruption: compress");
    check(compressed.size() > 8 && compressed[8] == lza::kBufferFormatVersion,
          "corruption: buffer format version unchanged");

    // Переворачиваем бит в полезной нагрузке ближе к концу: контрольная сумма
    // блока обязана это поймать.
    if (compressed.size() > 64) {
        std::vector<std::uint8_t> damaged = compressed;
        damaged[damaged.size() - 20] ^= 0x40;
        std::vector<std::uint8_t> decoded;
        check(!lza::decompress_buffer(damaged, decoded, error),
              "corruption: payload detected");
    }

    // Обрезанный файл тоже не должен приниматься.
    if (compressed.size() > 50) {
        std::vector<std::uint8_t> truncated(compressed.begin(), compressed.end() - 10);
        std::vector<std::uint8_t> decoded;
        check(!lza::decompress_buffer(truncated, decoded, error),
              "corruption: truncation detected");
    }

    // Битая контрольная сумма заголовка отвергается ещё до обращения к блокам.
    std::vector<std::uint8_t> bad_header = compressed;
    bad_header[0] = 'X';
    std::vector<std::uint8_t> decoded;
    check(!lza::decompress_buffer(bad_header, decoded, error),
          "corruption: header detected");
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                     std::istreambuf_iterator<char>());
}

void write_file(const std::filesystem::path& path, const std::vector<std::uint8_t>& data)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
}

// Пересчитывает завершающий LFSR-хеш после ручной правки байтов архива.
void refresh_archive_hash(std::vector<std::uint8_t>& bytes)
{
    if (bytes.size() < lza::kArchiveHashSize) {
        return;
    }
    const std::size_t prefix = bytes.size() - lza::kArchiveHashSize;
    const lza::ArchiveHash hash = lza::lfsr128_hash(
        std::span<const std::uint8_t>(bytes.data(), prefix));
    std::copy(hash.begin(), hash.end(),
              bytes.begin() + static_cast<std::ptrdiff_t>(prefix));
}

// Превращает архив текущей версии в архив старой версии: у старых форматов
// нет завершающего LFSR-хеша, а контрольная сумма заголовка зависит от номера
// версии.
std::vector<std::uint8_t> rewrite_archive_version(std::vector<std::uint8_t> bytes,
                                                  std::uint8_t version)
{
    if (bytes.size() < 40) {
        return bytes;
    }
    if (bytes[8] >= lza::kArchiveHashVersion &&
        version < lza::kArchiveHashVersion &&
        bytes.size() >= lza::kArchiveHashSize) {
        bytes.resize(bytes.size() - lza::kArchiveHashSize);
    }
    bytes[8] = version;
    const std::uint32_t checksum =
        static_cast<std::uint32_t>(lza::xxh64(bytes.data(), 36));
    bytes[36] = static_cast<std::uint8_t>(checksum);
    bytes[37] = static_cast<std::uint8_t>(checksum >> 8);
    bytes[38] = static_cast<std::uint8_t>(checksum >> 16);
    bytes[39] = static_cast<std::uint8_t>(checksum >> 24);
    return bytes;
}

void test_lfsr128_hash()
{
    // Эталонный вектор из lfsr128sum: два полных 512-байтных блока, 16-байтный
    // остаток и байтовый хвост.
    std::vector<std::uint8_t> golden(1037);
    for (std::size_t i = 0; i < golden.size(); ++i) {
        golden[i] = static_cast<std::uint8_t>(i * 97 + 13);
    }
    lza::ArchiveHash expected{};
    const auto put_word = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t b = 0; b < 8; ++b) {
            expected[offset + b] =
                static_cast<std::uint8_t>(value >> (8u * static_cast<unsigned>(b)));
        }
    };
    put_word(0, 13340140972474023059ull);
    put_word(8, 674716480868083227ull);
    check(lza::lfsr128_hash(golden) == expected, "lfsr128: known vector");

    const std::vector<std::uint8_t> empty;
    check(lza::lfsr128_hash(empty) != expected, "lfsr128: empty differs");

    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_lfsr_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const std::vector<std::uint8_t> data = random_bytes((1u << 20) + 12345, 31);
    const std::filesystem::path path = root / "data.bin";
    write_file(path, data);
    std::string error;
    bool prefix_ok = true;
    for (const std::size_t length :
         {std::size_t{0}, std::size_t{1}, std::size_t{511}, std::size_t{512},
          std::size_t{513}, data.size()}) {
        lza::ArchiveHash expected_prefix{};
        lza::ArchiveHash actual_prefix{};
        if (length == data.size()) {
            expected_prefix = lza::lfsr128_hash(data);
        } else if (length == 0) {
            expected_prefix = lza::lfsr128_hash(empty);
        } else {
            expected_prefix = lza::lfsr128_hash(
                std::span<const std::uint8_t>(data.data(), length));
        }
        prefix_ok = prefix_ok &&
                    lza::lfsr128_hash_file_prefix(path, length, actual_prefix,
                                                  error) &&
                    actual_prefix == expected_prefix;
    }
    check(prefix_ok, "lfsr128: streaming file prefix matches one-shot: " + error);

    lza::ArchiveHash unused{};
    check(!lza::lfsr128_hash_file_prefix(path, data.size() + 1, unused, error),
          "lfsr128: file shorter than requested prefix is rejected");

    std::filesystem::remove_all(root, ec);
}

void test_archive_roundtrip()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_core_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "sub", ec);

    const std::vector<std::uint8_t> text = text_bytes(400 * 1024);
    const std::vector<std::uint8_t> random = random_bytes(150 * 1024, 5);
    write_file(root / "input" / "text.txt", text);
    write_file(root / "input" / "sub" / "random.bin", random);
    write_file(root / "input" / "empty.dat", {});
    write_file(root / "input" / lza::path_from_utf8("кириллица.txt"),
               std::vector<std::uint8_t>{'h', 'i'});

    const std::filesystem::path archive = root / "test.lza";
    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 128u << 10;

    lza::ArchiveStats stats;
    std::string error;
    const bool compressed = lza::compress_paths({root / "input"}, archive, options, stats, error);
    check(compressed, "archive: compress: " + error);
    if (!compressed) {
        return;
    }
    check(stats.files == 4, "archive: file count");
    check(stats.original_bytes == text.size() + random.size() + 2, "archive: original bytes");
    check(stats.archive_bytes > 0, "archive: archive bytes");
    check(stats.blocks >= 4, "archive: block count");

    std::vector<lza::ArchiveEntryInfo> entries;
    check(lza::list_archive(archive, entries, error), "archive: list: " + error);
    check(entries.size() == 6, "archive: listed entries (4 files + 2 dirs)");

    lza::ExtractOptions extract;
    extract.overwrite = true;
    extract.restore_times = false;
    lza::ArchiveStats extract_stats;
    const std::filesystem::path destination = root / "output";
    check(lza::extract_archive(archive, destination, extract, extract_stats, error),
          "archive: extract: " + error);

    const std::filesystem::path out = destination / "input";
    check(read_file(out / "text.txt") == text, "archive: text roundtrip");
    check(read_file(out / "sub" / "random.bin") == random, "archive: random roundtrip");
    check(read_file(out / "empty.dat").empty(), "archive: empty roundtrip");
    check(read_file(out / lza::path_from_utf8("кириллица.txt")) ==
              std::vector<std::uint8_t>{'h', 'i'},
          "archive: unicode name roundtrip");
    check(std::filesystem::exists(out / "sub"), "archive: directory restored");
    check(extract_stats.files == 4, "archive: extracted file count");

    // Повторная распаковка без перезаписи обязана отказаться затирать файлы.
    lza::ExtractOptions no_overwrite = extract;
    no_overwrite.overwrite = false;
    lza::ArchiveStats ignored;
    check(!lza::extract_archive(archive, destination, no_overwrite, ignored, error),
          "archive: overwrite protection");

    std::filesystem::remove_all(root, ec);
}

// Мелкие файлы, сжатые по отдельности, перезапускают окно LZ для каждого
// элемента, поэтому серию таких файлов стоит упаковывать в общие блоки.
// Тест проверяет, что упаковка действительно происходит, даёт выигрыш и
// переживает полный цикл.
void test_solid_blocks()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_solid_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "nested", ec);

    constexpr int kSmallFiles = 200;
    std::vector<std::vector<std::uint8_t>> expected;
    expected.reserve(kSmallFiles);
    for (int i = 0; i < kSmallFiles; ++i) {
        std::vector<std::uint8_t> data = text_bytes(4000);
        const std::string label = "file " + std::to_string(i) + "\n";
        data.insert(data.begin(), label.begin(), label.end());
        data.resize(4000);
        // Половина файлов лежит в подкаталоге: запись каталога не должна
        // разрывать серию мелких файлов вокруг неё.
        const std::filesystem::path target =
            i % 2 == 0 ? root / "input" / ("small_" + std::to_string(i) + ".txt")
                       : root / "input" / "nested" / ("small_" + std::to_string(i) + ".txt");
        write_file(target, data);
        expected.push_back(std::move(data));
    }
    // Крупный файл и пустой не должны попадать в solid-группы.
    const std::vector<std::uint8_t> large = random_bytes(300 * 1024, 7);
    write_file(root / "input" / "large.bin", large);
    write_file(root / "input" / "empty.dat", {});

    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 128u << 10;

    lza::ArchiveStats solid_stats;
    std::string error;
    const std::filesystem::path solid_archive = root / "solid.lza";
    check(lza::compress_paths({root / "input"}, solid_archive, options, solid_stats, error),
          "solid: compress: " + error);
    if (!std::filesystem::exists(solid_archive)) {
        return;
    }
    check(solid_stats.solid_groups > 0, "solid: groups were formed");
    check(solid_stats.solid_files == kSmallFiles,
          "solid: every small file joined a group");
    check(solid_stats.files == kSmallFiles + 2, "solid: file count");

    options.solid = false;
    lza::ArchiveStats plain_stats;
    const std::filesystem::path plain_archive = root / "plain.lza";
    check(lza::compress_paths({root / "input"}, plain_archive, options, plain_stats, error),
          "solid: plain compress: " + error);
    check(plain_stats.solid_groups == 0, "solid: disabled leaves no groups");
    check(std::filesystem::file_size(solid_archive) <
              std::filesystem::file_size(plain_archive),
          "solid: shared blocks beat per-file blocks");

    std::vector<lza::ArchiveEntryInfo> entries;
    check(lza::list_archive(solid_archive, entries, error), "solid: list: " + error);
    check(entries.size() == static_cast<std::size_t>(kSmallFiles + 4),
          "solid: listed entries (files + dirs)");
    for (const auto& entry : entries) {
        if (entry.is_dir || entry.size == 0) {
            continue;
        }
        check(entry.blocks >= 1, "solid: every listed file reports a block");
    }

    lza::ExtractOptions extract;
    extract.overwrite = true;
    extract.restore_times = false;
    const std::filesystem::path destination = root / "output";
    lza::ArchiveStats extract_stats;
    check(lza::extract_archive(solid_archive, destination, extract, extract_stats, error),
          "solid: extract: " + error);
    const std::filesystem::path out = destination / "input";
    bool all_match = true;
    for (int i = 0; i < kSmallFiles; ++i) {
        const std::filesystem::path target =
            i % 2 == 0 ? out / ("small_" + std::to_string(i) + ".txt")
                       : out / "nested" / ("small_" + std::to_string(i) + ".txt");
        all_match = all_match && read_file(target) == expected[static_cast<std::size_t>(i)];
    }
    check(all_match, "solid: every sliced member roundtrips");
    check(read_file(out / "large.bin") == large, "solid: large file roundtrip");
    check(read_file(out / "empty.dat").empty(), "solid: empty file roundtrip");
    check(extract_stats.files == kSmallFiles + 2, "solid: extracted file count");

    lza::VerifyOptions verify_options;
    verify_options.deep = true;
    verify_options.threads = 2;
    lza::VerifyReport verify_report;
    check(lza::verify_archive(solid_archive, verify_options, verify_report, error),
          "solid: verify: " + error);
    check(verify_report.files == kSmallFiles + 2, "solid: verified file count");

    lza::TestOptions test_options;
    test_options.threads = 2;
    lza::TestReport test_report;
    check(lza::test_archive(solid_archive, test_options, test_report, error),
          "solid: self-test: " + error);
    check(test_report.extracted_files == static_cast<std::uint64_t>(kSmallFiles + 2),
          "solid: self-test extracted every file");

    // Обычный архив тоже должен остаться читаемым: это раскладка формата 1.
    lza::ArchiveStats plain_extract_stats;
    const std::filesystem::path plain_destination = root / "plain_output";
    check(lza::extract_archive(plain_archive, plain_destination, extract,
                               plain_extract_stats, error),
          "solid: plain extract: " + error);
    check(read_file(plain_destination / "input" / "large.bin") == large,
          "solid: plain archive roundtrip");

    std::filesystem::remove_all(root, ec);
}

// Файл, побайтово повторяющий предыдущий, хранится как ссылка на тот элемент,
// а не как вторая копия.  Ссылка должна пережить оба порядка записей: копию
// обычного многоблочного файла и копию мелкого файла из solid-группы (где
// индекс записи оригинала отличается от индекса элемента).
void test_dedup()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_dedup_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "nested", ec);

    // Больше блока: копия становится записью-дубликатом, а не срезом.
    const std::vector<std::uint8_t> large = random_bytes(300 * 1024, 21);
    write_file(root / "input" / "large.bin", large);
    write_file(root / "input" / "nested" / "large_copy.bin", large);

    // Мелкие файлы образуют solid-группу; копия одного из них исключается из
    // группы и ссылается на свой оригинал.
    std::vector<std::vector<std::uint8_t>> small;
    small.reserve(20);
    for (int i = 0; i < 20; ++i) {
        std::vector<std::uint8_t> data = text_bytes(3000);
        const std::string label = "small " + std::to_string(i) + "\n";
        data.insert(data.begin(), label.begin(), label.end());
        data.resize(3000);
        write_file(root / "input" / ("small_" + std::to_string(i) + ".txt"), data);
        small.push_back(std::move(data));
    }
    write_file(root / "input" / "nested" / "small_7_copy.txt", small[7]);
    // Пустым файлам нечем делиться: оба остаются обычными записями.
    write_file(root / "input" / "empty_a.dat", {});
    write_file(root / "input" / "empty_b.dat", {});

    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 64u << 10;

    std::string error;
    lza::ArchiveStats dedup_stats;
    const std::filesystem::path dedup_archive = root / "dedup.lza";
    check(lza::compress_paths({root / "input"}, dedup_archive, options, dedup_stats, error),
          "dedup: compress: " + error);
    check(dedup_stats.duplicate_files == 2, "dedup: two files were referenced");
    check(dedup_stats.duplicate_bytes == large.size() + small[7].size(),
          "dedup: referenced bytes");

    options.dedup = false;
    lza::ArchiveStats plain_stats;
    const std::filesystem::path plain_archive = root / "plain.lza";
    check(lza::compress_paths({root / "input"}, plain_archive, options, plain_stats, error),
          "dedup: plain compress: " + error);
    check(plain_stats.duplicate_files == 0, "dedup: disabled references nothing");
    check(std::filesystem::file_size(dedup_archive) <
              std::filesystem::file_size(plain_archive),
          "dedup: a reference beats a second copy");

    std::vector<lza::ArchiveEntryInfo> entries;
    check(lza::list_archive(dedup_archive, entries, error), "dedup: list: " + error);
    std::size_t referenced = 0;
    for (const auto& entry : entries) {
        if (!entry.is_dir && entry.size != 0 && entry.blocks == 0) {
            ++referenced;
        }
    }
    check(referenced == 2, "dedup: listed duplicates report no blocks");

    lza::ExtractOptions extract;
    extract.overwrite = true;
    extract.restore_times = false;
    const std::filesystem::path destination = root / "output";
    lza::ArchiveStats extract_stats;
    check(lza::extract_archive(dedup_archive, destination, extract, extract_stats, error),
          "dedup: extract: " + error);
    const std::filesystem::path out = destination / "input";
    check(read_file(out / "large.bin") == large, "dedup: original roundtrip");
    check(read_file(out / "nested" / "large_copy.bin") == large,
          "dedup: duplicate roundtrip");
    bool small_match = true;
    for (int i = 0; i < 20; ++i) {
        small_match = small_match &&
                      read_file(out / ("small_" + std::to_string(i) + ".txt")) ==
                          small[static_cast<std::size_t>(i)];
    }
    check(small_match, "dedup: solid members roundtrip");
    check(read_file(out / "nested" / "small_7_copy.txt") == small[7],
          "dedup: duplicate of a solid member roundtrips");
    check(read_file(out / "empty_a.dat").empty() &&
              read_file(out / "empty_b.dat").empty(),
          "dedup: empty files roundtrip");
    check(extract_stats.files == 25, "dedup: extracted file count");

    // Копии сверх лимита дескрипторов на одно задание всё равно должны
    // читаться верно: распаковщик делит такое задание, а не открывает файл
    // на каждую копию.
    std::filesystem::create_directories(root / "many", ec);
    const std::vector<std::uint8_t> shared = random_bytes(40 * 1024, 77);
    for (int i = 0; i < 20; ++i) {
        write_file(root / "many" / ("copy_" + std::to_string(i) + ".bin"), shared);
    }
    options.dedup = true;
    lza::ArchiveStats many_stats;
    const std::filesystem::path many_archive = root / "many.lza";
    check(lza::compress_paths({root / "many"}, many_archive, options, many_stats, error),
          "dedup: many copies compress: " + error);
    check(many_stats.duplicate_files == 19,
          "dedup: every extra copy is a reference");
    lza::ArchiveStats many_extract;
    const std::filesystem::path many_out = root / "many_out";
    check(lza::extract_archive(many_archive, many_out, extract, many_extract, error),
          "dedup: many copies extract: " + error);
    bool many_match = true;
    for (int i = 0; i < 20; ++i) {
        many_match = many_match && read_file(many_out / "many" /
                                             ("copy_" + std::to_string(i) + ".bin")) ==
                                      shared;
    }
    check(many_match, "dedup: many copies roundtrip");

    // При выключенной перезаписи копия, которую не удалось создать, должна
    // утянуть за собой всё задание: никакого недописанного оригинала рядом
    // с отвергнутой копией.
    const std::filesystem::path blocked = root / "blocked";
    std::filesystem::create_directories(blocked / "input" / "nested", ec);
    write_file(blocked / "input" / "nested" / "large_copy.bin", {'x'});
    lza::ExtractOptions no_overwrite;
    no_overwrite.overwrite = false;
    no_overwrite.restore_times = false;
    lza::ArchiveStats blocked_stats;
    check(!lza::extract_archive(dedup_archive, blocked, no_overwrite, blocked_stats,
                                error),
          "dedup: extract refuses an existing destination");
    check(error.find("already exists") != std::string::npos,
          "dedup: extract reports the existing destination");
    check(read_file(blocked / "input" / "nested" / "large_copy.bin") ==
              std::vector<std::uint8_t>{'x'},
          "dedup: the existing file is left alone");
    check(!std::filesystem::exists(blocked / "input" / "large.bin", ec),
          "dedup: the original of a refused copy is removed");

    lza::VerifyOptions verify_options;
    verify_options.deep = true;
    verify_options.threads = 2;
    lza::VerifyReport verify_report;
    check(lza::verify_archive(dedup_archive, verify_options, verify_report, error),
          "dedup: verify: " + error);
    check(verify_report.files == 25, "dedup: verified file count");

    lza::TestOptions test_options;
    test_options.threads = 2;
    lza::TestReport test_report;
    check(lza::test_archive(dedup_archive, test_options, test_report, error),
          "dedup: self-test: " + error);
    check(test_report.extracted_files == 25, "dedup: self-test extracted every file");

    // Архивы, созданные до дедупликации, должны остаться читаемыми.  Версии 1
    // и 2 различаются только флагами записей, поэтому архив, записанный без
    // solid-упаковки и без дубликатов, — корректная старая нагрузка; достаточно
    // убрать хеш версии 4, перештамповать версию в заголовке (и её контрольную
    // сумму) и прочитать.
    const std::vector<std::uint8_t> bytes = read_file(plain_archive);
    check(bytes.size() > 40, "dedup: plain archive has a header");
    for (std::uint8_t version : {std::uint8_t{1}, std::uint8_t{2}}) {
        const std::vector<std::uint8_t> patched =
            rewrite_archive_version(bytes, version);
        const std::filesystem::path old_archive =
            root / ("old_v" + std::to_string(version) + ".lza");
        write_file(old_archive, patched);
        const std::string label = "dedup: v" + std::to_string(version);
        lza::ArchiveStats old_stats;
        const std::filesystem::path old_destination =
            root / ("old_v" + std::to_string(version));
        check(lza::extract_archive(old_archive, old_destination, extract, old_stats, error),
              label + " extract: " + error);
        check(read_file(old_destination / "input" / "large.bin") == large,
              label + " roundtrip");
        check(read_file(old_destination / "input" / "nested" / "large_copy.bin") == large,
              label + " copy roundtrip");
    }

    std::filesystem::remove_all(root, ec);
}

// Отмена должна быстро останавливать прогон, удалять частичный архив и не
// влиять на следующий запуск.  Корпус занимает больше одной партии сжатия в
// 8 MiB, поэтому флаг действительно попадает в середину работы.
void test_cancellation()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_cancel_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input", ec);

    constexpr int kChunks = 24;
    for (int i = 0; i < kChunks; ++i) {
        write_file(root / "input" / ("chunk_" + std::to_string(i) + ".bin"),
                   text_bytes(512 * 1024));
    }

    std::atomic_bool cancel{false};
    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 128u << 10;
    options.cancel = &cancel;
    options.progress = [&cancel](const lza::Progress& progress) {
        if (progress.input_done > 0) {
            cancel.store(true, std::memory_order_relaxed);
        }
    };

    lza::ArchiveStats stats;
    std::string error;
    const std::filesystem::path archive = root / "cancelled.lza";
    check(!lza::compress_paths({root / "input"}, archive, options, stats, error),
          "cancel: compression stops");
    check(error == "cancelled", "cancel: compression reports cancellation");
    check(!std::filesystem::exists(archive), "cancel: no archive is left behind");
    std::filesystem::path temp = archive;
    temp += ".tmp";
    check(!std::filesystem::exists(temp), "cancel: temporary file removed");

    // Целый архив, чтобы проверить отмену в обратную сторону.
    lza::CompressOptions full;
    full.level = lza::Level::Balanced;
    full.threads = 2;
    full.block_size = 128u << 10;
    lza::ArchiveStats full_stats;
    check(lza::compress_paths({root / "input"}, archive, full, full_stats, error),
          "cancel: reference archive: " + error);

    cancel.store(true, std::memory_order_relaxed);
    lza::ExtractOptions extract;
    extract.restore_times = false;
    extract.cancel = &cancel;
    lza::ArchiveStats extract_stats;
    const std::filesystem::path destination = root / "output";
    check(!lza::extract_archive(archive, destination, extract, extract_stats, error),
          "cancel: extraction stops");
    check(error == "cancelled", "cancel: extraction reports cancellation");
    check(!std::filesystem::exists(destination / "input" / "chunk_0.bin"),
          "cancel: extraction wrote nothing");

    // Снятия флага должно хватить, чтобы снова запуститься на том же архиве.
    cancel.store(false, std::memory_order_relaxed);
    check(lza::extract_archive(archive, destination, extract, extract_stats, error),
          "cancel: cleared flag extracts: " + error);
    check(std::filesystem::exists(destination / "input" / "chunk_0.bin"),
          "cancel: cleared flag writes files");

    std::filesystem::remove_all(root, ec);
}

// Возвращает смещение байта в середине полезной нагрузки первого блока или
// npos, если нагрузки в архиве нет.  Тест использует это, чтобы повредить
// блок, не затрагивая заголовки.
std::size_t middle_of_first_payload(const std::vector<std::uint8_t>& data)
{
    if (data.size() < 40) {
        return std::string::npos;
    }
    auto u16 = [&](std::size_t p) {
        return static_cast<std::uint32_t>(data[p] | (data[p + 1] << 8));
    };
    auto u32 = [&](std::size_t p) {
        return static_cast<std::uint32_t>(data[p]) |
               (static_cast<std::uint32_t>(data[p + 1]) << 8) |
               (static_cast<std::uint32_t>(data[p + 2]) << 16) |
               (static_cast<std::uint32_t>(data[p + 3]) << 24);
    };
    auto u64 = [&](std::size_t p) {
        return static_cast<std::uint64_t>(u32(p)) |
               (static_cast<std::uint64_t>(u32(p + 4)) << 32);
    };

    const std::uint64_t files = u64(16);
    std::size_t pos = 40;
    for (std::uint64_t i = 0; i < files && pos + 32 <= data.size(); ++i) {
        const std::uint32_t name_len = u16(pos);
        const std::uint32_t blocks = u32(pos + 20);
        pos += 32 + name_len;
        for (std::uint32_t b = 0; b < blocks; ++b) {
            if (pos + 24 > data.size()) {
                return std::string::npos;
            }
            const std::uint32_t streams = u16(pos + 2);
            const std::uint32_t payload = u32(pos + 8);
            const std::size_t payload_start = pos + 24 + 16 * streams;
            if (payload >= 8 && payload_start + payload <= data.size()) {
                return payload_start + payload / 2;
            }
            pos = payload_start + payload;
        }
    }
    return std::string::npos;
}

void test_archive_hash()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_archive_hash_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "sub", ec);

    const std::vector<std::uint8_t> text = text_bytes(300 * 1024);
    const std::vector<std::uint8_t> random = random_bytes(90 * 1024, 91);
    write_file(root / "input" / "text.txt", text);
    write_file(root / "input" / "sub" / "random.bin", random);

    const std::filesystem::path archive = root / "v4.lza";
    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 64u << 10;
    lza::ArchiveStats stats;
    std::string error;
    check(lza::compress_paths({root / "input"}, archive, options, stats, error),
          "archive hash: compress: " + error);
    if (!std::filesystem::exists(archive)) {
        return;
    }

    const std::vector<std::uint8_t> bytes = read_file(archive);
    check(bytes.size() > 40 + 36 + lza::kArchiveHashSize,
          "archive hash: archive has header, footer and hash");
    check(bytes[8] == lza::kArchiveFormatVersion,
          "archive hash: version 4 on disk");
    check(bytes.size() >= lza::kArchiveHashSize + 36 &&
              std::memcmp(bytes.data() + bytes.size() - lza::kArchiveHashSize - 36,
                          "LZAE", 4) == 0,
          "archive hash: footer sits right before the hash");

    lza::ArchiveHash stored{};
    std::copy(bytes.end() - static_cast<std::ptrdiff_t>(lza::kArchiveHashSize),
              bytes.end(), stored.begin());
    const std::size_t prefix = bytes.size() - lza::kArchiveHashSize;
    const lza::ArchiveHash expected = lza::lfsr128_hash(
        std::span<const std::uint8_t>(bytes.data(), prefix));
    check(stored == expected, "archive hash: suffix covers all preceding bytes");

    std::vector<lza::ArchiveEntryInfo> entries;
    check(lza::list_archive(archive, entries, error) && entries.size() >= 3,
          "archive hash: list does not reject v4: " + error);

    lza::VerifyOptions deep;
    deep.threads = 2;
    lza::VerifyReport report;
    check(lza::verify_archive(archive, deep, report, error),
          "archive hash: deep verify: " + error);
    check(report.version == lza::kArchiveFormatVersion,
          "archive hash: report names version");
    check(report.archive_hash_checked && report.archive_hash_ok,
          "archive hash: deep verify confirms hash");

    lza::VerifyOptions quick;
    quick.deep = false;
    lza::VerifyReport quick_report;
    check(lza::verify_archive(archive, quick, quick_report, error),
          "archive hash: quick verify: " + error);
    check(quick_report.archive_hash_checked && quick_report.archive_hash_ok,
          "archive hash: quick verify confirms hash");

    const std::filesystem::path out = root / "out";
    lza::ExtractOptions extract;
    extract.threads = 2;
    extract.restore_times = false;
    lza::ArchiveStats extract_stats;
    check(lza::extract_archive(archive, out, extract, extract_stats, error),
          "archive hash: extract: " + error);
    check(read_file(out / "input" / "text.txt") == text &&
              read_file(out / "input" / "sub" / "random.bin") == random,
          "archive hash: extracted files match");

    const auto has_hash_problem = [](const lza::VerifyReport& value) {
        for (const lza::VerifyProblem& problem : value.problems) {
            if (problem.message.find("archive hash") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    // Повреждено само поле хеша: футер цел, но архив больше не проходит
    // проверку целостности; извлечение тоже обязано остановиться.
    std::vector<std::uint8_t> bad_hash = bytes;
    bad_hash.back() ^= 0x01;
    const std::filesystem::path bad_hash_path = root / "bad_hash.lza";
    write_file(bad_hash_path, bad_hash);
    lza::VerifyReport bad_hash_report;
    check(!lza::verify_archive(bad_hash_path, quick, bad_hash_report, error),
          "archive hash: changed hash detected");
    check(bad_hash_report.footer_ok, "archive hash: footer itself still valid");
    check(bad_hash_report.archive_hash_checked && !bad_hash_report.archive_hash_ok,
          "archive hash: mismatch flag cleared");
    check(has_hash_problem(bad_hash_report),
          "archive hash: mismatch is described");

    lza::ArchiveStats bad_hash_stats;
    std::string hash_extract_error;
    check(!lza::extract_archive(bad_hash_path, root / "bad_hash_out", extract,
                                bad_hash_stats, hash_extract_error),
          "archive hash: extraction rejects changed hash");
    check(hash_extract_error.find("archive hash") != std::string::npos,
          "archive hash: extraction error names hash: " + hash_extract_error);

    lza::ExtractOptions unchecked = extract;
    unchecked.verify_archive_hash = false;
    lza::ArchiveStats unchecked_stats;
    check(lza::extract_archive(bad_hash_path, root / "unchecked_out", unchecked,
                               unchecked_stats, error),
          "archive hash: extract option skips the check: " + error);

    // Повреждён байт футера: он не входит ни в один блок, поэтому без
    // LFSR-хеша извлечение бы его не заметило.
    std::vector<std::uint8_t> bad_footer = bytes;
    bad_footer[bad_footer.size() - lza::kArchiveHashSize - 1] ^= 0xFF;
    const std::filesystem::path bad_footer_path = root / "bad_footer_hash.lza";
    write_file(bad_footer_path, bad_footer);
    lza::VerifyReport bad_footer_report;
    check(!lza::verify_archive(bad_footer_path, quick, bad_footer_report, error),
          "archive hash: footer damage still detected");
    check(!bad_footer_report.archive_hash_ok &&
              has_hash_problem(bad_footer_report),
          "archive hash: footer damage breaks the archive hash");
    check(!lza::extract_archive(bad_footer_path, root / "bad_footer_out", extract,
                                bad_hash_stats, hash_extract_error),
          "archive hash: extraction rejects damaged footer");
    check(hash_extract_error.find("archive hash") != std::string::npos,
          "archive hash: footer extraction error names hash");

    // Повреждена полезная нагрузка блока: и блок, и общий хеш это видят.
    const std::size_t payload_at = middle_of_first_payload(bytes);
    check(payload_at != std::string::npos, "archive hash: payload located");
    if (payload_at != std::string::npos) {
        std::vector<std::uint8_t> bad_payload = bytes;
        bad_payload[payload_at] ^= 0x5A;
        const std::filesystem::path bad_payload_path = root / "bad_payload.lza";
        write_file(bad_payload_path, bad_payload);
        lza::VerifyReport payload_quick;
        check(!lza::verify_archive(bad_payload_path, quick, payload_quick, error),
              "archive hash: quick verify rejects payload damage");
        check(!payload_quick.archive_hash_ok && has_hash_problem(payload_quick),
              "archive hash: payload damage reported by hash");
        lza::VerifyReport payload_deep;
        check(!lza::verify_archive(bad_payload_path, deep, payload_deep, error),
              "archive hash: deep verify rejects payload damage");
        check(payload_deep.bad_blocks >= 1 && !payload_deep.archive_hash_ok,
              "archive hash: both block and archive hash catch damage");
        check(!lza::extract_archive(bad_payload_path, root / "bad_payload_out",
                                    extract, bad_hash_stats, hash_extract_error),
              "archive hash: extraction rejects payload damage");
    }

    // Архив версии 3 без LFSR-хеша должен читаться, проверяться и
    // распаковываться по-старому.
    const std::vector<std::uint8_t> old_bytes = rewrite_archive_version(bytes, 3);
    check(old_bytes.size() == bytes.size() - lza::kArchiveHashSize,
          "archive hash: v3 archive has no hash suffix");
    const std::filesystem::path old_archive = root / "old_v3.lza";
    write_file(old_archive, old_bytes);
    check(lza::list_archive(old_archive, entries, error) && entries.size() >= 3,
          "archive hash: old v3 lists: " + error);
    lza::VerifyReport old_report;
    check(lza::verify_archive(old_archive, deep, old_report, error),
          "archive hash: old v3 verifies: " + error);
    check(old_report.ok && old_report.footer_ok &&
              !old_report.archive_hash_checked && !old_report.archive_hash_ok,
          "archive hash: old v3 has no hash check");
    lza::VerifyReport old_quick;
    check(lza::verify_archive(old_archive, quick, old_quick, error) &&
              !old_quick.archive_hash_checked,
          "archive hash: old v3 quick verify");
    const std::filesystem::path old_out = root / "old_out";
    lza::ArchiveStats old_stats;
    check(lza::extract_archive(old_archive, old_out, extract, old_stats, error),
          "archive hash: old v3 extracts: " + error);
    check(read_file(old_out / "input" / "text.txt") == text &&
              read_file(old_out / "input" / "sub" / "random.bin") == random,
          "archive hash: old v3 contents match");

    std::filesystem::remove_all(root, ec);
}

void test_verification()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_verify_tests";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "sub", ec);

    const std::vector<std::uint8_t> text = text_bytes(64 * 1024);
    const std::vector<std::uint8_t> random = random_bytes(8 * 1024, 11);
    write_file(root / "input" / "text.txt", text);
    write_file(root / "input" / "sub" / "data.bin", random);
    write_file(root / "input" / "zero.dat", {});

    std::string error;
    std::filesystem::path balanced_archive;
    for (lza::Level level : {lza::Level::Store, lza::Level::Fast,
                             lza::Level::Balanced, lza::Level::Maximum}) {
        const std::string label = std::string("verify: ") + lza::level_name(level);
        const std::filesystem::path archive =
            root / (std::string("verify_") + lza::level_name(level) + ".lza");
        if (level == lza::Level::Balanced) {
            balanced_archive = archive;
        }

        lza::CompressOptions options;
        options.level = level;
        options.threads = 2;
        options.block_size = 32u << 10;
        lza::ArchiveStats stats;
        if (!lza::compress_paths({root / "input"}, archive, options, stats, error)) {
            check(false, label + " compress: " + error);
            continue;
        }

        lza::VerifyOptions verify;
        lza::VerifyReport report;
        check(lza::verify_archive(archive, verify, report, error),
              label + " deep: " + error);
        check(report.ok, label + " deep ok");
        check(report.footer_ok, label + " footer ok");
        check(report.files == 3, label + " file count");
        check(report.dirs == 2, label + " directory count");
        check(report.blocks == stats.blocks, label + " block count");
        check(report.problems_total == 0 && report.problems.empty(),
              label + " no problems");
        check(report.verified_bytes == report.original_bytes,
              label + " all bytes verified");
        check(report.original_bytes == text.size() + random.size(),
              label + " original bytes");
        check(report.archive_bytes == stats.archive_bytes, label + " archive bytes");

        verify.deep = false;
        lza::VerifyReport quick;
        check(lza::verify_archive(archive, verify, quick, error),
              label + " quick: " + error);
        check(quick.ok && quick.footer_ok, label + " quick ok");
        check(quick.archive_hash_checked && quick.archive_hash_ok,
              label + " quick checks archive hash");
        check(quick.verified_bytes == 0, label + " quick skips payloads");
    }

    if (balanced_archive.empty()) {
        check(false, "verify: balanced archive missing");
        std::filesystem::remove_all(root, ec);
        return;
    }

    const std::vector<std::uint8_t> good = read_file(balanced_archive);
    check(good.size() > 64, "verify: archive has a block and a footer");

    // Портим три байта в середине полезной нагрузки первого блока: заголовок
    // остаётся целым, поэтому заметить это может только глубокая проверка.
    const std::size_t payload_at = middle_of_first_payload(good);
    check(payload_at != std::string::npos, "verify: payload located");
    if (payload_at == std::string::npos) {
        std::filesystem::remove_all(root, ec);
        return;
    }
    std::vector<std::uint8_t> corrupt = good;
    for (std::size_t delta : {0u, 1u, 2u}) {
        if (payload_at + delta < corrupt.size() - 36) {
            corrupt[payload_at + delta] ^= 0xFF;
        }
    }
    const std::filesystem::path corrupt_path = root / "corrupt_payload.lza";
    write_file(corrupt_path, corrupt);

    lza::VerifyOptions deep;
    lza::VerifyReport deep_report;
    check(!lza::verify_archive(corrupt_path, deep, deep_report, error),
          "verify: payload corruption detected");
    check(deep_report.problems_total >= 1, "verify: damaged block reported");
    check(deep_report.bad_blocks >= 1, "verify: bad block counted");
    check(deep_report.bad_files >= 1, "verify: bad file counted");
    check(!deep_report.problems.empty(), "verify: problem described");
    if (!deep_report.problems.empty()) {
        const std::string& message = deep_report.problems.front().message;
        check(message.find("checksum") != std::string::npos ||
                  message.find("stream") != std::string::npos ||
                  message.find("size") != std::string::npos,
              "verify: damage explained");
    }
    check(deep_report.footer_ok, "verify: footer still readable");
    check(deep_report.archive_hash_checked && !deep_report.archive_hash_ok,
          "verify: archive hash mismatch reported");

    lza::VerifyOptions quick;
    quick.deep = false;
    lza::VerifyReport quick_report;
    check(!lza::verify_archive(corrupt_path, quick, quick_report, error),
          "verify: quick mode catches archive hash mismatch");
    check(quick_report.archive_hash_checked && !quick_report.archive_hash_ok,
          "verify: quick hash mismatch flag");
    check(quick_report.bad_blocks == 0 && quick_report.verified_bytes == 0,
          "verify: quick mode still skips block decoding");

    // Полный самотест совмещает глубокую проверку с пробной распаковкой;
    // повреждённый архив должен остановиться до записи чего-либо.
    lza::TestOptions test_options;
    test_options.threads = 2;
    lza::TestReport corrupt_test;
    check(!lza::test_archive(corrupt_path, test_options, corrupt_test, error),
          "verify: self-test rejects damage");
    check(corrupt_test.verify.problems_total >= 1,
          "verify: self-test reports damage");
    check(!corrupt_test.extracted, "verify: self-test skips extraction");

    lza::TestReport test_report;
    check(lza::test_archive(balanced_archive, test_options, test_report, error),
          "verify: self-test passes: " + error);
    check(test_report.ok, "verify: self-test ok");
    check(test_report.extracted, "verify: self-test extracted");
    check(test_report.verify.ok, "verify: self-test verified");
    check(test_report.extracted_files == test_report.verify.files,
          "verify: self-test file count");
    check(test_report.extracted_dirs == test_report.verify.dirs,
          "verify: self-test directory count");
    check(test_report.extracted_bytes == test_report.verify.original_bytes,
          "verify: self-test byte count");

    // Обрезание убирает трейлер и хвост последнего блока.
    std::vector<std::uint8_t> truncated(good.begin(), good.end() - 12);
    const std::filesystem::path truncated_path = root / "truncated.lza";
    write_file(truncated_path, truncated);
    lza::VerifyReport truncated_report;
    check(!lza::verify_archive(truncated_path, deep, truncated_report, error),
          "verify: truncation detected");
    check(!truncated_report.footer_ok, "verify: truncated footer");
    check(truncated_report.problems_total > 0, "verify: truncation described");

    // Повреждённая магия трейлера — структурная проблема в обоих режимах.
    std::vector<std::uint8_t> bad_footer = good;
    bad_footer[bad_footer.size() - 36] ^= 0xFF;
    const std::filesystem::path bad_footer_path = root / "bad_footer.lza";
    write_file(bad_footer_path, bad_footer);
    lza::VerifyReport footer_report;
    check(!lza::verify_archive(bad_footer_path, deep, footer_report, error),
          "verify: footer damage detected");
    check(!footer_report.footer_ok, "verify: footer flag cleared");

    // Байты после корректного трейлера означают, что архив дописали.
    std::vector<std::uint8_t> trailing = good;
    trailing.insert(trailing.end(), {0, 1, 2, 3});
    const std::filesystem::path trailing_path = root / "trailing.lza";
    write_file(trailing_path, trailing);
    lza::VerifyReport trailing_report;
    check(!lza::verify_archive(trailing_path, deep, trailing_report, error),
          "verify: trailing bytes detected");
    check(!trailing_report.footer_ok, "verify: trailing footer not ok");

    // Повреждённый заголовок делает сканирование невозможным: списка блоков
    // для отчёта просто нет.
    std::vector<std::uint8_t> bad_header = good;
    bad_header[10] ^= 0xFF;
    const std::filesystem::path bad_header_path = root / "bad_header.lza";
    write_file(bad_header_path, bad_header);
    lza::VerifyReport header_report;
    check(!lza::verify_archive(bad_header_path, deep, header_report, error),
          "verify: header damage detected");
    check(header_report.problems.empty(), "verify: header damage is fatal");

    std::filesystem::remove_all(root, ec);
}

void test_checksum()
{
    check(lza::xxh64("", 0) == lza::xxh64("", 0), "xxh64 deterministic");
    check(lza::xxh64("abc", 3) != lza::xxh64("abd", 3), "xxh64 distinguishes");
    check(lza::xxh64("abc", 3) == 0x44BC2CF5AD770999ull, "xxh64 known vector");

    // Потоковый режим должен совпадать с одноразовым при любых границах кусков.
    const std::vector<std::uint8_t> data = random_bytes(10000, 42);
    lza::Xxh64 streaming;
    std::size_t offset = 0;
    std::size_t step = 1;
    while (offset < data.size()) {
        const std::size_t take = std::min(step, data.size() - offset);
        streaming.update(data.data() + offset, take);
        offset += take;
        step = step * 3 + 1;
    }
    check(streaming.digest() == lza::xxh64(data.data(), data.size()),
          "xxh64 streaming equals one-shot");
}

void test_simd()
{
    const std::vector<std::uint8_t> a = pattern_bytes(4096);
    std::vector<std::uint8_t> b = a;
    check(lza::simd::match_len(a.data(), b.data(), a.size()) == a.size(),
          "simd: full match length");
    b[777] ^= 1;
    check(lza::simd::match_len(a.data(), b.data(), a.size()) == 777,
          "simd: first difference");
    check(lza::simd::match_len(a.data(), b.data(), 100) == 100,
          "simd: bounded match length");

    // Перекрывающиеся копирования для набора расстояний и длин.
    for (std::size_t distance : {1u, 2u, 3u, 7u, 8u, 15u, 31u, 32u, 63u, 64u}) {
        std::vector<std::uint8_t> buffer(2048);
        for (std::size_t i = 0; i < buffer.size(); ++i) {
            buffer[i] = static_cast<std::uint8_t>(i);
        }
        std::vector<std::uint8_t> expected = buffer;
        for (std::size_t i = 1024; i < expected.size(); ++i) {
            expected[i] = expected[i - distance];
        }
        lza::simd::copy_match(buffer.data() + 1024, distance, 1024);
        check(buffer == expected, "simd: overlapping copy");
    }
    std::printf("SIMD backend: %s\n", lza::simd::backend_name());
}

// ---------------------------------------------------------- избыточность

// Переворачивает диапазон байт на месте; повреждение наносится так, как выглядит
// плохой сектор — сплошной участок неверных байт.
void flip_bytes(const std::filesystem::path& path, std::uint64_t offset, std::size_t count)
{
    std::vector<std::uint8_t> bytes = read_file(path);
    for (std::size_t i = 0; i < count && offset + i < bytes.size(); ++i) {
        bytes[static_cast<std::size_t>(offset) + i] ^= 0xA5u;
    }
    write_file(path, bytes);
}

// Выровненное по сектору смещение в середине кадров: ни ведущего блока
// заголовка, ни трейлера, поэтому повреждение целиком в зоне чётности.
std::uint64_t frame_offset(std::uint64_t size)
{
    return (size / 2 / 512) * 512;
}

// Записывает нули вместо диапазона: так выглядит сектор, который диск не отдал, а
// читатель заменил нулями перед декодированием.
void zero_bytes(const std::filesystem::path& path, std::uint64_t offset, std::size_t count)
{
    std::vector<std::uint8_t> bytes = read_file(path);
    for (std::size_t i = 0; i < count && offset + i < bytes.size(); ++i) {
        bytes[static_cast<std::size_t>(offset) + i] = 0;
    }
    write_file(path, bytes);
}

// Слой чтения должен отличать «диск не отдал сектор» от «файл закончился».
// Первое исправимо чётностью, второе — нет, и ни одно не имеет права выглядеть
// как тихо дочитанные нули.
void test_fileio_erasure()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_fileio";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const std::size_t sector = lza::fileio::kSectorBytes;
    std::vector<std::uint8_t> data(sector * 4);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 7u + 3u);
    }
    const std::filesystem::path path = root / "sectors.bin";
    write_file(path, data);

    lza::fileio::FileReader in;
    std::string error;
    check(in.open(path, error), "fileio: open: " + error);
    check(in.size() == data.size(), "fileio: size comes from the descriptor");

    // Второй сектор «не читается»: диск отдаёт ошибку CRC на весь диапазон.
    lza::fileio::inject_read_fault(sector, sector);

    std::vector<std::uint8_t> buffer(data.size(), 0xCC);
    lza::fileio::ReadResult result;
    check(!in.read(0, buffer.data(), buffer.size(), false, result, error),
          "fileio: the writer path refuses an unreadable sector");
    check(result.os_error != 0, "fileio: the OS error code is kept");
    check(error.find("I/O error") != std::string::npos,
          "fileio: the error names the I/O failure");
    check(error.find("truncat") == std::string::npos,
          "fileio: an I/O error is not reported as truncation");

    buffer.assign(data.size(), 0xCC);
    check(in.read(0, buffer.data(), buffer.size(), true, result, error),
          "fileio: the reader path tolerates the sector: " + error);
    check(result.erased_bytes == sector, "fileio: exactly one sector was erased");
    check(result.bytes == data.size(), "fileio: every requested byte is accounted for");
    bool hole_zeroed = true;
    bool rest_kept = true;
    for (std::size_t i = 0; i < data.size(); ++i) {
        const bool in_hole = i >= sector && i < 2 * sector;
        if (in_hole) {
            hole_zeroed = hole_zeroed && buffer[i] == 0;
        } else {
            rest_kept = rest_kept && buffer[i] == data[i];
        }
    }
    check(hole_zeroed, "fileio: the unreadable sector became zeros");
    check(rest_kept, "fileio: readable sectors are left untouched");

    // Чтение, целиком лежащее в дыре, тоже отдаётся нулями.
    buffer.assign(sector, 0xCC);
    check(in.read(sector, buffer.data(), buffer.size(), true, result, error) &&
              result.erased_bytes == sector,
          "fileio: a read inside the hole is fully erased");
    check(std::all_of(buffer.begin(), buffer.end(),
                      [](std::uint8_t b) { return b == 0; }),
          "fileio: the hole is zero filled");

    // Выход за конец файла — это обрезанный файл, а не нечитаемый сектор.
    buffer.assign(sector, 0xCC);
    std::string eof_error;
    const bool past_end =
        in.read(data.size(), buffer.data(), buffer.size(), true, result, eof_error);
    check(!past_end, "fileio: a read past the end fails");
    check(eof_error.find("truncat") != std::string::npos,
          "fileio: the end-of-file error says the file is truncated");

    // Сбой вне запрошенного диапазона не мешает.
    buffer.assign(sector, 0xCC);
    check(in.read(3 * sector, buffer.data(), buffer.size(), false, result, error) &&
              result.erased_bytes == 0,
          "fileio: a clean sector reads without erasures");

    lza::fileio::clear_read_faults();
    buffer.assign(data.size(), 0xCC);
    check(in.read(0, buffer.data(), buffer.size(), false, result, error) &&
              result.erased_bytes == 0 && buffer == data,
          "fileio: after the disk recovers the data reads back verbatim");

    // Сбой, привязанный к другому файлу, не влияет на этот.
    const std::filesystem::path other = root / "other.bin";
    write_file(other, data);
    lza::fileio::inject_read_fault(sector, sector, 0, other);
    buffer.assign(data.size(), 0xCC);
    check(in.read(0, buffer.data(), buffer.size(), false, result, error) &&
              buffer == data,
          "fileio: a scoped fault leaves other files alone");
    lza::fileio::clear_read_faults();
}

void test_redundancy_container()
{
    if (!lza::rs::available()) {
        std::printf("redundancy: skipped, no AVX2 support\n");
        return;
    }

    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_rs_container";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const std::vector<std::uint8_t> payload = text_bytes(320 * 1024);
    const std::filesystem::path plain = root / "plain.bin";
    write_file(plain, payload);

    struct Case {
        lza::Redundancy level;
        const char* name;
    };
    const Case cases[] = {
        {lza::Redundancy::Low, "low"},
        {lza::Redundancy::Medium, "medium"},
        {lza::Redundancy::High, "high"},
        {lza::Redundancy::Maximum, "maximum"},
    };

    for (const Case& item : cases) {
        const std::string tag = std::string("rs: ") + item.name;
        const std::filesystem::path encoded =
            root / (std::string("payload_") + item.name + ".lzars");

        std::uint64_t extra = 0;
        std::string error;
        check(lza::rs::protect_file(plain, encoded, item.level, {}, nullptr, extra,
                                    error),
              tag + ": protect: " + error);

        bool wrapped = false;
        check(lza::rs::sniff(encoded, wrapped, error) && wrapped, tag + ": sniff");

        const std::uint64_t size = std::filesystem::file_size(encoded, ec);
        check(!ec && size == payload.size() + extra, tag + ": encoded size");
        if (ec || size < 4096) {
            continue;
        }

        // Сплошная дыра размером с сектор 4Kn (4096 байт): именно так выглядит
        // отказ накопителя с 4096-байтными секторами.  Полосовое перемежение
        // размазывает её по всем пачкам кадра, поэтому её переживает даже low.
        const std::uint64_t offset = (size / 2 / 4096) * 4096;
        check(offset >= 1024 && offset + 4096 <= size - 512,
              tag + ": damage lands inside the frames");
        flip_bytes(encoded, offset, 4096);

        const std::filesystem::path recovered = root / (std::string("recovered_") +
                                                        item.name + ".bin");
        lza::rs::RecoverReport report;
        const bool ok =
            lza::rs::recover_file(encoded, recovered, report, {}, nullptr, error);
        check(ok, tag + ": recover: " + error);
        if (ok) {
            check(report.repaired_frames == 1, tag + ": exactly one frame repaired");
            check(report.info.level == item.level, tag + ": level survives");
            check(read_file(recovered) == payload, tag + ": repaired bytes match");
        }
    }

    // Стертый сектор — это не перевёрнутые байты, а нули вместо них.  Для кода
    // Рида–Соломона разницы нет: ошибки те же и в тех же позициях, поэтому
    // самый дешёвый уровень обязан исправить и целый сектор 4Kn.
    {
        const std::filesystem::path encoded = root / "zeroed.lzars";
        std::uint64_t unused = 0;
        std::string error;
        check(lza::rs::protect_file(plain, encoded, lza::Redundancy::Low, {}, nullptr,
                                    unused, error),
              "rs: protect for the erased-sector test: " + error);
        const std::uint64_t size = std::filesystem::file_size(encoded, ec);
        check(!ec && size > 16384, "rs: encoded size for the erased-sector test");
        if (!ec && size > 16384) {
            zero_bytes(encoded, (size / 2 / 4096) * 4096, 4096);
            lza::rs::RecoverReport report;
            const std::filesystem::path recovered = root / "zeroed.bin";
            const bool ok =
                lza::rs::recover_file(encoded, recovered, report, {}, nullptr, error);
            check(ok, "rs: erased 4Kn sector recovered at low: " + error);
            if (ok) {
                check(report.repaired_frames == 1,
                      "rs: erased 4Kn sector repaired one frame");
                check(read_file(recovered) == payload,
                      "rs: erased 4Kn sector decoded to the original bytes");
            }
        }
    }

    // Запас полного кадра — не абстрактный: дыра вчетверо больше сектора 4Kn
    // укладывается в бюджет low, если она целиком лежит в полном кадре.  Для
    // этого нужен архив больше одного кадра, поэтому здесь свой крупный вход.
    {
        const std::vector<std::uint8_t> wide_payload = text_bytes(1536 * 1024);
        const std::filesystem::path wide_plain = root / "wide_plain.bin";
        write_file(wide_plain, wide_payload);
        const std::filesystem::path encoded = root / "wide.lzars";
        std::uint64_t unused = 0;
        std::string error;
        check(lza::rs::protect_file(wide_plain, encoded, lza::Redundancy::Low, {},
                                    nullptr, unused, error),
              "rs: protect for the wide-hole test: " + error);
        const std::uint64_t size = std::filesystem::file_size(encoded, ec);
        // Первый кадр полный; дыра по границе сектора целиком внутри него.
        const std::uint64_t offset = 20480;
        check(!ec && offset + 16384 <= size - 512,
              "rs: the wide hole lands in the full frame");
        if (!ec && offset + 16384 <= size - 512) {
            flip_bytes(encoded, offset, 16384);
            lza::rs::RecoverReport report;
            const std::filesystem::path recovered = root / "wide.bin";
            check(lza::rs::recover_file(encoded, recovered, report, {}, nullptr, error) &&
                      read_file(recovered) == wide_payload,
                  "rs: a 16 KiB hole fits the low budget in a full frame");
        }
    }

    // За пределом радиуса кадр должен быть отвергнут, а не молча «исправлен» в
    // другое корректное кодовое слово.  Бюджет low — 32 * t * m байт сплошной
    // дыры; берём заметно больше.
    {
        const std::filesystem::path encoded = root / "payload_low.lzars";
        const std::uint64_t size = std::filesystem::file_size(encoded, ec);
        const std::uint64_t budget = lza::rs::contiguous_burst_bytes(lza::Redundancy::Low);
        if (!ec && budget != 0 && size > budget + 32768) {
            flip_bytes(encoded, (size / 2 / 4096) * 4096,
                       static_cast<std::size_t>(budget + 8192));
            lza::rs::RecoverReport report;
            std::string error;
            check(!lza::rs::recover_file(encoded, root / "beyond.bin", report, {},
                                         nullptr, error),
                  "rs: damage beyond the level is refused");
        }
    }

    // Ведущий блок заголовка не покрыт чётностью; копия в трейлере всё равно
    // должна сделать контейнер читаемым.
    {
        const std::filesystem::path encoded = root / "header_damaged.lzars";
        std::uint64_t unused = 0;
        std::string error;
        check(lza::rs::protect_file(plain, encoded, lza::Redundancy::High, {}, nullptr,
                                    unused, error),
              "rs: protect for the header test: " + error);
        flip_bytes(encoded, 0, 512);

        bool wrapped = false;
        check(lza::rs::sniff(encoded, wrapped, error) && wrapped,
              "rs: magic recovered from the trailer");

        lza::rs::RecoverReport report;
        const std::filesystem::path recovered = root / "header_damaged.bin";
        const bool ok =
            lza::rs::recover_file(encoded, recovered, report, {}, nullptr, error);
        check(ok, "rs: header block recovered from the trailer: " + error);
        if (ok) {
            check(report.info.header_from_trailer, "rs: trailer copy reported");
            check(report.repaired_frames == 0, "rs: frames untouched");
            check(read_file(recovered) == payload, "rs: trailer copy decodes");
        }
    }

    // Повреждённый трейлер безвреден, но repair_file() должен его пересобрать.
    {
        const std::filesystem::path encoded = root / "trailer_damaged.lzars";
        std::uint64_t unused = 0;
        std::string error;
        check(lza::rs::protect_file(plain, encoded, lza::Redundancy::High, {}, nullptr,
                                    unused, error),
              "rs: protect for the trailer test: " + error);
        const std::uint64_t size = std::filesystem::file_size(encoded, ec);
        flip_bytes(encoded, size - 512, 512);

        lza::rs::RecoverReport report;
        bool rewritten = false;
        check(lza::rs::repair_file(encoded, report, rewritten, {}, nullptr, error),
              "rs: repair with a damaged trailer: " + error);
        check(report.info.header_from_trailer == false && !report.info.trailer_valid,
              "rs: leading copy used, trailer marked");
        check(rewritten, "rs: damaged trailer rewritten");

        lza::rs::RecoverReport again;
        const std::filesystem::path recovered = root / "trailer_again.bin";
        check(lza::rs::recover_file(encoded, recovered, again, {}, nullptr, error) &&
                  again.info.trailer_valid && again.repaired_frames == 0 &&
                  read_file(recovered) == payload,
              "rs: repaired container is clean");
    }
}

void test_archive_redundancy()
{
    if (!lza::rs::available()) {
        std::printf("redundancy: archive test skipped, no AVX2 support\n");
        return;
    }

    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_rs_archive";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input" / "sub", ec);

    const std::vector<std::uint8_t> text = text_bytes(180 * 1024);
    const std::vector<std::uint8_t> random = random_bytes(90 * 1024, 77);
    write_file(root / "input" / "text.txt", text);
    write_file(root / "input" / "sub" / "random.bin", random);
    write_file(root / "input" / "empty.dat", {});

    const std::filesystem::path archive = root / "protected.lza";
    lza::CompressOptions options;
    options.level = lza::Level::Balanced;
    options.threads = 2;
    options.block_size = 128u << 10;
    options.redundancy = lza::Redundancy::High;

    lza::ArchiveStats stats;
    std::string error;
    const bool compressed =
        lza::compress_paths({root / "input"}, archive, options, stats, error);
    check(compressed, "archive rs: compress: " + error);
    if (!compressed) {
        return;
    }
    check(stats.redundancy == lza::Redundancy::High, "archive rs: level recorded");
    check(stats.redundancy_bytes > 0, "archive rs: parity accounted");
    check(stats.archive_bytes > stats.payload_bytes, "archive rs: archive grew");

    bool wrapped = false;
    check(lza::rs::sniff(archive, wrapped, error) && wrapped,
          "archive rs: container on disk");

    std::vector<lza::ArchiveEntryInfo> entries;
    check(lza::list_archive(archive, entries, error) && entries.size() >= 4,
          "archive rs: list through the container: " + error);

    const std::uint64_t size = std::filesystem::file_size(archive, ec);
    check(!ec && size > 8192, "archive rs: archive size");
    if (ec || size <= 8192) {
        return;
    }

    // Один повреждённый сектор где-то внутри кадров.
    flip_bytes(archive, frame_offset(size), 512);

    lza::VerifyOptions verify_options;
    verify_options.deep = true;
    verify_options.threads = 2;
    lza::VerifyReport verify;
    check(lza::verify_archive(archive, verify_options, verify, error),
          "archive rs: verify damaged archive: " + error);
    check(verify.ok, "archive rs: verify ok after repair");
    check(verify.archive_hash_checked && verify.archive_hash_ok,
          "archive rs: LFSR hash verifies inside the recovered archive");
    check(verify.redundancy_container && verify.redundancy == lza::Redundancy::High,
          "archive rs: verify reports the container");
    check(verify.repaired_frames == 1, "archive rs: one frame repaired on read");

    const std::filesystem::path out = root / "out";
    lza::ExtractOptions extract_options;
    extract_options.threads = 2;
    extract_options.restore_times = false;
    lza::ArchiveStats extract_stats;
    check(lza::extract_archive(archive, out, extract_options, extract_stats, error),
          "archive rs: extract damaged archive: " + error);
    check(extract_stats.recovered && extract_stats.repaired_frames == 1,
          "archive rs: extraction reports the repair");
    check(read_file(out / "input" / "text.txt") == text,
          "archive rs: extracted text matches");
    check(read_file(out / "input" / "sub" / "random.bin") == random,
          "archive rs: extracted random matches");

    // Перезапись контейнера восстанавливает потраченную чётность.
    lza::RepairReport repair;
    check(lza::repair_archive(archive, {}, repair, error),
          "archive rs: repair: " + error);
    check(repair.rewritten && repair.repaired_frames == 1,
          "archive rs: repair rewrote the archive");
    check(repair.level == lza::Redundancy::High, "archive rs: repair keeps the level");

    lza::VerifyReport after;
    check(lza::verify_archive(archive, verify_options, after, error),
          "archive rs: verify repaired archive: " + error);
    check(after.ok && after.repaired_frames == 0,
          "archive rs: repaired archive needs no further fixes");

    // Второму восстановлению делать нечего, и файл он трогать не должен.
    lza::RepairReport idle;
    check(lza::repair_archive(archive, {}, idle, error),
          "archive rs: second repair: " + error);
    check(!idle.rewritten && idle.repaired_frames == 0,
          "archive rs: clean archive is left alone");

    // Настоящий отказ чтения: диск не отдаёт сектор, и ОС возвращает ошибку CRC.
    // Сбой подменяется на уровне чтения, поэтому весь путь (sniff, обе копии
    // заголовка, кадры, декодер) проходит через ту же ветку, что и на сбойном
    // носителе, а не через заранее испорченные байты.
    {
        const lza::RedundancySpec high = lza::redundancy_spec(lza::Redundancy::High);
        const std::uint64_t batch_coded =
            (static_cast<std::uint64_t>(high.k) + 2ull * high.t) * 32;
        const std::uint64_t hole = 512 + batch_coded; // внутри первого кадра
        check(hole + 1024 < size, "archive rs: the injected hole fits the container");

        lza::fileio::inject_read_fault(hole, 512, 0, archive);
        lza::VerifyReport damaged;
        std::string hole_error;
        const bool hole_verified =
            lza::verify_archive(archive, verify_options, damaged, hole_error);
        lza::fileio::clear_read_faults();
        check(hole_verified,
              "archive rs: an unreadable sector does not stop verification: " +
                  hole_error);
        check(damaged.ok, "archive rs: the archive verifies after the hole is repaired");
        check(damaged.repaired_frames == 1, "archive rs: the hole repaired one frame");
        check(damaged.unreadable_bytes == 512,
              "archive rs: the unreadable bytes are reported");

        // Распаковка через тот же сбойный носитель.
        const std::filesystem::path hole_out = root / "out_unreadable";
        lza::fileio::inject_read_fault(hole, 512, 0, archive);
        lza::ArchiveStats hole_stats;
        std::string extract_error;
        const bool hole_extracted = lza::extract_archive(
            archive, hole_out, extract_options, hole_stats, extract_error);
        lza::fileio::clear_read_faults();
        check(hole_extracted,
              "archive rs: extraction survives an unreadable sector: " + extract_error);
        check(hole_stats.unreadable_bytes == 512,
              "archive rs: extraction reports the unreadable sector");
        check(read_file(hole_out / "input" / "text.txt") == text,
              "archive rs: text restored from parity");
        check(read_file(hole_out / "input" / "sub" / "random.bin") == random,
              "archive rs: random data restored from parity");

        // Перезапись контейнера должна вернуть чётность на место.
        lza::fileio::inject_read_fault(hole, 512, 0, archive);
        lza::RepairReport hole_repair;
        std::string repair_error;
        const bool hole_repaired =
            lza::repair_archive(archive, {}, hole_repair, repair_error);
        lza::fileio::clear_read_faults();
        check(hole_repaired,
              "archive rs: repair after an unreadable sector: " + repair_error);
        check(hole_repair.rewritten && hole_repair.repaired_frames == 1,
              "archive rs: the rewritten container got fresh parity");
        check(hole_repair.unreadable_bytes == 512,
              "archive rs: the repair counts the unreadable sector");

        lza::VerifyReport clean;
        check(lza::verify_archive(archive, verify_options, clean, hole_error),
              "archive rs: the repaired container verifies: " + hole_error);
        check(clean.ok && clean.repaired_frames == 0 && clean.unreadable_bytes == 0,
              "archive rs: nothing left to repair");

        // Дыра заметно больше бюджета уровня (32 * t * m байт) обязана быть
        // отвергнута.  Отказ должен быть чистым: ошибка, а не падение и не
        // молчаливое «исправление» в другое кодовое слово.
        const std::uint64_t budget =
            lza::rs::contiguous_burst_bytes(lza::Redundancy::High);
        const std::uint64_t too_big =
            std::min<std::uint64_t>(budget + 16384, size - hole - 2048);
        lza::fileio::inject_read_fault(hole, too_big, 0, archive);
        lza::VerifyReport beyond;
        std::string beyond_error;
        const bool beyond_ok =
            lza::verify_archive(archive, verify_options, beyond, beyond_error);
        lza::fileio::clear_read_faults();
        check(!beyond_ok, "archive rs: a hole beyond the level is refused");
        check(!beyond_error.empty(), "archive rs: the failure is explained");
        check(beyond_error.find("beyond") != std::string::npos ||
                  beyond_error.find("unreadable") != std::string::npos ||
                  beyond_error.find("could not be read") != std::string::npos,
              "archive rs: the failure names the damage: " + beyond_error);

        // И архив после отказа по-прежнему читается: отказ чтения ничего не
        // испортил на диске.
        lza::VerifyReport still;
        check(lza::verify_archive(archive, verify_options, still, hole_error) && still.ok,
              "archive rs: a refused read leaves the file intact");

        // Первый сектор — самое частое место отказа, а в нём лежит магия и
        // ведущая копия заголовка.  Копия в трейлере должна спасти чтение, а
        // repair — пересобрать контейнер.
        lza::fileio::inject_read_fault(0, 512, 0, archive);
        lza::VerifyReport headless;
        std::string head_error;
        const bool head_read =
            lza::verify_archive(archive, verify_options, headless, head_error);
        lza::fileio::clear_read_faults();
        check(head_read,
              "archive rs: an unreadable first sector falls back to the trailer: " +
                  head_error);
        check(headless.header_from_trailer,
              "archive rs: the reader reports the trailer copy");

        lza::fileio::inject_read_fault(0, 512, 0, archive);
        lza::RepairReport head_repair;
        std::string head_repair_error;
        const bool head_repaired =
            lza::repair_archive(archive, {}, head_repair, head_repair_error);
        lza::fileio::clear_read_faults();
        check(head_repaired,
              "archive rs: repair rebuilds a container with a dead first sector: " +
                  head_repair_error);
        check(head_repair.rewritten && head_repair.header_from_trailer,
              "archive rs: the rebuilt container got a leading header again");

        lza::VerifyReport final_check;
        check(lza::verify_archive(archive, verify_options, final_check, head_error) &&
                  final_check.ok && !final_check.header_from_trailer,
              "archive rs: the rebuilt container is fully healthy");
    }

    // Одиночный сектор 4Kn на самом дешёвом уровне: диск отдаёт ошибку на весь
    // 4096-байтный блок, а полосовое перемежение размазывает его по кадру, так
    // что каждый код получает по одному-двум байтам ошибки.
    {
        const std::filesystem::path low_archive = root / "low.lza";
        lza::CompressOptions low_options = options;
        low_options.redundancy = lza::Redundancy::Low;
        lza::ArchiveStats low_stats;
        std::string low_error;
        check(lza::compress_paths({root / "input"}, low_archive, low_options, low_stats,
                                  low_error),
              "archive rs: compress with low parity: " + low_error);

        const std::uint64_t low_size = std::filesystem::file_size(low_archive, ec);
        const std::uint64_t low_hole = (low_size / 2 / 4096) * 4096;
        check(!ec && low_hole > 4096 && low_hole + 4096 < low_size - 512,
              "archive rs: the 4Kn hole fits the low container");

        lza::fileio::inject_read_fault(low_hole, 4096, 0, low_archive);
        lza::VerifyReport low_verify;
        std::string low_verify_error;
        const bool low_ok =
            lza::verify_archive(low_archive, verify_options, low_verify, low_verify_error);
        lza::fileio::clear_read_faults();
        check(low_ok, "archive rs: low survives a 4Kn read failure: " + low_verify_error);
        check(low_verify.repaired_frames == 1 && low_verify.unreadable_bytes == 4096,
              "archive rs: the whole 4Kn sector was erased and repaired");

        const std::filesystem::path low_out = root / "out_low";
        lza::fileio::inject_read_fault(low_hole, 4096, 0, low_archive);
        lza::ArchiveStats low_extract;
        std::string low_extract_error;
        const bool low_extracted = lza::extract_archive(
            low_archive, low_out, extract_options, low_extract, low_extract_error);
        lza::fileio::clear_read_faults();
        check(low_extracted, "archive rs: low extraction survives a 4Kn read failure: " +
                                 low_extract_error);
        check(read_file(low_out / "input" / "text.txt") == text &&
                  read_file(low_out / "input" / "sub" / "random.bin") == random,
              "archive rs: low restored the 4Kn hole byte for byte");
    }

    // У обычного архива нет контейнера, который можно восстановить.
    const std::filesystem::path plain_archive = root / "plain.lza";
    options.redundancy = lza::Redundancy::Off;
    lza::ArchiveStats plain_stats;
    check(lza::compress_paths({root / "input"}, plain_archive, options, plain_stats,
                              error),
          "archive rs: compress without parity: " + error);
    check(plain_stats.redundancy == lza::Redundancy::Off, "archive rs: no level");
    lza::RepairReport plain_repair;
    check(!lza::repair_archive(plain_archive, {}, plain_repair, error),
          "archive rs: plain archive cannot be repaired");
}

} // namespace

// Имя члена архива — единственный барьер между содержимым архива и файловой
// системой распаковщика, поэтому проверяются и классические выходы за каталог,
// и специфика Windows: двоеточия (диски и потоки NTFS), устройства, хвостовые
// точки и пробелы, которые Win32 отбрасывает молча.
void test_member_names()
{
    const auto rejects = [](std::string_view name) {
        return !lza::is_safe_member_name(name);
    };

    check(rejects(""), "names: the empty name is refused");
    check(rejects(".."), "names: the parent directory is refused");
    check(rejects("dir/../escape"), "names: a parent component is refused");
    check(rejects("dir/./file"), "names: a current-directory component is refused");
    check(rejects("/etc/passwd"), "names: an absolute unix path is refused");
    check(rejects("\\\\server\\share"), "names: a UNC path is refused");
    check(rejects("C:/Windows/System32"), "names: a drive letter is refused");
    check(rejects("dir/file:stream"), "names: an NTFS stream is refused");
    check(rejects("file.txt:s1:$DATA"), "names: a named stream is refused");

    // Нулевой байт обрезал бы имя на уровне Win32 API.
    const std::string with_nul("dir/file.txt\0.exe", sizeof("dir/file.txt\0.exe") - 1);
    check(rejects(with_nul), "names: an embedded null byte is refused");

    check(rejects("CON"), "names: CON is refused");
    check(rejects("con"), "names: device names are case-insensitive");
    check(rejects("nul.txt"), "names: NUL with an extension is refused");
    check(rejects("LPT1"), "names: LPT1 is refused");
    check(rejects("com9.log"), "names: COM9 with an extension is refused");
    check(rejects("folder/AUX"), "names: a device name in a subdirectory is refused");
    check(rejects("PRN/"), "names: a device directory is refused");

    check(rejects("foo/bar "), "names: a trailing space is refused");
    check(rejects("foo/bar."), "names: a trailing dot is refused");
    check(rejects("foo/bar.."), "names: a trailing double dot is refused");
    check(rejects("foo "), "names: a trailing space in the first component is refused");

    check(lza::is_safe_member_name("file.txt"), "names: a plain file is allowed");
    check(lza::is_safe_member_name("dir/file.txt"), "names: a subdirectory file is allowed");
    check(lza::is_safe_member_name("dir\\sub\\file"), "names: backslashes separate components");
    check(lza::is_safe_member_name("dir/"), "names: a directory marker is allowed");
    check(lza::is_safe_member_name("conifer.txt"), "names: a name starting like CON is allowed");
    check(lza::is_safe_member_name("com10.txt"), "names: COM10 is not a reserved device");
    check(lza::is_safe_member_name("a b.txt"), "names: inner spaces are allowed");
    check(lza::is_safe_member_name(".hidden"), "names: a leading dot is allowed");
}

// Повреждённый varint длины не должен усечься до 32 бит и выдать длину, которой
// в блоке нет.  Токен 0xBF — совпадение с новым расстоянием и слотом 63, то есть
// следом идёт расширение LEB128.
void test_lz_varint_guard()
{
    const auto make_streams = [](std::uint64_t extra) {
        lza::lz::BlockStreams streams;
        streams.ctx_bits = 0;
        streams.ctrl.push_back(0x00);   // серия из одного литерала
        streams.ctrl.push_back(0xBF);   // совпадение, длина 66 + extra
        lza::append_varint(streams.len, extra);
        streams.dslot.push_back(1);
        streams.dbytes.push_back(1);    // расстояние 1
        return streams;
    };

    // Законная длина: литерал, затем совпадение на 66 байт с расстоянием 1.
    {
        lza::lz::BlockStreams streams = make_streams(0);
        streams.literals.resize(1);
        streams.literals[0].push_back(7);
        std::vector<std::uint8_t> out(67, 0);
        check(lza::lz::decompress(streams, out.size(), out.data()),
              "lz: a legal long match still decodes");
        check(std::all_of(out.begin(), out.end(),
                          [](std::uint8_t b) { return b == 7; }),
              "lz: the long match repeats the literal");
    }

    // Значение расширения больше 32 бит: после приведения к uint32_t оно стало бы
    // маленьким и совпало бы с длиной, которую блок мог бы вместить.
    for (const std::uint64_t extra :
         {std::uint64_t{1} << 32, (std::uint64_t{1} << 32) + 5,
          std::uint64_t{1} << 40, std::uint64_t{0xFFFFFFFFull} + 1}) {
        lza::lz::BlockStreams streams = make_streams(extra);
        streams.literals.resize(1);
        streams.literals[0].push_back(7);
        std::vector<std::uint8_t> out(4096, 0);
        check(!lza::lz::decompress(streams, out.size(), out.data()),
              "lz: a length varint wider than 32 bits is refused");
    }

    // Даже законный, но не влезающий в остаток блока varint отвергается, а не
    // приводит к переполнению при вычитании.
    {
        lza::lz::BlockStreams streams = make_streams(0);
        streams.literals.resize(1);
        streams.literals[0].push_back(7);
        std::vector<std::uint8_t> out(32, 0);
        check(!lza::lz::decompress(streams, out.size(), out.data()),
              "lz: a match longer than the block is refused");
    }
}

// Контейнер, чей заголовок объявляет нестандартное число пачек в кадре, должен
// читаться по значению из заголовка.  Иначе геометрия, вычисленная из уровня,
// разрезала бы кадры не по той границе и «восстановила» бы мусор.
void test_redundancy_custom_geometry()
{
    if (!lza::rs::available()) {
        std::printf("redundancy: custom geometry skipped, no AVX2 support\n");
        return;
    }

    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_rs_geometry";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const std::vector<std::uint8_t> payload = text_bytes(1024 * 1024);
    const std::filesystem::path plain = root / "plain.bin";
    write_file(plain, payload);

    const lza::RedundancySpec spec = lza::redundancy_spec(lza::Redundancy::Low);
    const std::uint64_t batch_plain = static_cast<std::uint64_t>(spec.k) * 32;
    const std::uint32_t default_batches = static_cast<std::uint32_t>(
        (1048576ull + batch_plain - 1) / batch_plain);
    const std::uint32_t custom_batches = default_batches / 2;
    check(custom_batches * 2 == default_batches && custom_batches != 0,
          "rs geometry: the custom frame is exactly half the default one");

    const std::filesystem::path encoded = root / "custom.lzars";
    std::uint64_t extra = 0;
    std::string error;
    const bool protected_ok =
        lza::rs::protect_file(plain, encoded, lza::Redundancy::Low, {}, nullptr, extra,
                              error, custom_batches);
    check(protected_ok, "rs geometry: protect with a custom frame size: " + error);
    if (!protected_ok) {
        return;
    }
    check(extra > 0, "rs geometry: the custom container carries parity");

    lza::rs::RecoverReport clean;
    const std::filesystem::path clean_out = root / "clean.bin";
    check(lza::rs::recover_file(encoded, clean_out, clean, {}, nullptr, error),
          "rs geometry: an intact custom container decodes: " + error);
    check(clean.info.frame_batches == custom_batches,
          "rs geometry: the header frame size is read back");
    check(read_file(clean_out) == payload,
          "rs geometry: the intact custom container decodes to the original");

    const std::uint64_t size = std::filesystem::file_size(encoded, ec);
    check(!ec && size > 16384, "rs geometry: the custom container has frames");
    if (ec || size <= 16384) {
        return;
    }
    // Дыра в сектор 4Kn внутри первого полного кадра: запас кадра равен
    // 32 * m * t, и половина стандартного m всё ещё куда больше сектора.
    const std::uint64_t coded_frame =
        static_cast<std::uint64_t>(custom_batches) *
        (static_cast<std::uint64_t>(spec.k) + 2ull * spec.t) * 32;
    const std::uint64_t offset = 4 * 4096;
    check(offset >= 512 && offset + 4096 <= 512 + coded_frame,
          "rs geometry: the hole lands inside the first frame");
    flip_bytes(encoded, offset, 4096);

    lza::rs::RecoverReport report;
    const std::filesystem::path recovered = root / "recovered.bin";
    check(lza::rs::recover_file(encoded, recovered, report, {}, nullptr, error),
          "rs geometry: a damaged custom container recovers: " + error);
    check(report.info.frame_batches == custom_batches,
          "rs geometry: the custom frame size survives recovery");
    check(report.repaired_frames == 1, "rs geometry: one frame repaired");
    check(read_file(recovered) == payload,
          "rs geometry: the repaired custom container matches the original");

    // Значение ниже минимума для сектора 4Kn отвергается на записи: иначе
    // хвостовой кадр получил бы больше пачек, чем объявляет заголовок.
    const std::filesystem::path bad = root / "bad.lzars";
    std::uint64_t unused = 0;
    check(!lza::rs::protect_file(plain, bad, lza::Redundancy::Low, {}, nullptr, unused,
                                 error, 1),
          "rs geometry: a frame below the sector minimum is refused");
}

// Два члена с одним целевым путём распаковывались бы двумя потоками в один файл.
// Такой архив должен отвергаться до запуска рабочих потоков.
void test_duplicate_destination()
{
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "lza_dup_destination";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "input", ec);

    // Пустые файлы: их имена лежат в архиве открытым текстом, а полезной
    // нагрузки, где могла бы встретиться та же строка, нет.
    write_file(root / "input" / "aaa.txt", {});
    write_file(root / "input" / "bbb.txt", {});

    const std::filesystem::path archive = root / "dup.lza";
    lza::CompressOptions compress_options;
    compress_options.level = lza::Level::Fast;
    compress_options.threads = 2;
    lza::ArchiveStats stats;
    std::string error;
    check(lza::compress_paths({root / "input"}, archive, compress_options, stats, error),
          "dup dest: the archive is created: " + error);

    // Заголовок члена не покрыт контрольной суммой, поэтому переименование
    // сводится к замене байтов имени той же длины.
    std::vector<std::uint8_t> bytes = read_file(archive);
    const std::string from = "bbb.txt";
    const std::string to = "aaa.txt";
    const auto it = std::search(bytes.begin(), bytes.end(), from.begin(), from.end());
    check(it != bytes.end(), "dup dest: the second member name is in the archive");
    if (it == bytes.end()) {
        return;
    }
    check(std::search(it + 1, bytes.end(), from.begin(), from.end()) == bytes.end(),
          "dup dest: the second member name occurs exactly once");
    std::copy(to.begin(), to.end(), it);
    // Имя члена меняется на той же длине, поэтому структура и блоки остаются
    // прежними; пересчитываем только LFSR-хеш, чтобы проверка архива дошла до
    // проверки дублирующегося пути при извлечении.
    refresh_archive_hash(bytes);
    write_file(archive, bytes);

    lza::ExtractOptions extract_options;
    extract_options.threads = 4;
    extract_options.restore_times = false;
    const std::filesystem::path out = root / "out";
    lza::ArchiveStats extract_stats;
    std::string extract_error;
    const bool extracted =
        lza::extract_archive(archive, out, extract_options, extract_stats, extract_error);
    check(!extracted, "dup dest: extraction refuses a duplicate destination");
    check(extract_error.find("duplicate destination path in archive") !=
              std::string::npos,
          "dup dest: the error names the duplicate: " + extract_error);
    check(!std::filesystem::exists(out / "input" / "aaa.txt", ec),
          "dup dest: nothing was written to the colliding path");
}

// Собирает контейнер HF1 вручную: заголовок плюс (символ, длина) и нагрузка.
// Нужен, чтобы подать декодеру заведомо испорченные поля, которых не бывает в
// выводе huffman::compress().
std::vector<std::uint8_t> hf1_container(
    std::uint64_t original_size,
    std::uint16_t max_len,
    std::initializer_list<std::pair<std::uint8_t, std::uint8_t>> table,
    std::vector<std::uint8_t> payload = {})
{
    std::vector<std::uint8_t> out;
    out.push_back('H');
    out.push_back('F');
    out.push_back('1');
    out.push_back(0);
    lza::append_u64le(out, original_size);
    lza::append_u16le(out, static_cast<std::uint16_t>(table.size()));
    lza::append_u16le(out, max_len);
    for (const auto& entry : table) {
        out.push_back(entry.first);
        out.push_back(entry.second);
    }
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// Истина, когда вызов бросает std::runtime_error с указанным фрагментом текста.
template <typename Fn>
bool throws_with(Fn&& fn, std::string_view needle)
{
    try {
        fn();
    } catch (const std::runtime_error& e) {
        return std::string_view(e.what()).find(needle) != std::string_view::npos;
    } catch (...) {
        return false;
    }
    return false;
}

// Заголовок HF1 — недоверенные данные: размер вывода проверяется до аллокации,
// а таблица кодов — на дубликаты и на равенство Крафта.  Без этого один
// испорченный байт в заголовке давал бы либо гигабайтную аллокацию, либо
// «успешное» декодирование в чужие символы.
void test_huffman_container_validation()
{
    // 1. Завышенный original_size при symbols == 2: даже пустая нагрузка не
    //    может дать сто символов, каждый из которых стоит минимум один бит.
    {
        const std::vector<std::uint8_t> bad = hf1_container(100, 1, {{'a', 1}, {'b', 1}});
        check(throws_with([&] { (void)huffman::decompress(bad); }, "payload is too short"),
              "huffman: a declared size beyond the payload is refused");
    }
    // То же с размером в терабайт и однобайтной нагрузкой: проверка должна
    // сработать до выделения буфера.
    {
        const std::vector<std::uint8_t> bad =
            hf1_container(1ull << 40, 1, {{'a', 1}, {'b', 1}}, {0x00});
        check(throws_with([&] { (void)huffman::decompress(bad); }, "payload is too short"),
              "huffman: a one-terabyte declared size is refused before allocation");
    }

    // 2. Вызывающий может ужать лимит сам — это единственная защита для
    //    односимвольного алфавита, где нагрузка не несёт битов вообще.
    {
        const std::vector<std::uint8_t> bad = hf1_container(1ull << 40, 1, {{'a', 1}});
        check(throws_with([&] { (void)huffman::decompress(bad, 1u << 20); },
                          "decoded size exceeds limit"),
              "huffman: a declared size above max_output_size is refused");

        const std::vector<std::uint8_t> plain = text_bytes(4096);
        const std::vector<std::uint8_t> packed = huffman::compress(plain);
        check(huffman::decompress(packed) == plain,
              "huffman: a valid container still decodes");
        check(throws_with([&] { (void)huffman::decompress(packed, plain.size() - 1); },
                          "decoded size exceeds limit"),
              "huffman: an exact limit one byte short is refused");
        check(huffman::decompress(packed, plain.size()) == plain,
              "huffman: the declared size is accepted when it fits the limit");
    }

    // 3. Дубликат символа: два описания одного байта дали бы таблицу, в которой
    //    symbols и число занятых записей расходятся.
    {
        const std::vector<std::uint8_t> bad =
            hf1_container(8, 1, {{'a', 1}, {'a', 1}}, {0x00});
        check(throws_with([&] { (void)huffman::decompress(bad); }, "duplicate symbol"),
              "huffman: a duplicate symbol in the table is refused");
    }

    // 4. Нарушения равенства Крафта: неполное (3 кода по 1 биту, 2 кода по 2
    //    бита) и переполненное (5 кодов по 2 бита) деревья.
    {
        const std::vector<std::uint8_t> incomplete =
            hf1_container(3, 1, {{'a', 1}, {'b', 1}, {'c', 1}}, {0x00});
        check(throws_with([&] { (void)huffman::decompress(incomplete); },
                          "invalid canonical code lengths"),
              "huffman: three one-bit codes are refused");

        const std::vector<std::uint8_t> short_tree =
            hf1_container(3, 2, {{'a', 2}, {'b', 2}}, {0x00});
        check(throws_with([&] { (void)huffman::decompress(short_tree); },
                          "invalid canonical code lengths"),
              "huffman: two two-bit codes are refused");

        const std::vector<std::uint8_t> overfull =
            hf1_container(5, 2, {{'a', 2}, {'b', 2}, {'c', 2}, {'d', 2}, {'e', 2}},
                          {0x00});
        check(throws_with([&] { (void)huffman::decompress(overfull); },
                          "invalid canonical code lengths"),
              "huffman: an overfull code tree is refused");
    }

    // 5. Полное дерево с разными длинами (1, 2, 2) — законно и должно
    //    декодироваться: 'a' = 0, 'b' = 10, 'c' = 11, поток "abc" = 01011.
    {
        const std::vector<std::uint8_t> good =
            hf1_container(3, 2, {{'a', 1}, {'b', 2}, {'c', 2}}, {0x58});
        const std::vector<std::uint8_t> decoded = huffman::decompress(good);
        check(decoded == std::vector<std::uint8_t>{'a', 'b', 'c'},
              "huffman: a complete mixed-length tree still decodes");
    }

    // 6. Односимвольный алфавит обязан объявлять max_len == 1: любое другое
    //    значение — подделка, а не «длинный код из нуля бит».
    {
        const std::vector<std::uint8_t> bad = hf1_container(4, 2, {{'a', 2}});
        check(throws_with([&] { (void)huffman::decompress(bad); }, "single-symbol"),
              "huffman: a single symbol with a longer code is refused");

        const std::vector<std::uint8_t> good = hf1_container(4, 1, {{'z', 1}});
        check(huffman::decompress(good) == std::vector<std::uint8_t>(4, 'z'),
              "huffman: a single-symbol container still decodes");
    }

    // 7. Интеграция с потоком архива: lza::decode_stream передаёт свой raw_size
    //    как лимит, поэтому испорченный заголовок HF1 отклоняется до выделения
    //    памяти.
    {
        lza::EncodedStream stream;
        stream.codec = lza::EntropyCodec::Huffman;
        stream.raw_size = 64;
        stream.data = hf1_container(1ull << 40, 1, {{'a', 1}});
        std::vector<std::uint8_t> out;
        std::string error;
        check(!lza::decode_stream(stream, out, error),
              "huffman: the archive decoder refuses an inflated HF1 size");
        check(error.find("decoded size exceeds limit") != std::string::npos,
              "huffman: the archive decoder reports the limit: " + error);
    }
}

// Прямые тесты rs_vec живут в отдельной единице трансляции: заголовок
// библиотеки использует intrinsics AVX2 и должен собираться с -mavx2.  Функция
// объявлена только в x86-сборке; на других архитектурах флага нет и теста нет.
#if defined(LZA_RS_VEC_TESTS)
namespace lza::test {
void run_rs_vec_tests();
} // namespace lza::test
#endif

int main()
{
    const auto start = std::chrono::steady_clock::now();
    test_checksum();
    test_lfsr128_hash();
    test_simd();
    test_lz_roundtrip();
    test_member_names();
    test_lz_varint_guard();
    test_entropy_roundtrip();
    test_buffer_roundtrip();
    test_corruption_detection();
    test_archive_roundtrip();
    test_solid_blocks();
    test_dedup();
    test_cancellation();
    test_archive_hash();
    test_verification();
    test_fileio_erasure();
    test_redundancy_container();
    test_redundancy_custom_geometry();
    test_archive_redundancy();
    test_duplicate_destination();
    test_huffman_container_validation();

    // Прямые тесты rs_vec собраны с -mavx2: до проверки процессора выполнять их
    // нельзя, иначе на CPU без AVX2 процесс получит SIGILL.
#if defined(LZA_RS_VEC_TESTS)
    if (lza::simd::has_avx2()) {
        lza::test::run_rs_vec_tests();
    } else {
        std::printf("rs_vec: skipped, no AVX2 support\n");
    }
#else
    std::printf("rs_vec: skipped, built without AVX2 support\n");
#endif

    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("%d checks, %d failures, %.2f s\n", lza::test::g_checks,
                lza::test::g_failures, seconds);
    return lza::test::g_failures == 0 ? 0 : 1;
}
