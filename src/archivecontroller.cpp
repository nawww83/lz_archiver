#include "archivecontroller.h"

#include "format.h"
#include "simd.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <utility>

namespace {

QString from_utf8(const std::string& text)
{
    return QString::fromUtf8(text.data(), static_cast<int>(text.size()));
}

QString level_text(lza::Level level)
{
    return QString::fromLatin1(lza::level_name(level));
}

QString policy_text(lza::CodecPolicy policy)
{
    return QString::fromLatin1(lza::codec_policy_name(policy));
}

QString redundancy_text(lza::Redundancy level)
{
    if (level == lza::Redundancy::Off) {
        return QStringLiteral("нет");
    }
    return QString::fromLatin1(lza::redundancy_name(level));
}

QString event_status(lza::Progress::Phase phase)
{
    switch (phase) {
    case lza::Progress::Phase::Compress:
        return QStringLiteral("Сжатие…");
    case lza::Progress::Phase::Protect:
        return QStringLiteral("Защита архива…");
    case lza::Progress::Phase::Recover:
        return QStringLiteral("Восстановление архива…");
    case lza::Progress::Phase::Extract:
        return QStringLiteral("Извлечение…");
    case lza::Progress::Phase::List:
        return QStringLiteral("Чтение архива…");
    case lza::Progress::Phase::Verify:
        return QStringLiteral("Проверка архива…");
    }
    return QStringLiteral("Работа…");
}

} // namespace

ArchiveController::ArchiveController(QObject* parent)
    : QObject(parent)
    , lastProgress_(std::chrono::steady_clock::now() - std::chrono::seconds(1))
{
}

ArchiveController::~ArchiveController()
{
    cancel_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
}

QString ArchiveController::backend() const
{
    return QString::fromLatin1(lza::simd::backend_name());
}

bool ArchiveController::avx2() const
{
    return lza::simd::has_avx2();
}

QString ArchiveController::buildType() const
{
#ifdef QT_DEBUG
    return QStringLiteral("Debug");
#else
    return QStringLiteral("Release");
#endif
}

int ArchiveController::idealThreads() const
{
    const unsigned hardware = std::thread::hardware_concurrency();
    return static_cast<int>(std::clamp(hardware == 0 ? 2u : hardware, 1u, 16u));
}

void ArchiveController::startJob(Job job, const QString& status)
{
    if (busy_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }

    cancel_.store(false, std::memory_order_relaxed);
    progress_ = 0.0;
    status_ = status;
    currentName_.clear();
    lastError_.clear();
    elapsed_ = 0.0;
    lastProgress_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    emit busyChanged();
    emit statusChanged();
    emit progressChanged();

    worker_ = std::thread([this, job = std::move(job)]() mutable {
        try {
            job();
        } catch (const std::exception& e) {
            const QString message = QString::fromUtf8(e.what());
            QMetaObject::invokeMethod(
                this,
                [this, message] {
                    setError(message);
                    completeJob(false, message);
                },
                Qt::QueuedConnection);
        } catch (...) {
            QMetaObject::invokeMethod(
                this,
                [this] {
                    const QString message = QStringLiteral("Неизвестная ошибка");
                    setError(message);
                    completeJob(false, message);
                },
                Qt::QueuedConnection);
        }
        // После колбэка завершения ничего не отправляется: `completeJob`
        // сбрасывает флаг занятости и затем испускает `finished`, поэтому
        // обработчик может сразу запустить следующую задачу.
    });
}

void ArchiveController::completeJob(bool success, const QString& message)
{
    busy_.store(false, std::memory_order_release);
    emit busyChanged();
    emit finished(success, message);
}

void ArchiveController::setError(const QString& error)
{
    lastError_ = error;
    status_ = QStringLiteral("Ошибка: %1").arg(error);
    emit lastErrorChanged();
    emit statusChanged();
}

