// lzatool: интерфейс командной строки для ядра LZ Archiver.
//
//   lzatool compress -o archive.lza [options] <paths...>
//   lzatool extract archive.lza [-d destination] [options]
//   lzatool list archive.lza
//   lzatool verify archive.lza [--quick] [-t N]
//   lzatool bench [options] [file]
//   lzatool train [options] [paths...]
//   lzatool info

#include "archive.h"
#include "entropy.h"
#include "format.h"
#include "lz.h"
#include "redundancy.h"
#include "simd.h"
#include "tuned_model.hpp"
#include "util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <locale>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "huffman/huffman.hpp"
#include "quantizer.hpp"
#include "rans.hpp"

namespace {

using Clock = std::chrono::steady_clock;

// Ctrl+C просит выполняющуюся команду остановиться; ядро затем удаляет свой
// частичный вывод (недописанный архив никогда не появляется под запрошенным
// именем).  Второй Ctrl+C передаётся обработчику по умолчанию, чтобы зависший
// прогон всё же можно было прервать.
std::atomic_bool g_cancel{false};

void announce_cancel()
{
    static constexpr char kMessage[] =
        "\n  cancelling… (Ctrl+C again to abort immediately)\n";
#ifdef _WIN32
    std::fwrite(kMessage, 1, sizeof(kMessage) - 1, stderr);
    std::fflush(stderr);
#else
    const auto ignored = ::write(STDERR_FILENO, kMessage, sizeof(kMessage) - 1);
    (void)ignored;
#endif
}

#ifdef _WIN32
BOOL WINAPI console_cancel_handler(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) {
        return FALSE;
    }
    if (g_cancel.exchange(true, std::memory_order_relaxed)) {
        return FALSE;
    }
    announce_cancel();
    return TRUE;
}

void install_cancel_handler()
{
    SetConsoleCtrlHandler(console_cancel_handler, TRUE);
}
#else
extern "C" void console_cancel_handler(int)
{
    if (g_cancel.exchange(true, std::memory_order_relaxed)) {
        std::signal(SIGINT, SIG_DFL);
        std::raise(SIGINT);
        return;
    }
    announce_cancel();
}

void install_cancel_handler()
{
    std::signal(SIGINT, console_cancel_handler);
}
#endif

bool is_cancelled(const std::string& error)
{
    return error == "cancelled";
}

double seconds_since(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

std::string human_bytes(std::uint64_t bytes)
{
    static constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), unit == 0 ? "%.0f %s" : "%.2f %s", value,
                  units[unit]);
    return buffer;
}

std::string human_rate(double bytes_per_second)
{
    return human_bytes(static_cast<std::uint64_t>(std::max(0.0, bytes_per_second))) + "/s";
}

std::string percent(double value)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2f%%", value);
    return buffer;
}

void print_usage()
{
    std::puts(
        "lzatool - LZ + Huffman/rANS archiver\n"
        "\n"
        "Usage:\n"
        "  lzatool compress -o <archive> [options] <path>...\n"
        "      -l, --level    store|fast|balanced|maximum   (default balanced)\n"
        "      -c, --codec    auto|huffman|rans|store        (default auto)\n"
        "      -t, --threads  N                              (default all cores)\n"
        "      -b, --block    block size in MiB   (default: 1 fast, 2 balanced, 4 maximum)\n"
        "      --no-solid     do not pack small files into shared blocks\n"
        "      --no-dedup     store duplicate files again instead of referencing them\n"
        "      --redundancy   off|low|medium|high|max  Reed-Solomon parity\n"
        "                     (repairs damaged sectors; needs AVX2)\n"
        "\n"
        "  lzatool extract <archive> [-d <dir>] [-t N] [--no-overwrite] [--no-times]\n"
        "  lzatool list <archive>\n"
        "  lzatool verify <archive> [-t N] [--quick]\n"
        "  lzatool test <archive> [-t N]\n"
        "  lzatool repair <archive>\n"
        "\n"
        "  lzatool bench [--size MiB] [-l level] [-c codec] [-t N] [file]\n"
        "  lzatool train [--limit MiB] [-b KiB] [--write tuned_model.hpp] [path...]\n"
        "  lzatool info\n"
        "\n"
        "Ctrl+C stops a running command: compression deletes its partial output,\n"
        "extraction keeps the files it has already written.\n");
}

std::optional<lza::Level> parse_level(std::string_view text)
{
    if (text == "store" || text == "0") return lza::Level::Store;
    if (text == "fast" || text == "1") return lza::Level::Fast;
    if (text == "balanced" || text == "2") return lza::Level::Balanced;
    if (text == "maximum" || text == "max" || text == "3") return lza::Level::Maximum;
    return std::nullopt;
}

std::optional<lza::CodecPolicy> parse_policy(std::string_view text)
{
    if (text == "auto") return lza::CodecPolicy::Auto;
    if (text == "huffman" || text == "huff") return lza::CodecPolicy::Huffman;
    if (text == "rans" || text == "rANS" || text == "r") return lza::CodecPolicy::Rans;
    if (text == "store") return lza::CodecPolicy::Store;
    return std::nullopt;
}

bool parse_int(const char* text, long long& value)
{
    try {
        std::size_t used = 0;
        value = std::stoll(text, &used);
        return used != 0 && text[used] == '\0';
    } catch (...) {
        return false;
    }
}

void print_stats(const lza::ArchiveStats& stats, bool extraction)
{
    std::printf("  Input:          %s\n", human_bytes(stats.original_bytes).c_str());
    std::printf("  Output:         %s\n", human_bytes(stats.archive_bytes).c_str());
    if (stats.original_bytes != 0 && stats.archive_bytes != 0) {
        const double ratio = static_cast<double>(stats.archive_bytes) /
                             static_cast<double>(stats.original_bytes);
        std::printf("  Ratio:          %.3f  (%s of the input)\n", stats.ratio(),
                    percent(ratio * 100.0).c_str());
    }
    if (!extraction) {
        std::printf("  Payload:        %s\n", human_bytes(stats.payload_bytes).c_str());
        std::printf("  Metadata:       %s\n", human_bytes(stats.metadata_bytes).c_str());
        if (stats.redundancy != lza::Redundancy::Off) {
            const lza::RedundancySpec spec = lza::redundancy_spec(stats.redundancy);
            std::printf("  Redundancy:     %s, +%s (%s parity), repairs a %s hole\n",
                        spec.name, human_bytes(stats.redundancy_bytes).c_str(),
                        percent(spec.overhead()).c_str(),
                        human_bytes(lza::rs::contiguous_burst_bytes(stats.redundancy)).c_str());
        }
    } else if (stats.recovered) {
        std::printf("  Redundancy:     %s container, %llu frame(s), %llu repaired (%s)\n",
                    lza::redundancy_name(stats.redundancy),
                    static_cast<unsigned long long>(stats.recovery_frames),
                    static_cast<unsigned long long>(stats.repaired_frames),
                    human_bytes(stats.repaired_bytes).c_str());
        if (stats.unreadable_bytes != 0) {
            std::printf("  Unreadable:     %s — sectors the disk refused, restored "
                        "from parity\n",
                        human_bytes(stats.unreadable_bytes).c_str());
        }
    }
    std::printf("  Files/dirs:     %llu / %llu\n",
                static_cast<unsigned long long>(stats.files),
                static_cast<unsigned long long>(stats.dirs));
    std::printf("  Blocks:         %llu (lz %llu, entropy %llu, store %llu)\n",
                static_cast<unsigned long long>(stats.blocks),
                static_cast<unsigned long long>(stats.lz_blocks),
                static_cast<unsigned long long>(stats.entropy_blocks),
                static_cast<unsigned long long>(stats.store_blocks));
    if (!extraction) {
        std::printf("  Solid:          %llu group(s), %llu file(s)\n",
                    static_cast<unsigned long long>(stats.solid_groups),
                    static_cast<unsigned long long>(stats.solid_files));
        if (stats.duplicate_files != 0) {
            const double file_share = stats.files != 0
                                          ? 100.0 * static_cast<double>(stats.duplicate_files) /
                                                static_cast<double>(stats.files)
                                          : 0.0;
            const double byte_share =
                stats.original_bytes != 0
                    ? 100.0 * static_cast<double>(stats.duplicate_bytes) /
                          static_cast<double>(stats.original_bytes)
                    : 0.0;
            std::printf("  Duplicates:     %llu file(s) (%s), %s referenced (%s of the input)\n",
                        static_cast<unsigned long long>(stats.duplicate_files),
                        percent(file_share).c_str(),
                        human_bytes(stats.duplicate_bytes).c_str(),
                        percent(byte_share).c_str());
        }
        std::printf("  LZ matches:     %llu (rep %llu), matched bytes %s (%s)\n",
                    static_cast<unsigned long long>(stats.match_count),
                    static_cast<unsigned long long>(stats.rep_match_count),
                    human_bytes(stats.match_bytes).c_str(),
                    percent(stats.match_percent()).c_str());
        std::printf("  Entropy:        huffman %llu (%s), rANS %llu (%s), store %llu (%s)\n",
                    static_cast<unsigned long long>(stats.huffman_streams),
                    human_bytes(stats.huffman_bytes).c_str(),
                    static_cast<unsigned long long>(stats.rans_streams),
                    human_bytes(stats.rans_bytes).c_str(),
                    static_cast<unsigned long long>(stats.stored_streams),
                    human_bytes(stats.stored_bytes).c_str());
    }
    std::printf("  Time:           %.3f s\n", stats.seconds);
    if (!extraction && stats.protect_seconds > 0.0) {
        std::printf("  Parity:         %.3f s (Reed-Solomon pass after compressing)\n",
                    stats.protect_seconds);
    }
    if (!extraction && stats.io_seconds > 0.0) {
        const double share = stats.seconds > 0.0
                                 ? 100.0 * stats.io_seconds / stats.seconds
                                 : 0.0;
        std::printf("  I/O:            %.3f s (%s of the run, rest is compression)\n",
                    stats.io_seconds, percent(share).c_str());
    }
    if (stats.seconds > 0.0 && stats.original_bytes != 0) {
        const double rate = static_cast<double>(stats.original_bytes) /
                            stats.seconds;
        std::printf("  Throughput:     %s\n", human_rate(rate).c_str());
    }
    if (stats.avx2) {
        std::printf("  SIMD:           %s\n", lza::simd::backend_name());
    }
}

void print_progress(const lza::Progress& progress)
{
    static auto last = Clock::now() - std::chrono::seconds(10);
    const auto now = Clock::now();
    if (now - last < std::chrono::milliseconds(150) &&
        progress.input_done < progress.input_total) {
        return;
    }
    last = now;
    const char* label = "compress";
    if (progress.phase == lza::Progress::Phase::Extract) {
        label = "extract";
    } else if (progress.phase == lza::Progress::Phase::Verify) {
        label = "verify";
    }
    const double pct = progress.input_total == 0
                           ? 100.0
                           : 100.0 * static_cast<double>(progress.input_done) /
                                 static_cast<double>(progress.input_total);
    std::printf("\r  %-8s %6.1f%%  %s", label, pct, progress.current_name.c_str());
    std::fflush(stdout);
}

// --------------------------------------------------------------------- пути

void gather_files(const std::filesystem::path& path,
                  std::vector<std::filesystem::path>& out,
                  std::uint64_t max_file_bytes,
                  std::uint64_t& total_bytes,
                  std::uint64_t total_limit)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(status)) {
        return;
    }
    if (std::filesystem::is_directory(status)) {
        std::filesystem::directory_iterator it(
            path, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::directory_iterator end;
        std::vector<std::filesystem::path> children;
        while (!ec && it != end) {
            children.push_back(it->path());
            it.increment(ec);
        }
        std::sort(children.begin(), children.end());
        for (const auto& child : children) {
            if (total_bytes >= total_limit) {
                break;
            }
            gather_files(child, out, max_file_bytes, total_bytes, total_limit);
        }
        return;
    }
    if (!std::filesystem::is_regular_file(status)) {
        return;
    }
    const std::uint64_t size = std::filesystem::file_size(path, ec);
    if (ec || size == 0) {
        return;
    }
    const std::uint64_t take = std::min(size, max_file_bytes);
    if (total_bytes + take > total_limit) {
        return;
    }
    out.push_back(path);
    total_bytes += take;
}

std::vector<std::uint8_t> read_prefix(const std::filesystem::path& path,
                                      std::uint64_t limit)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(limit));
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(limit));
    data.resize(static_cast<std::size_t>(in.gcount()));
    return data;
}

// ------------------------------------------------------------------ команды