void ArchiveController::failJob(const QString& error)
{
    // Вызывается в рабочем потоке.  Отмена — не ошибка: ядро уже удалило
    // частично записанный архив, поэтому в строке состояния показывается
    // нейтральное «остановлено», а не ошибка.
    const bool cancelled =
        cancel_.load(std::memory_order_relaxed) ||
        error == QLatin1String("cancelled");
    QMetaObject::invokeMethod(
        this,
        [this, error, cancelled] {
            if (cancelled) {
                progress_ = 0.0;
                currentName_.clear();
                lastError_.clear();
                status_ = QStringLiteral("Отменено");
                emit progressChanged();
                emit lastErrorChanged();
                emit statusChanged();
                completeJob(false, QStringLiteral("Отменено пользователем"));
                return;
            }
            setError(error);
            completeJob(false, error);
        },
        Qt::QueuedConnection);
}

void ArchiveController::publishProgress(const QString& status, double progress,
                                        const QString& current, double elapsed)
{
    progress_ = std::clamp(progress, 0.0, 100.0);
    status_ = status;
    currentName_ = current;
    elapsed_ = elapsed;
    emit progressChanged();
    emit statusChanged();
}

void ArchiveController::reportProgress(const lza::Progress& progress)
{
    const auto now = std::chrono::steady_clock::now();
    const bool done = progress.input_total != 0 &&
                      progress.input_done >= progress.input_total;
    if (!done && now - lastProgress_ < std::chrono::milliseconds(70)) {
        return;
    }
    lastProgress_ = now;

    const double value = progress.input_total == 0
                             ? 0.0
                             : 100.0 * static_cast<double>(progress.input_done) /
                                   static_cast<double>(progress.input_total);
    const QString current = from_utf8(progress.current_name);
    const QString status = event_status(progress.phase);
    QMetaObject::invokeMethod(
        this,
        [this, status, value, current, elapsed = progress.elapsed_seconds] {
            publishProgress(status, value, current, elapsed);
        },
        Qt::QueuedConnection);
}

void ArchiveController::applyCompressStats(const lza::ArchiveStats& stats,
                                           const QString& level,
                                           const QString& codec)
{
    QVariantMap map;
    map.insert(QStringLiteral("inputBytes"), QVariant::fromValue<qulonglong>(stats.original_bytes));
    map.insert(QStringLiteral("outputBytes"),
               QVariant::fromValue<qulonglong>(stats.archive_bytes));
    map.insert(QStringLiteral("payloadBytes"),
               QVariant::fromValue<qulonglong>(stats.payload_bytes));
    map.insert(QStringLiteral("metadataBytes"),
               QVariant::fromValue<qulonglong>(stats.metadata_bytes));
    map.insert(QStringLiteral("ratio"), stats.ratio());
    map.insert(QStringLiteral("files"), QVariant::fromValue<qulonglong>(stats.files));
    map.insert(QStringLiteral("dirs"), QVariant::fromValue<qulonglong>(stats.dirs));
    map.insert(QStringLiteral("blocks"), QVariant::fromValue<qulonglong>(stats.blocks));
    map.insert(QStringLiteral("lzBlocks"), QVariant::fromValue<qulonglong>(stats.lz_blocks));
    map.insert(QStringLiteral("entropyBlocks"),
               QVariant::fromValue<qulonglong>(stats.entropy_blocks));
    map.insert(QStringLiteral("storeBlocks"),
               QVariant::fromValue<qulonglong>(stats.store_blocks));
    map.insert(QStringLiteral("solidGroups"),
               QVariant::fromValue<qulonglong>(stats.solid_groups));
    map.insert(QStringLiteral("solidFiles"),
               QVariant::fromValue<qulonglong>(stats.solid_files));
    map.insert(QStringLiteral("duplicateFiles"),
               QVariant::fromValue<qulonglong>(stats.duplicate_files));
    map.insert(QStringLiteral("duplicateBytes"),
               QVariant::fromValue<qulonglong>(stats.duplicate_bytes));
    map.insert(QStringLiteral("matches"), QVariant::fromValue<qulonglong>(stats.match_count));
    map.insert(QStringLiteral("repMatches"),
               QVariant::fromValue<qulonglong>(stats.rep_match_count));
    map.insert(QStringLiteral("matchedBytes"),
               QVariant::fromValue<qulonglong>(stats.match_bytes));
    map.insert(QStringLiteral("matchPercent"), stats.match_percent());
    map.insert(QStringLiteral("huffmanStreams"),
               QVariant::fromValue<qulonglong>(stats.huffman_streams));
    map.insert(QStringLiteral("ransStreams"), QVariant::fromValue<qulonglong>(stats.rans_streams));
    map.insert(QStringLiteral("storedStreams"),
               QVariant::fromValue<qulonglong>(stats.stored_streams));
    map.insert(QStringLiteral("huffmanBytes"),
               QVariant::fromValue<qulonglong>(stats.huffman_bytes));
    map.insert(QStringLiteral("ransBytes"), QVariant::fromValue<qulonglong>(stats.rans_bytes));
    map.insert(QStringLiteral("storedBytes"),
               QVariant::fromValue<qulonglong>(stats.stored_bytes));
    map.insert(QStringLiteral("seconds"), stats.seconds);
    map.insert(QStringLiteral("speed"),
               stats.seconds > 0.0
                   ? static_cast<double>(stats.original_bytes) / stats.seconds
                   : 0.0);
    map.insert(QStringLiteral("level"), level);
    map.insert(QStringLiteral("codec"), codec);
    map.insert(QStringLiteral("redundancy"),
               redundancy_text(stats.redundancy));
    map.insert(QStringLiteral("redundancyBytes"),
               QVariant::fromValue<qulonglong>(stats.redundancy_bytes));
    map.insert(QStringLiteral("protectSeconds"), stats.protect_seconds);
    map.insert(QStringLiteral("avx2"), stats.avx2);
    map.insert(QStringLiteral("threads"), stats.threads);
    compressStats_ = map;
    emit compressStatsChanged();

    QVariantList list;
    constexpr std::size_t kMaxRows = 5000;
    const std::size_t count = std::min(stats.file_stats.size(), kMaxRows);
    list.reserve(static_cast<int>(count));
    for (std::size_t i = 0; i < count; ++i) {
        const auto& file = stats.file_stats[i];
        QVariantMap row;
        row.insert(QStringLiteral("name"), from_utf8(file.name));
        row.insert(QStringLiteral("size"), QVariant::fromValue<qulonglong>(file.original_bytes));
        row.insert(QStringLiteral("packed"), QVariant::fromValue<qulonglong>(file.stored_bytes));
        row.insert(QStringLiteral("blocks"), file.blocks);
        row.insert(QStringLiteral("isDir"), file.is_dir);
        list.push_back(row);
    }
    compressedFiles_ = list;
    emit compressedFilesChanged();
}