int command_compress(int argc, char** argv)
{
    std::optional<std::filesystem::path> output;
    std::vector<std::filesystem::path> inputs;
    lza::CompressOptions options;
    bool block_given = false;

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s requires a value\n", what);
                return nullptr;
            }
            return argv[++i];
        };
        if (arg == "-o" || arg == "--output") {
            const char* value = next("--output");
            if (value == nullptr) return 2;
            output = lza::path_from_utf8(value);
        } else if (arg == "-l" || arg == "--level") {
            const char* value = next("--level");
            if (value == nullptr) return 2;
            const auto level = parse_level(value);
            if (!level) {
                std::fprintf(stderr, "error: unknown level '%s'\n", value);
                return 2;
            }
            options.level = *level;
        } else if (arg == "-c" || arg == "--codec") {
            const char* value = next("--codec");
            if (value == nullptr) return 2;
            const auto policy = parse_policy(value);
            if (!policy) {
                std::fprintf(stderr, "error: unknown codec '%s'\n", value);
                return 2;
            }
            options.policy = *policy;
        } else if (arg == "-t" || arg == "--threads") {
            const char* value = next("--threads");
            if (value == nullptr) return 2;
            long long threads = 0;
            if (!parse_int(value, threads) || threads < 1) {
                std::fprintf(stderr, "error: invalid thread count\n");
                return 2;
            }
            options.threads = static_cast<int>(threads);
        } else if (arg == "-b" || arg == "--block") {
            const char* value = next("--block");
            if (value == nullptr) return 2;
            long long mib = 0;
            if (!parse_int(value, mib) || mib < 1 || mib > 64) {
                std::fprintf(stderr, "error: block size must be 1..64 MiB\n");
                return 2;
            }
            options.block_size = static_cast<std::uint32_t>(mib) << 20;
            block_given = true;
        } else if (arg == "--no-solid") {
            options.solid = false;
        } else if (arg == "--no-dedup") {
            options.dedup = false;
        } else if (arg == "--redundancy" || arg == "--rs") {
            const char* value = next("--redundancy");
            if (value == nullptr) return 2;
            lza::Redundancy level = lza::Redundancy::Off;
            if (!lza::parse_redundancy(value, level)) {
                std::fprintf(stderr, "error: unknown redundancy level '%s'\n", value);
                return 2;
            }
            if (level != lza::Redundancy::Off && !lza::rs::available()) {
                std::fprintf(stderr,
                             "error: Reed-Solomon redundancy needs an AVX2 CPU\n");
                return 2;
            }
            options.redundancy = level;
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "error: unknown option '%.*s'\n",
                         static_cast<int>(arg.size()), arg.data());
            return 2;
        } else {
            inputs.push_back(lza::path_from_utf8(arg));
        }
    }

    if (!output || inputs.empty()) {
        print_usage();
        return 2;
    }

    if (!block_given) {
        options.block_size = lza::default_block_size(options.level);
    }

    options.progress = [](const lza::Progress& progress) { print_progress(progress); };
    options.cancel = &g_cancel;

    lza::ArchiveStats stats;
    std::string error;
    const bool ok = lza::compress_paths(inputs, *output, options, stats, error);
    std::printf("\n");
    if (!ok) {
        if (is_cancelled(error)) {
            std::fprintf(stderr, "cancelled: nothing written\n");
            return 130;
        }
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    std::printf("Archive: %s\n", lza::path_to_utf8(*output).c_str());
    print_stats(stats, false);
    return 0;
}

int command_extract(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::filesystem::path archive = lza::path_from_utf8(argv[2]);
    std::filesystem::path destination = ".";
    lza::ExtractOptions options;

    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-d" || arg == "--directory") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --directory requires a value\n");
                return 2;
            }
            destination = lza::path_from_utf8(argv[++i]);
        } else if (arg == "--no-overwrite") {
            options.overwrite = false;
        } else if (arg == "--no-times") {
            options.restore_times = false;
        } else if (arg == "-t" || arg == "--threads") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --threads requires a value\n");
                return 2;
            }
            long long threads = 0;
            if (!parse_int(argv[++i], threads) || threads < 1) {
                std::fprintf(stderr, "error: invalid thread count\n");
                return 2;
            }
            options.threads = static_cast<int>(threads);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    options.progress = [](const lza::Progress& progress) { print_progress(progress); };
    options.cancel = &g_cancel;

    lza::ArchiveStats stats;
    std::string error;
    const bool ok = lza::extract_archive(archive, destination, options, stats, error);
    std::printf("\n");
    if (!ok) {
        if (is_cancelled(error)) {
            std::fprintf(stderr,
                         "cancelled: extraction stopped, files written so far kept\n");
            return 130;
        }
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    std::printf("Extracted to: %s\n", lza::path_to_utf8(destination).c_str());
    print_stats(stats, true);
    return 0;
}

int command_list(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::filesystem::path archive = lza::path_from_utf8(argv[2]);
    std::vector<lza::ArchiveEntryInfo> entries;
    std::string error;
    if (!lza::list_archive(archive, entries, error)) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    std::uint64_t files = 0;
    std::uint64_t dirs = 0;
    std::uint64_t total = 0;
    std::printf("  %-12s %-10s %s\n", "SIZE", "BLOCKS", "NAME");
    for (const auto& entry : entries) {
        if (entry.is_dir) {
            ++dirs;
            std::printf("  %-12s %-10s %s/\n", "<DIR>", "-", entry.name.c_str());
        } else {
            ++files;
            total += entry.size;
            std::printf("  %-12s %-10u %s\n", human_bytes(entry.size).c_str(),
                        entry.blocks, entry.name.c_str());
        }
    }
    std::printf("\n%llu files, %llu directories, %s uncompressed\n",
                static_cast<unsigned long long>(files),
                static_cast<unsigned long long>(dirs), human_bytes(total).c_str());
    return 0;
}

void print_verify_report(const std::filesystem::path& archive,
                         const lza::VerifyReport& report, bool deep)
{
    std::printf("Archive:  %s\n", lza::path_to_utf8(archive).c_str());
    std::printf("Level:    %s, block %s\n", lza::level_name(report.level),
                human_bytes(report.block_size).c_str());
    std::printf("Contents: %llu files, %llu directories, %llu blocks, %s\n",
                static_cast<unsigned long long>(report.files),
                static_cast<unsigned long long>(report.dirs),
                static_cast<unsigned long long>(report.blocks),
                human_bytes(report.original_bytes).c_str());
    std::printf("Footer:   %s\n", report.footer_ok ? "OK" : "damaged");
    if (report.archive_hash_checked) {
        std::printf("Hash:     %s\n",
                    report.archive_hash_ok ? "OK (LFSR-128)" : "damaged");
    }
    if (report.redundancy_container) {
        std::printf("Parity:   %s container, %llu frame(s), %llu repaired (%s)%s\n",
                    lza::redundancy_name(report.redundancy),
                    static_cast<unsigned long long>(report.recovery_frames),
                    static_cast<unsigned long long>(report.repaired_frames),
                    human_bytes(report.repaired_bytes).c_str(),
                    report.header_from_trailer ? ", header read from the trailer copy"
                                               : "");
        if (report.unreadable_bytes != 0) {
            std::printf("Unread:   %s of the container could not be read from the "
                        "disk and was restored from parity\n",
                        human_bytes(report.unreadable_bytes).c_str());
        }
    }
    if (deep) {
        std::printf("Checked:  %s of %s\n", human_bytes(report.verified_bytes).c_str(),
                    human_bytes(report.original_bytes).c_str());
    } else if (report.archive_hash_checked) {
        std::printf("Checked:  headers and archive hash (--quick)\n");
    } else {
        std::printf("Checked:  headers only (--quick)\n");
    }
}

int command_verify(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::filesystem::path archive = lza::path_from_utf8(argv[2]);
    lza::VerifyOptions options;

    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--quick") {
            options.deep = false;
        } else if (arg == "-t" || arg == "--threads") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --threads requires a value\n");
                return 2;
            }
            long long threads = 0;
            if (!parse_int(argv[++i], threads) || threads < 1) {
                std::fprintf(stderr, "error: invalid thread count\n");
                return 2;
            }
            options.threads = static_cast<int>(threads);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    options.progress = [](const lza::Progress& progress) { print_progress(progress); };
    options.cancel = &g_cancel;

    lza::VerifyReport report;
    std::string error;
    const bool ok = lza::verify_archive(archive, options, report, error);
    if (is_cancelled(error)) {
        std::printf("\n");
        std::fprintf(stderr, "cancelled: verification stopped\n");
        return 130;
    }
    // Отсутствие записанных проблем вместе с неудачной проверкой означает, что
    // архив даже не удалось разобрать (плохой заголовок, ошибка ввода-вывода,
    // отмена).
    const bool fatal = !ok && report.problems_total == 0 && report.problems.empty();
    if (!fatal && report.archive_bytes != 0) {
        std::printf("\n");
    }

    if (fatal) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    print_verify_report(archive, report, options.deep);

    if (ok) {
        std::printf("Result:   OK (%.2f s, %d threads)\n", report.seconds,
                    report.threads);
        return 0;
    }

    std::printf("Result:   FAILED — %llu problem(s), %llu bad block(s), "
                "%llu bad file(s)\n",
                static_cast<unsigned long long>(report.problems_total),
                static_cast<unsigned long long>(report.bad_blocks),
                static_cast<unsigned long long>(report.bad_files));
    for (const lza::VerifyProblem& problem : report.problems) {
        std::printf("  [%s @ %llu] %s: %s\n",
                    problem.member.empty() ? "archive" : problem.member.c_str(),
                    static_cast<unsigned long long>(problem.offset),
                    problem.member.empty() ? "structure" : "member",
                    problem.message.c_str());
    }
    if (report.problems_total > report.problems.size()) {
        std::printf("  ... and %llu more problem(s)\n",
                    static_cast<unsigned long long>(report.problems_total -
                                                    report.problems.size()));
    }
    std::fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
}

int command_test(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::filesystem::path archive = lza::path_from_utf8(argv[2]);
    lza::TestOptions options;

    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-t" || arg == "--threads") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --threads requires a value\n");
                return 2;
            }
            long long threads = 0;
            if (!parse_int(argv[++i], threads) || threads < 1) {
                std::fprintf(stderr, "error: invalid thread count\n");
                return 2;
            }
            options.threads = static_cast<int>(threads);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    options.progress = [](const lza::Progress& progress) { print_progress(progress); };
    options.cancel = &g_cancel;

    lza::TestReport report;
    std::string error;
    const bool ok = lza::test_archive(archive, options, report, error);
    if (is_cancelled(error)) {
        std::printf("\n");
        std::fprintf(stderr, "cancelled: test stopped\n");
        return 130;
    }
    const bool fatal = !ok && !report.verify.ok &&
                       report.verify.problems_total == 0 &&
                       report.verify.problems.empty();
    if (!fatal) {
        std::printf("\n");
    }
    if (fatal) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    print_verify_report(archive, report.verify, true);

    if (!report.verify.ok) {
        std::printf("Result:   FAILED — %llu problem(s), %llu bad block(s), "
                    "%llu bad file(s)\n",
                    static_cast<unsigned long long>(report.verify.problems_total),
                    static_cast<unsigned long long>(report.verify.bad_blocks),
                    static_cast<unsigned long long>(report.verify.bad_files));
        for (const lza::VerifyProblem& problem : report.verify.problems) {
            std::printf("  [%s @ %llu] %s: %s\n",
                        problem.member.empty() ? "archive" : problem.member.c_str(),
                        static_cast<unsigned long long>(problem.offset),
                        problem.member.empty() ? "structure" : "member",
                        problem.message.c_str());
        }
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    if (!report.extracted) {
        std::printf("Extract:  FAILED\n");
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    std::printf("Extract:  OK — %llu files, %llu directories, %s written in %.2f s\n",
                static_cast<unsigned long long>(report.extracted_files),
                static_cast<unsigned long long>(report.extracted_dirs),
                human_bytes(report.extracted_bytes).c_str(),
                report.extract_seconds);
    std::printf("Result:   %s (%.2f s total, %d threads)\n",
                ok ? "OK" : "FAILED", report.seconds, report.verify.threads);
    if (!ok) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    return 0;
}

int command_repair(int argc, char** argv)
{
    if (argc < 3) {
        print_usage();
        return 2;
    }
    const std::filesystem::path archive = lza::path_from_utf8(argv[2]);

    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        }
        std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
        return 2;
    }

    lza::RepairOptions options;
    options.progress = [](const lza::Progress& progress) { print_progress(progress); };
    options.cancel = &g_cancel;

    lza::RepairReport report;
    std::string error;
    const bool ok = lza::repair_archive(archive, options, report, error);
    std::printf("\n");
    if (!ok) {
        if (is_cancelled(error)) {
            std::fprintf(stderr, "cancelled: the archive was left untouched\n");
            return 130;
        }
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    std::printf("Archive:  %s\n", lza::path_to_utf8(archive).c_str());
    std::printf("Parity:   %s, %llu frame(s)\n", lza::redundancy_name(report.level),
                static_cast<unsigned long long>(report.frames));
    if (!report.rewritten) {
        std::printf("Result:   OK — no damage, the file was not rewritten\n");
    } else if (report.repaired_frames == 0) {
        std::printf("Result:   OK — container rebuilt in %.2f s\n", report.seconds);
    } else {
        std::printf("Repaired: %llu frame(s), %s of archive data\n",
                    static_cast<unsigned long long>(report.repaired_frames),
                    human_bytes(report.repaired_bytes).c_str());
        std::printf("Result:   OK — parities restored in %.2f s\n", report.seconds);
    }
    if (report.unreadable_bytes != 0) {
        std::printf("Unread:   %s of the container could not be read from the disk "
                    "and was restored from parity\n",
                    human_bytes(report.unreadable_bytes).c_str());
    }
    if (report.header_from_trailer) {
        std::printf("Note:     the leading header sector was damaged; the trailer "
                    "copy was used\n");
    }
    return 0;
}