void ArchiveController::applyExtractStats(const lza::ArchiveStats& stats)
{
    QVariantMap map;
    map.insert(QStringLiteral("inputBytes"), QVariant::fromValue<qulonglong>(stats.original_bytes));
    map.insert(QStringLiteral("outputBytes"),
               QVariant::fromValue<qulonglong>(stats.archive_bytes));
    map.insert(QStringLiteral("ratio"),
               stats.archive_bytes == 0
                   ? 0.0
                   : static_cast<double>(stats.original_bytes) /
                         static_cast<double>(stats.archive_bytes));
    map.insert(QStringLiteral("files"), QVariant::fromValue<qulonglong>(stats.files));
    map.insert(QStringLiteral("dirs"), QVariant::fromValue<qulonglong>(stats.dirs));
    map.insert(QStringLiteral("blocks"), QVariant::fromValue<qulonglong>(stats.blocks));
    map.insert(QStringLiteral("seconds"), stats.seconds);
    map.insert(QStringLiteral("speed"),
               stats.seconds > 0.0
                   ? static_cast<double>(stats.original_bytes) / stats.seconds
                   : 0.0);
    map.insert(QStringLiteral("avx2"), stats.avx2);
    map.insert(QStringLiteral("recovered"), stats.recovered);
    map.insert(QStringLiteral("redundancy"), redundancy_text(stats.redundancy));
    map.insert(QStringLiteral("recoveryFrames"),
               QVariant::fromValue<qulonglong>(stats.recovery_frames));
    map.insert(QStringLiteral("repairedFrames"),
               QVariant::fromValue<qulonglong>(stats.repaired_frames));
    map.insert(QStringLiteral("repairedBytes"),
               QVariant::fromValue<qulonglong>(stats.repaired_bytes));
    map.insert(QStringLiteral("unreadableBytes"),
               QVariant::fromValue<qulonglong>(stats.unreadable_bytes));
    map.insert(QStringLiteral("recoverSeconds"), stats.recover_seconds);
    map.insert(QStringLiteral("headerFromTrailer"), stats.header_from_trailer);
    extractStats_ = map;
    emit extractStatsChanged();
}