std::vector<std::uint8_t> make_bench_data(std::size_t size)
{
    std::vector<std::uint8_t> data;
    data.reserve(size);
    std::mt19937 rng(0xC0FFEEu);

    // Смесь текста, структурированного двоичного кода и несжимаемого шума.
    // Блоки видят разное содержимое, поэтому эвристика на блок действительно
    // проверяется.
    std::size_t piece = 0;
    while (data.size() < size) {
        const std::size_t remaining = size - data.size();
        const std::size_t take = std::min<std::size_t>(remaining, 1u << 20);
        const std::size_t target = data.size() + take;
        switch (piece % 5) {
        case 0: {
            static constexpr std::string_view text =
                "The quick brown fox jumps over the lazy dog. Compression is a "
                "tradeoff between ratio and speed. LZ77 tokens plus Huffman or "
                "rANS entropy coding. ";
            while (data.size() < target) {
                const std::size_t room = target - data.size();
                const std::size_t add = std::min(room, text.size());
                data.insert(data.end(), text.begin(),
                            text.begin() + static_cast<std::ptrdiff_t>(add));
            }
            break;
        }
        case 1:
            while (data.size() < target) {
                const std::size_t i = data.size() & ((1u << 20) - 1);
                data.push_back(static_cast<std::uint8_t>((i * 7u + (i >> 9)) & 0xFFu));
            }
            break;
        case 2:
            while (data.size() < target) {
                data.push_back(static_cast<std::uint8_t>(rng()));
            }
            break;
        case 3:
            while (data.size() < target) {
                const std::size_t i = data.size() & ((1u << 20) - 1);
                data.push_back(static_cast<std::uint8_t>(i % 251 < 32 ? 0 : (i & 0x0F)));
            }
            break;
        default:
            while (data.size() < target) {
                const std::size_t i = data.size() & ((1u << 20) - 1);
                data.push_back(static_cast<std::uint8_t>((i * i) >> 3));
            }
            break;
        }
        ++piece;
    }
    data.resize(size);
    return data;
}

int command_bench(int argc, char** argv)
{
    lza::CompressOptions options;
    options.threads = 0;
    std::size_t size = 32u << 20;
    std::optional<std::filesystem::path> input;
    bool run_all_levels = true;

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--size") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --size requires a value\n");
                return 2;
            }
            long long mib = 0;
            if (!parse_int(argv[++i], mib) || mib < 1) {
                std::fprintf(stderr, "error: invalid size\n");
                return 2;
            }
            size = static_cast<std::size_t>(mib) << 20;
        } else if (arg == "-l" || arg == "--level") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --level requires a value\n");
                return 2;
            }
            const auto level = parse_level(argv[++i]);
            if (!level) {
                std::fprintf(stderr, "error: invalid level\n");
                return 2;
            }
            options.level = *level;
            run_all_levels = false;
        } else if (arg == "-c" || arg == "--codec") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --codec requires a value\n");
                return 2;
            }
            const auto policy = parse_policy(argv[++i]);
            if (!policy) {
                std::fprintf(stderr, "error: invalid codec\n");
                return 2;
            }
            options.policy = *policy;
        } else if (arg == "-t" || arg == "--threads") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --threads requires a value\n");
                return 2;
            }
            long long threads = 0;
            if (!parse_int(argv[++i], threads) || threads < 1) {
                std::fprintf(stderr, "error: invalid thread count\n");
                return 2;
            }
            options.threads = static_cast<int>(threads);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        } else {
            input = lza::path_from_utf8(argv[i]);
        }
    }

    std::vector<std::uint8_t> data;
    if (input) {
        std::error_code ec;
        const std::uint64_t file_size = std::filesystem::file_size(*input, ec);
        if (ec) {
            std::fprintf(stderr, "error: cannot read %s\n", lza::path_to_utf8(*input).c_str());
            return 1;
        }
        const std::uint64_t limit = std::min<std::uint64_t>(file_size, 1ull << 30);
        data = read_prefix(*input, limit);
        std::printf("Input: %s (%s)\n", lza::path_to_utf8(*input).c_str(),
                    human_bytes(data.size()).c_str());
    } else {
        std::printf("Synthetic mixed corpus: %s\n", human_bytes(size).c_str());
        data = make_bench_data(size);
    }
    std::printf("SIMD: %s, threads: %d, block: %s\n\n", lza::simd::backend_name(),
                options.threads <= 0 ? static_cast<int>(std::thread::hardware_concurrency())
                                     : options.threads,
                human_bytes(options.block_size).c_str());

    const lza::Level levels[] = {lza::Level::Fast, lza::Level::Balanced,
                                 lza::Level::Maximum};
    const std::uint64_t original = data.size();

    std::printf("  %-9s %-6s %12s %8s %12s %12s %10s\n", "LEVEL", "CODEC", "SIZE",
                "RATIO", "COMP MB/s", "DECOMP MB/s", "BLOCKS");
    for (const lza::Level level : levels) {
        if (!run_all_levels && level != options.level) {
            continue;
        }
        options.level = level;
        options.block_size = lza::default_block_size(level);

        std::vector<std::uint8_t> compressed;
        lza::ArchiveStats stats;
        std::string error;
        const auto t0 = Clock::now();
        if (!lza::compress_buffer(data, options, compressed, &stats, error)) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        const double ctime = seconds_since(t0);

        std::vector<std::uint8_t> restored;
        const auto t1 = Clock::now();
        if (!lza::decompress_buffer(compressed, restored, error)) {
            std::fprintf(stderr, "error: decompress: %s\n", error.c_str());
            return 1;
        }
        const double dtime = seconds_since(t1);
        if (restored != data) {
            std::fprintf(stderr, "error: benchmark roundtrip mismatch\n");
            return 1;
        }

        const double ratio = static_cast<double>(original) /
                             static_cast<double>(std::max<std::size_t>(1, compressed.size()));
        std::printf("  %-9s %-6s %12s %8.3f %12.1f %12.1f %10llu\n",
                    lza::level_name(level), lza::codec_policy_name(options.policy),
                    human_bytes(compressed.size()).c_str(), ratio,
                    static_cast<double>(original) / ctime / 1e6,
                    static_cast<double>(original) / dtime / 1e6,
                    static_cast<unsigned long long>(stats.blocks));
    }

    if (run_all_levels) {
        // Дополнительная строка, чтобы показать чистые энтропийные кодеры без
        // LZ — именно с ними сравнивает эвристика на поток.
        options.level = lza::Level::Balanced;
        for (const lza::CodecPolicy policy : {lza::CodecPolicy::Huffman,
                                              lza::CodecPolicy::Rans}) {
            options.policy = policy;
            std::vector<std::uint8_t> compressed;
            lza::ArchiveStats stats;
            std::string error;
            const auto t0 = Clock::now();
            if (!lza::compress_buffer(data, options, compressed, &stats, error)) {
                continue;
            }
            const double ctime = seconds_since(t0);
            std::vector<std::uint8_t> restored;
            const auto t1 = Clock::now();
            if (!lza::decompress_buffer(compressed, restored, error)) {
                continue;
            }
            const double dtime = seconds_since(t1);
            const double ratio = static_cast<double>(original) /
                                 static_cast<double>(std::max<std::size_t>(1, compressed.size()));
            std::printf("  %-9s %-6s %12s %8.3f %12.1f %12.1f %10llu\n",
                        "Balanced", lza::codec_policy_name(policy),
                        human_bytes(compressed.size()).c_str(), ratio,
                        static_cast<double>(original) / ctime / 1e6,
                        static_cast<double>(original) / dtime / 1e6,
                        static_cast<unsigned long long>(stats.blocks));
        }
    }
    return 0;
}

// ------------------------------------------------------------------ обучение

struct StreamSample {
    std::uint32_t size = 0;
    std::uint64_t huffman_actual = 0;
    std::uint64_t rans_actual = 0;
    double huffman_estimate = 0.0;
    double rans_estimate = 0.0;
};

struct LevelReport {
    lza::Level level = lza::Level::Balanced;
    std::uint64_t streams = 0;
    std::uint64_t huffman_wins = 0;
    std::uint64_t rans_wins = 0;
    std::uint64_t store_wins = 0;
    std::uint64_t oracle_bytes = 0;
    std::uint64_t auto_bytes = 0;
    std::uint64_t forced_huffman = 0;
    std::uint64_t forced_rans = 0;
    double best_penalty = 1.0;
    double best_regret = 0.0;
};

double model_regret(const std::vector<StreamSample>& samples, double rans_penalty)
{
    double regret = 0.0;
    for (const auto& sample : samples) {
        if (sample.size <= lza::tuned::kExactTrialLimit || sample.size == 0) {
            continue;
        }
        const std::uint64_t oracle =
            std::min({static_cast<std::uint64_t>(sample.size), sample.huffman_actual,
                      sample.rans_actual});
        double rscore = sample.rans_estimate *
                        (sample.size < lza::tuned::kRansMinBytes ? 1.04 : 1.0) *
                        rans_penalty;
        std::uint64_t chosen = sample.size;
        if (rscore < sample.huffman_estimate && rscore < static_cast<double>(sample.size)) {
            chosen = sample.rans_actual;
        } else if (sample.huffman_estimate < static_cast<double>(sample.size)) {
            chosen = sample.huffman_actual;
        }
        regret += static_cast<double>(chosen) - static_cast<double>(oracle);
    }
    return regret;
}