void ArchiveController::applyVerifyStats(const lza::VerifyReport& report)
{
    QVariantMap map;
    map.insert(QStringLiteral("ok"), report.ok);
    map.insert(QStringLiteral("deep"), report.deep);
    map.insert(QStringLiteral("footerOk"), report.footer_ok);
    map.insert(QStringLiteral("level"),
               QString::fromLatin1(lza::level_name(report.level)));
    map.insert(QStringLiteral("blockSize"),
               QVariant::fromValue<qulonglong>(report.block_size));
    map.insert(QStringLiteral("archiveBytes"),
               QVariant::fromValue<qulonglong>(report.archive_bytes));
    map.insert(QStringLiteral("files"), QVariant::fromValue<qulonglong>(report.files));
    map.insert(QStringLiteral("dirs"), QVariant::fromValue<qulonglong>(report.dirs));
    map.insert(QStringLiteral("blocks"), QVariant::fromValue<qulonglong>(report.blocks));
    map.insert(QStringLiteral("originalBytes"),
               QVariant::fromValue<qulonglong>(report.original_bytes));
    map.insert(QStringLiteral("verifiedBytes"),
               QVariant::fromValue<qulonglong>(report.verified_bytes));
    map.insert(QStringLiteral("payloadBytes"),
               QVariant::fromValue<qulonglong>(report.payload_bytes));
    map.insert(QStringLiteral("badBlocks"),
               QVariant::fromValue<qulonglong>(report.bad_blocks));
    map.insert(QStringLiteral("badFiles"),
               QVariant::fromValue<qulonglong>(report.bad_files));
    map.insert(QStringLiteral("problemsTotal"),
               QVariant::fromValue<qulonglong>(report.problems_total));
    map.insert(QStringLiteral("seconds"), report.seconds);
    map.insert(QStringLiteral("threads"), report.threads);
    map.insert(QStringLiteral("avx2"), report.avx2);
    map.insert(QStringLiteral("redundancy"),
               redundancy_text(report.redundancy));
    map.insert(QStringLiteral("redundancyContainer"), report.redundancy_container);
    map.insert(QStringLiteral("recoveryFrames"),
               QVariant::fromValue<qulonglong>(report.recovery_frames));
    map.insert(QStringLiteral("repairedFrames"),
               QVariant::fromValue<qulonglong>(report.repaired_frames));
    map.insert(QStringLiteral("repairedBytes"),
               QVariant::fromValue<qulonglong>(report.repaired_bytes));
    map.insert(QStringLiteral("unreadableBytes"),
               QVariant::fromValue<qulonglong>(report.unreadable_bytes));
    map.insert(QStringLiteral("headerFromTrailer"), report.header_from_trailer);

    QVariantList problems;
    problems.reserve(static_cast<int>(report.problems.size()));
    for (const lza::VerifyProblem& problem : report.problems) {
        QVariantMap row;
        row.insert(QStringLiteral("member"), from_utf8(problem.member));
        row.insert(QStringLiteral("block"),
                   QVariant::fromValue<qulonglong>(problem.block));
        row.insert(QStringLiteral("offset"),
                   QVariant::fromValue<qulonglong>(problem.offset));
        row.insert(QStringLiteral("message"), from_utf8(problem.message));
        problems.push_back(row);
    }
    map.insert(QStringLiteral("problems"), problems);
    verifyStats_ = map;
    emit verifyStatsChanged();
}