int command_train(int argc, char** argv)
{
    std::uint64_t limit_mib = 64;
    std::uint32_t block_kib = 256;
    std::optional<std::filesystem::path> write_path;
    std::vector<std::filesystem::path> roots;

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--limit") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --limit requires a value\n");
                return 2;
            }
            long long mib = 0;
            if (!parse_int(argv[++i], mib) || mib < 1) {
                std::fprintf(stderr, "error: invalid limit\n");
                return 2;
            }
            limit_mib = static_cast<std::uint64_t>(mib);
        } else if (arg == "-b" || arg == "--block") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --block requires a value\n");
                return 2;
            }
            long long kib = 0;
            if (!parse_int(argv[++i], kib) || kib < 16 || kib > 8192) {
                std::fprintf(stderr, "error: block size must be 16..8192 KiB\n");
                return 2;
            }
            block_kib = static_cast<std::uint32_t>(kib);
        } else if (arg == "--write") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: --write requires a value\n");
                return 2;
            }
            write_path = lza::path_from_utf8(argv[++i]);
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        } else {
            roots.push_back(lza::path_from_utf8(argv[i]));
        }
    }

    if (roots.empty()) {
        std::error_code ec;
        roots.push_back(std::filesystem::current_path(ec));
    }

    const std::uint64_t limit = limit_mib << 20;
    std::vector<std::filesystem::path> files;
    std::uint64_t sampled = 0;
    for (const auto& root : roots) {
        if (sampled >= limit) {
            break;
        }
        // Берём не больше 2 MiB из одного файла, чтобы корпус охватывал много
        // форматов, а не один огромный архив.
        gather_files(root, files, 2u << 20, sampled, limit);
    }
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());

    if (files.empty()) {
        std::fprintf(stderr, "error: no readable files found\n");
        return 1;
    }
    std::printf("Training corpus: %llu files, %s\n",
                static_cast<unsigned long long>(files.size()),
                human_bytes(sampled).c_str());

    const std::uint32_t block_size = block_kib << 10;
    const lza::Level levels[] = {lza::Level::Fast, lza::Level::Balanced,
                                 lza::Level::Maximum};
    std::map<lza::Level, LevelReport> reports;

    for (const lza::Level level : levels) {
        LevelReport report;
        report.level = level;
        std::vector<StreamSample> list;

        const auto start = Clock::now();
        for (const auto& file : files) {
            const std::vector<std::uint8_t> data = read_prefix(file, 2u << 20);
            if (data.empty()) {
                continue;
            }
            for (std::size_t offset = 0; offset < data.size(); offset += block_size) {
                const std::size_t length =
                    std::min<std::size_t>(block_size, data.size() - offset);
                const std::span<const std::uint8_t> block(data.data() + offset, length);

                lza::lz::Params params = lza::lz::params_for(level);
                params.max_match = std::min<std::uint32_t>(
                    lza::lz::kMaxMatchSearch, static_cast<std::uint32_t>(block_size));
                lza::lz::BlockStreams streams;
                lza::lz::compress(block.data(), block.size(), params, streams);

                std::vector<std::span<const std::uint8_t>> raw;
                raw.emplace_back(streams.ctrl);
                for (const auto& lit : streams.literals) {
                    raw.emplace_back(lit);
                }
                raw.emplace_back(streams.len);
                raw.emplace_back(streams.dslot);
                raw.emplace_back(streams.dbytes);
                raw.emplace_back(streams.rep);

                for (const auto span : raw) {
                    if (span.empty()) {
                        continue;
                    }
                    const lza::EncodedStream h =
                        lza::encode_stream(span, level, lza::CodecPolicy::Huffman);
                    const lza::EncodedStream r =
                        lza::encode_stream(span, level, lza::CodecPolicy::Rans);
                    const lza::StreamEstimate est =
                        lza::estimate_stream(span, level, lza::CodecPolicy::Auto);
                    StreamSample sample;
                    sample.size = static_cast<std::uint32_t>(span.size());
                    sample.huffman_actual =
                        h.codec == lza::EntropyCodec::Store ? span.size() : h.data.size();
                    sample.rans_actual =
                        r.codec == lza::EntropyCodec::Store ? span.size() : r.data.size();
                    sample.huffman_estimate = static_cast<double>(est.huffman_bytes);
                    sample.rans_estimate = static_cast<double>(est.rans_bytes);

                    const std::uint64_t best =
                        std::min({static_cast<std::uint64_t>(span.size()),
                                  sample.huffman_actual, sample.rans_actual});
                    if (best == sample.huffman_actual) {
                        ++report.huffman_wins;
                    } else if (best == sample.rans_actual) {
                        ++report.rans_wins;
                    } else {
                        ++report.store_wins;
                    }
                    report.oracle_bytes += best;
                    report.forced_huffman += sample.huffman_actual;
                    report.forced_rans += sample.rans_actual;
                    ++report.streams;
                    list.push_back(sample);
                }
            }
        }

        // Находим коэффициент штрафа, минимизирующий потери модели по размеру.
        double best_penalty = 1.0;
        double best_regret = model_regret(list, 1.0);
        for (double p = 0.96; p <= 1.15001; p += 0.002) {
            const double regret = model_regret(list, p);
            if (regret < best_regret) {
                best_regret = regret;
                best_penalty = p;
            }
        }
        report.best_penalty = best_penalty;
        report.best_regret = best_regret;

        // Итоговый размер, который выбрала бы поставляемая модель, по той же
        // самой формуле оценки, что и в estimate_stream().
        std::uint64_t auto_bytes = 0;
        for (const auto& sample : list) {
            if (sample.size <= lza::tuned::kExactTrialLimit) {
                auto_bytes += std::min({static_cast<std::uint64_t>(sample.size),
                                        sample.huffman_actual, sample.rans_actual});
                continue;
            }
            double rans_score = sample.rans_estimate;
            if (level == lza::Level::Fast) {
                rans_score *= lza::tuned::kFastRansPenalty;
            } else if (level == lza::Level::Balanced) {
                rans_score *= lza::tuned::kBalancedRansPenalty;
            }
            if (sample.size < lza::tuned::kRansMinBytes) {
                rans_score *= 1.04;
            }
            double huffman_score = sample.huffman_estimate;
            if (level == lza::Level::Maximum) {
                huffman_score *= lza::tuned::kMaxHuffmanPenalty;
            }
            if (rans_score < huffman_score &&
                rans_score < static_cast<double>(sample.size)) {
                auto_bytes += sample.rans_actual;
            } else if (huffman_score < static_cast<double>(sample.size)) {
                auto_bytes += sample.huffman_actual;
            } else {
                auto_bytes += sample.size;
            }
        }
        report.auto_bytes = auto_bytes;
        reports[level] = report;

        std::printf("  %-9s  %6llu streams  oracle %s  auto %s  (regret %s)  "
                    "h/r/store %llu/%llu/%llu  best penalty %.3f  %.1fs\n",
                    lza::level_name(level),
                    static_cast<unsigned long long>(report.streams),
                    human_bytes(report.oracle_bytes).c_str(),
                    human_bytes(report.auto_bytes).c_str(),
                    percent(100.0 * static_cast<double>(report.auto_bytes - report.oracle_bytes) /
                            static_cast<double>(std::max<std::uint64_t>(1, report.oracle_bytes)))
                        .c_str(),
                    static_cast<unsigned long long>(report.huffman_wins),
                    static_cast<unsigned long long>(report.rans_wins),
                    static_cast<unsigned long long>(report.store_wins),
                    report.best_penalty, seconds_since(start));
    }

    // Измеряем пропускную способность декодера на реальных потоках.  Эвристика
    // использует результат как нижнюю границу скорости: rANS должен экономить
    // больше, чем стоит время его декодирования, чтобы его предпочитали на
    // уровнях, ориентированных на скорость.
    double huffman_mb = 0.0;
    double rans_mb = 0.0;
    {
        struct RansBlob {
            std::vector<std::uint8_t> data;
            std::uint32_t raw = 0;
        };
        std::vector<std::vector<std::uint8_t>> hblobs;
        std::vector<RansBlob> rblobs;
        std::uint64_t hraw = 0;
        std::uint64_t rraw = 0;
        for (const auto& file : files) {
            if (hraw > (24u << 20) && rraw > (24u << 20)) {
                break;
            }
            const std::vector<std::uint8_t> data = read_prefix(file, 1u << 20);
            if (data.empty()) {
                continue;
            }
            if (hraw <= (24u << 20)) {
                const lza::EncodedStream h =
                    lza::encode_stream(data, lza::Level::Balanced,
                                       lza::CodecPolicy::Huffman);
                if (h.codec == lza::EntropyCodec::Huffman && h.data.size() < data.size()) {
                    hblobs.push_back(h.data);
                    hraw += data.size();
                }
            }
            if (rraw <= (24u << 20)) {
                const lza::EncodedStream r =
                    lza::encode_stream(data, lza::Level::Balanced,
                                       lza::CodecPolicy::Rans);
                if (r.codec == lza::EntropyCodec::Rans && r.data.size() < data.size()) {
                    rblobs.push_back({r.data, static_cast<std::uint32_t>(data.size())});
                    rraw += data.size();
                }
            }
        }

        std::uint64_t decoded_h = 0;
        const auto th0 = Clock::now();
        for (const auto& blob : hblobs) {
            std::vector<std::uint8_t> out = huffman::decompress(blob);
            decoded_h += out.size();
        }
        const double th = seconds_since(th0);

        std::uint64_t decoded_r = 0;
        const auto tr0 = Clock::now();
        for (const auto& blob : rblobs) {
            std::vector<std::uint8_t> out(blob.raw);
            rans::Rans coder;
            if (!coder.decode(blob.data.data(), static_cast<std::uint32_t>(blob.data.size()),
                              out.data(), blob.raw)) {
                std::printf("rANS decode self-check failed\n");
                return 1;
            }
            decoded_r += out.size();
        }
        const double tr = seconds_since(tr0);

        huffman_mb = th > 0.0 ? static_cast<double>(decoded_h) / th / 1e6 : 0.0;
        rans_mb = tr > 0.0 ? static_cast<double>(decoded_r) / tr / 1e6 : 0.0;
    }

    double speed_ratio = 1.0;
    if (huffman_mb > 0.0 && rans_mb > 0.0) {
        speed_ratio = rans_mb / huffman_mb;
        std::printf("\nDecoder speed: Huffman %.1f MB/s, rANS %.1f MB/s (rANS/Huffman %.2f)\n",
                    huffman_mb, rans_mb, speed_ratio);
    }

    const double fast_fit = reports[lza::Level::Fast].best_penalty;
    const double balanced_fit = reports[lza::Level::Balanced].best_penalty;
    const double fast_speed_floor =
        speed_ratio < 1.0 ? 1.0 + (1.0 - speed_ratio) * 1.5 : 1.0;
    const double balanced_speed_floor =
        speed_ratio < 1.0 ? 1.0 + (1.0 - speed_ratio) * 0.5 : 1.0;
    const double fast_penalty =
        std::clamp(std::max(fast_fit, fast_speed_floor), 0.96, 1.25);
    const double balanced_penalty =
        std::clamp(std::max(balanced_fit, balanced_speed_floor), 0.96, 1.15);

    std::printf("\nSuggested constants:\n"
                "  kFastRansPenalty     = %.3f  (size fit %.3f, speed floor %.3f)\n"
                "  kBalancedRansPenalty = %.3f  (size fit %.3f, speed floor %.3f)\n"
                "  kMaxHuffmanPenalty   = 1.000\n",
                fast_penalty, fast_fit, fast_speed_floor,
                balanced_penalty, balanced_fit, balanced_speed_floor);

    if (write_path) {
        std::ofstream out(*write_path, std::ios::trunc);
        if (!out) {
            std::fprintf(stderr, "error: cannot write %s\n",
                         lza::path_to_utf8(*write_path).c_str());
            return 1;
        }
        // Заголовок содержит double-константы: при системной локали с запятой
        // в качестве десятичного разделителя получился бы невалидный C++.
        out.imbue(std::locale::classic());
        out << "#pragma once\n\n"
               "// Generated by `lzatool train`.  Do not edit by hand.\n"
               "//\n"
               "// Corpus: "
            << files.size() << " files, " << human_bytes(sampled)
            << ", block " << block_kib << " KiB.\n"
               "// The penalties bias the size estimate towards the faster table\n"
               "// decoder except at Maximum, where ratio wins.\n\n"
               "#include <cstdint>\n\n"
               "#include \"format.h\"\n\n"
               "namespace lza::tuned {\n\n"
            << "inline constexpr std::uint32_t kRansMinBytes = " << lza::tuned::kRansMinBytes
            << ";\n"
            << "inline constexpr std::uint32_t kExactTrialLimit = "
            << lza::tuned::kExactTrialLimit << ";\n\n"
            << "inline constexpr double kFastRansPenalty = " << fast_penalty << ";\n"
            << "inline constexpr double kBalancedRansPenalty = " << balanced_penalty << ";\n"
            << "inline constexpr double kMaxHuffmanPenalty = 1.000;\n\n"
            << "inline constexpr Level kDefaultLevel = Level::Balanced;\n\n"
            << "inline constexpr double kMinMatchCoverage = "
            << lza::tuned::kMinMatchCoverage << ";\n\n"
               "} // namespace lza::tuned\n";
        std::printf("\nWrote %s\n", lza::path_to_utf8(*write_path).c_str());
    }
    return 0;
}

int command_info()
{
    std::printf("LZ Archiver core\n");
    std::printf("  Archive version: %u (LFSR-128 hash)\n",
                static_cast<unsigned>(lza::kArchiveFormatVersion));
    std::printf("  Buffer version:  %u\n",
                static_cast<unsigned>(lza::kBufferFormatVersion));
    std::printf("  SIMD backend:    %s\n", lza::simd::backend_name());
    std::printf("  Hardware threads:%u\n", std::thread::hardware_concurrency());
    std::printf("  Levels:          store, fast, balanced, maximum\n");
    std::printf("  Entropy codecs:  canonical Huffman, 4-way rANS, store\n");
    std::printf("  Heuristic:       fast %.3f, balanced %.3f, maxHuff %.3f, "
                "exactTrial<=%u\n",
                lza::tuned::kFastRansPenalty, lza::tuned::kBalancedRansPenalty,
                lza::tuned::kMaxHuffmanPenalty, lza::tuned::kExactTrialLimit);
    std::printf("  Window:          %s, block default: %s\n",
                human_bytes(lza::lz::kMaxMatchSearch).c_str(),
                human_bytes(lza::CompressOptions{}.block_size).c_str());
    std::printf("  Redundancy:      %s\n",
                lza::rs::available() ? "Reed-Solomon (AVX2) available"
                                     : "Reed-Solomon (AVX2) unavailable on this CPU");
    std::printf("    %-8s %-6s %-6s %-10s %s\n", "level", "k", "parity", "overhead",
                "repairs");
    for (lza::Redundancy level :
         {lza::Redundancy::Low, lza::Redundancy::Medium, lza::Redundancy::High,
          lza::Redundancy::Maximum}) {
        const lza::RedundancySpec spec = lza::redundancy_spec(level);
        std::printf("    %-8s %-6u %-6u %-10s %s hole\n", spec.name,
                    static_cast<unsigned>(spec.k),
                    static_cast<unsigned>(spec.parity()),
                    percent(spec.overhead()).c_str(),
                    human_bytes(lza::rs::contiguous_burst_bytes(level)).c_str());
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    install_cancel_handler();
    if (argc < 2) {
        print_usage();
        return 0;
    }
    const std::string_view command = argv[1];
    try {
        if (command == "compress" || command == "c") {
            return command_compress(argc, argv);
        }
        if (command == "extract" || command == "x") {
            return command_extract(argc, argv);
        }
        if (command == "list" || command == "l") {
            return command_list(argc, argv);
        }
        if (command == "verify" || command == "v") {
            return command_verify(argc, argv);
        }
        if (command == "test") {
            return command_test(argc, argv);
        }
        if (command == "repair" || command == "r") {
            return command_repair(argc, argv);
        }
        if (command == "bench" || command == "b") {
            return command_bench(argc, argv);
        }
        if (command == "train" || command == "t") {
            return command_train(argc, argv);
        }
        if (command == "info" || command == "i") {
            return command_info();
        }
        if (command == "-h" || command == "--help" || command == "help") {
            print_usage();
            return 0;
        }
        std::fprintf(stderr, "error: unknown command '%.*s'\n",
                     static_cast<int>(command.size()), command.data());
        print_usage();
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