void ArchiveController::applyTestStats(const lza::TestReport& report)
{
    // Тест включает отчёт проверки, поэтому у обеих карточек одна форма.
    applyVerifyStats(report.verify);

    QVariantMap map = verifyStats_;
    map.insert(QStringLiteral("ok"), report.ok);
    map.insert(QStringLiteral("extracted"), report.extracted);
    map.insert(QStringLiteral("extractedFiles"),
               QVariant::fromValue<qulonglong>(report.extracted_files));
    map.insert(QStringLiteral("extractedDirs"),
               QVariant::fromValue<qulonglong>(report.extracted_dirs));
    map.insert(QStringLiteral("extractedBytes"),
               QVariant::fromValue<qulonglong>(report.extracted_bytes));
    map.insert(QStringLiteral("extractSeconds"), report.extract_seconds);
    map.insert(QStringLiteral("seconds"), report.seconds);
    testStats_ = map;
    emit testStatsChanged();
}

void ArchiveController::applyRepairStats(const lza::RepairReport& report)
{
    QVariantMap map;
    map.insert(QStringLiteral("level"), redundancy_text(report.level));
    map.insert(QStringLiteral("frames"),
               QVariant::fromValue<qulonglong>(report.frames));
    map.insert(QStringLiteral("repairedFrames"),
               QVariant::fromValue<qulonglong>(report.repaired_frames));
    map.insert(QStringLiteral("repairedBytes"),
               QVariant::fromValue<qulonglong>(report.repaired_bytes));
    map.insert(QStringLiteral("unreadableBytes"),
               QVariant::fromValue<qulonglong>(report.unreadable_bytes));
    map.insert(QStringLiteral("headerFromTrailer"), report.header_from_trailer);
    map.insert(QStringLiteral("rewritten"), report.rewritten);
    map.insert(QStringLiteral("seconds"), report.seconds);
    repairStats_ = map;
    emit repairStatsChanged();
}

void ArchiveController::applyEntries(const std::vector<lza::ArchiveEntryInfo>& entries,
                                     qint64 archiveBytes)
{
    QVariantList list;
    list.reserve(static_cast<int>(entries.size()));
    std::uint64_t files = 0;
    std::uint64_t dirs = 0;
    std::uint64_t total = 0;
    for (const auto& entry : entries) {
        QVariantMap row;
        row.insert(QStringLiteral("name"), from_utf8(entry.name));
        row.insert(QStringLiteral("size"), QVariant::fromValue<qulonglong>(entry.size));
        row.insert(QStringLiteral("packed"), QVariant::fromValue<qulonglong>(0));
        row.insert(QStringLiteral("blocks"), entry.blocks);
        row.insert(QStringLiteral("isDir"), entry.is_dir);
        list.push_back(row);
        if (entry.is_dir) {
            ++dirs;
        } else {
            ++files;
            total += entry.size;
        }
    }
    archiveEntries_ = list;
    emit archiveEntriesChanged();

    QVariantMap map;
    map.insert(QStringLiteral("inputBytes"), QVariant::fromValue<qulonglong>(total));
    map.insert(QStringLiteral("outputBytes"), QVariant::fromValue<qulonglong>(archiveBytes));
    map.insert(QStringLiteral("ratio"),
               archiveBytes == 0
                   ? 0.0
                   : static_cast<double>(total) / static_cast<double>(archiveBytes));
    map.insert(QStringLiteral("files"), QVariant::fromValue<qulonglong>(files));
    map.insert(QStringLiteral("dirs"), QVariant::fromValue<qulonglong>(dirs));
    map.insert(QStringLiteral("blocks"), QVariant::fromValue<qulonglong>(0));
    map.insert(QStringLiteral("seconds"), 0.0);
    map.insert(QStringLiteral("speed"), 0.0);
    map.insert(QStringLiteral("avx2"), lza::simd::has_avx2());
    extractStats_ = map;
    emit extractStatsChanged();
}

void ArchiveController::compress(const QStringList& inputs, const QString& output,
                                 int level, int policy, int threads, int redundancy)
{
    if (inputs.isEmpty() || output.trimmed().isEmpty()) {
        setError(QStringLiteral("Добавьте файлы и укажите путь к архиву"));
        return;
    }
    if (level < 0 || level > 3 || policy < 0 || policy > 3 || redundancy < 0 ||
        redundancy > 4) {
        setError(QStringLiteral("Некорректные параметры компрессии"));
        return;
    }

    const lza::Level lzLevel = static_cast<lza::Level>(level);
    const lza::CodecPolicy lzPolicy = static_cast<lza::CodecPolicy>(policy);
    const lza::Redundancy lzRedundancy = static_cast<lza::Redundancy>(redundancy);
    if (lzRedundancy != lza::Redundancy::Off && !lza::simd::has_avx2()) {
        setError(QStringLiteral("Избыточность требует поддержки AVX2 процессором"));
        return;
    }
    const QString levelText = level_text(lzLevel);
    const QString policyText = policy_text(lzPolicy);
    const QString outputPath = output;
    QStringList inputPaths = inputs;

    compressStats_.clear();
    emit compressStatsChanged();

    startJob(
        [this, inputPaths, outputPath, lzLevel, lzPolicy, lzRedundancy, threads, levelText,
         policyText] {
            std::vector<std::filesystem::path> paths;
            paths.reserve(static_cast<std::size_t>(inputPaths.size()));
            for (const auto& input : inputPaths) {
                paths.push_back(lza::path_from_utf8(input.toUtf8().toStdString()));
            }

            lza::CompressOptions options;
            options.level = lzLevel;
            options.policy = lzPolicy;
            options.threads = threads;
            options.block_size = lza::default_block_size(lzLevel);
            options.redundancy = lzRedundancy;
            options.cancel = &cancel_;
            options.progress = [this](const lza::Progress& progress) {
                reportProgress(progress);
            };

            lza::ArchiveStats stats;
            std::string error;
            const bool ok = lza::compress_paths(
                paths, lza::path_from_utf8(outputPath.toUtf8().toStdString()), options,
                stats, error);
            if (!ok) {
                failJob(from_utf8(error));
                return;
            }

            QMetaObject::invokeMethod(
                this,
                [this, stats = std::move(stats), levelText, policyText]() mutable {
                    applyCompressStats(stats, levelText, policyText);
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(),
                                    stats.seconds);
                    completeJob(true, QStringLiteral("Архив создан"));
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Сжатие…"));
}

void ArchiveController::extract(const QString& archive, const QString& destination,
                                bool overwrite)
{
    if (archive.trimmed().isEmpty() || destination.trimmed().isEmpty()) {
        setError(QStringLiteral("Укажите архив и папку назначения"));
        return;
    }
    const QString archivePath = archive;
    const QString destinationPath = destination;

    startJob(
        [this, archivePath, destinationPath, overwrite] {
            lza::ExtractOptions options;
            options.overwrite = overwrite;
            options.restore_times = true;
            options.cancel = &cancel_;
            options.progress = [this](const lza::Progress& progress) {
                reportProgress(progress);
            };

            lza::ArchiveStats stats;
            std::string error;
            const bool ok = lza::extract_archive(
                lza::path_from_utf8(archivePath.toUtf8().toStdString()),
                lza::path_from_utf8(destinationPath.toUtf8().toStdString()), options, stats,
                error);
            if (!ok) {
                failJob(from_utf8(error));
                return;
            }

            QMetaObject::invokeMethod(
                this,
                [this, stats = std::move(stats)]() mutable {
                    applyExtractStats(stats);
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(),
                                    stats.seconds);
                    completeJob(true, QStringLiteral("Архив извлечён"));
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Извлечение…"));
}

void ArchiveController::listArchive(const QString& archive)
{
    if (archive.trimmed().isEmpty()) {
        setError(QStringLiteral("Укажите архив"));
        return;
    }
    const QString archivePath = archive;

    startJob(
        [this, archivePath] {
            const auto path = lza::path_from_utf8(archivePath.toUtf8().toStdString());
            std::vector<lza::ArchiveEntryInfo> entries;
            std::string error;
            if (!lza::list_archive(path, entries, error)) {
                failJob(from_utf8(error));
                return;
            }
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            const qint64 archiveBytes =
                ec ? 0 : static_cast<qint64>(size);
            QMetaObject::invokeMethod(
                this,
                [this, entries = std::move(entries), archiveBytes]() mutable {
                    applyEntries(entries, archiveBytes);
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(), 0.0);
                    completeJob(true, QStringLiteral("Содержимое прочитано"));
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Чтение архива…"));
}

void ArchiveController::verify(const QString& archive, bool deep)
{
    if (archive.trimmed().isEmpty()) {
        setError(QStringLiteral("Укажите архив"));
        return;
    }
    const QString archivePath = archive;

    startJob(
        [this, archivePath, deep] {
            lza::VerifyOptions options;
            options.deep = deep;
            options.cancel = &cancel_;
            options.progress = [this](const lza::Progress& progress) {
                reportProgress(progress);
            };

            lza::VerifyReport report;
            std::string error;
            const bool ok = lza::verify_archive(
                lza::path_from_utf8(archivePath.toUtf8().toStdString()), options,
                report, error);

            // Неудачная проверка без записанных проблем означает, что архив
            // вообще не удалось разобрать (плохой заголовок, ошибка
            // ввода-вывода, отмена).
            const bool fatal =
                !ok && report.problems_total == 0 && report.problems.empty();
            if (fatal) {
                failJob(from_utf8(error));
                return;
            }

            const QString message =
                ok ? QStringLiteral("Архив цел")
                   : QStringLiteral("Обнаружены повреждения: %1")
                         .arg(static_cast<qulonglong>(report.problems_total));
            QMetaObject::invokeMethod(
                this,
                [this, report = std::move(report), ok, message]() mutable {
                    applyVerifyStats(report);
                    if (!ok) {
                        lastError_ = message;
                        status_ = message;
                        emit lastErrorChanged();
                        emit statusChanged();
                        completeJob(false, message);
                        return;
                    }
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(),
                                    report.seconds);
                    completeJob(true, message);
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Проверка архива…"));
}

void ArchiveController::testArchive(const QString& archive)
{
    if (archive.trimmed().isEmpty()) {
        setError(QStringLiteral("Укажите архив"));
        return;
    }
    const QString archivePath = archive;

    startJob(
        [this, archivePath] {
            lza::TestOptions options;
            options.cancel = &cancel_;
            options.progress = [this](const lza::Progress& progress) {
                reportProgress(progress);
            };

            lza::TestReport report;
            std::string error;
            const bool ok = lza::test_archive(
                lza::path_from_utf8(archivePath.toUtf8().toStdString()), options,
                report, error);

            // Отменённый прогон оставляет оба этапа незавершёнными, и это
            // выглядело бы как повреждение: сообщаем просто об остановке.
            if (!ok && cancel_.load(std::memory_order_relaxed)) {
                failJob(QStringLiteral("cancelled"));
                return;
            }

            // Фатальная ошибка — это не разобранный архив без структурных
            // проблем: заголовок не прочитан или проверка прервана.  Ненулевой
            // archive_bytes тут ни при чём: он выставляется ещё до чтения
            // заголовка.  Ошибка пробной распаковки после успешной проверки
            // сюда не относится — для неё ниже есть отдельное сообщение.
            const bool fatal = !ok && !report.verify.ok &&
                               report.verify.problems_total == 0 &&
                               report.verify.problems.empty();
            if (fatal) {
                failJob(from_utf8(error));
                return;
            }

            QString message;
            if (ok) {
                message = QStringLiteral("Архив исправен, распаковка успешна");
            } else if (!report.verify.ok) {
                message = QStringLiteral("Обнаружены повреждения: %1")
                              .arg(static_cast<qulonglong>(
                                  report.verify.problems_total));
            } else {
                message = QStringLiteral("Проверка пройдена, но пробная "
                                         "распаковка не удалась");
            }

            QMetaObject::invokeMethod(
                this,
                [this, report = std::move(report), error, ok, message]() mutable {
                    applyTestStats(report);
                    if (!ok) {
                        const QString detail = from_utf8(error);
                        lastError_ = detail.isEmpty() ? message : detail;
                        status_ = message;
                        emit lastErrorChanged();
                        emit statusChanged();
                        completeJob(false, message);
                        return;
                    }
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(),
                                    report.seconds);
                    completeJob(true, message);
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Тестирование архива…"));
}

void ArchiveController::repair(const QString& archive)
{
    if (archive.trimmed().isEmpty()) {
        setError(QStringLiteral("Укажите архив"));
        return;
    }
    const QString archivePath = archive;

    repairStats_.clear();
    emit repairStatsChanged();

    startJob(
        [this, archivePath] {
            lza::RepairOptions options;
            options.cancel = &cancel_;
            options.progress = [this](const lza::Progress& progress) {
                reportProgress(progress);
            };

            lza::RepairReport report;
            std::string error;
            const bool ok = lza::repair_archive(
                lza::path_from_utf8(archivePath.toUtf8().toStdString()), options,
                report, error);
            if (!ok) {
                failJob(from_utf8(error));
                return;
            }

            const QString message =
                !report.rewritten
                    ? QStringLiteral("Повреждений нет, архив не изменён")
                    : report.repaired_frames == 0
                          ? QStringLiteral("Контейнер архива пересобран")
                          : QStringLiteral("Восстановлено кадров: %1")
                                .arg(static_cast<qulonglong>(
                                    report.repaired_frames));
            QMetaObject::invokeMethod(
                this,
                [this, report = std::move(report), message]() mutable {
                    applyRepairStats(report);
                    publishProgress(QStringLiteral("Готово"), 100.0, QString(),
                                    report.seconds);
                    completeJob(true, message);
                },
                Qt::QueuedConnection);
        },
        QStringLiteral("Восстановление архива…"));
}

void ArchiveController::cancel()
{
    if (!busy()) {
        return;
    }
    cancel_.store(true, std::memory_order_relaxed);
    status_ = QStringLiteral("Отмена…");
    emit busyChanged();
    emit statusChanged();
}

QString ArchiveController::suggestArchivePath(const QStringList& inputs) const
{
    if (inputs.isEmpty()) {
        return QDir::homePath() + QStringLiteral("/archive.lza");
    }
    const QFileInfo first(inputs.front());
    QString base;
    if (inputs.size() > 1) {
        base = QStringLiteral("archive");
    } else if (first.isDir()) {
        base = first.fileName();
    } else {
        base = first.completeBaseName();
    }
    if (base.isEmpty()) {
        base = QStringLiteral("archive");
    }
    return first.absolutePath() + QLatin1Char('/') + base + QStringLiteral(".lza");
}

QString ArchiveController::suggestDestination(const QString& archive) const
{
    if (archive.trimmed().isEmpty()) {
        return QDir::homePath();
    }
    const QFileInfo info(archive);
    const QString base = info.completeBaseName();
    return info.absolutePath() + QLatin1Char('/') +
           (base.isEmpty() ? QStringLiteral("extracted") : base);
}

QString ArchiveController::formatBytes(qint64 bytes) const
{
    static const char* units[] = {"Б", "КиБ", "МиБ", "ГиБ", "ТиБ"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (std::abs(value) >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    if (unit == 0) {
        return QStringLiteral("%1 %2").arg(static_cast<qint64>(value)).arg(units[unit]);
    }
    return QStringLiteral("%1 %2").arg(value, 0, 'f', value >= 100.0 ? 0 : 2).arg(units[unit]);
}

QString ArchiveController::fileName(const QString& path) const
{
    return QFileInfo(path).fileName();
}

QString ArchiveController::parentDirectory(const QString& path) const
{
    return QFileInfo(path).absolutePath();
}

QUrl ArchiveController::localFileUrl(const QString& path, bool directory) const
{
    QString normalized = QDir::fromNativeSeparators(path.trimmed());
    if (directory && !normalized.isEmpty() &&
        !normalized.endsWith(QLatin1Char('/'))) {
        normalized += QLatin1Char('/');
    }
    return QUrl::fromLocalFile(normalized);
}

QString ArchiveController::urlToLocalPath(const QUrl& url) const
{
    if (!url.isLocalFile()) {
        return url.toString();
    }
    // toLocalFile() уже раскодировал %20 и %23 и сохранил ведущий слэш
    // Unix-пути; остаётся привести разделители к тем, с которыми работают
    // остальные методы контроллера (QFileInfo и std::filesystem).
    return QDir::toNativeSeparators(url.toLocalFile());
}

bool ArchiveController::isDirectory(const QString& path) const
{
    return QFileInfo(path).isDir();
}

qint64 ArchiveController::fileSize(const QString& path) const
{
    return QFileInfo(path).size();
}
