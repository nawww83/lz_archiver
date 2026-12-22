#pragma once

// Контроллер для QML.  Вся компрессия и извлечение идут в рабочем потоке;
// состояние публикуется в поток GUI через отложенные вызовы.

#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>

#include "archive.h"

class ArchiveController : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString buildType READ buildType CONSTANT)
    Q_PROPERTY(bool cancelRequested READ cancelRequested NOTIFY busyChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString currentName READ currentName NOTIFY progressChanged)
    Q_PROPERTY(double elapsed READ elapsed NOTIFY progressChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)

    Q_PROPERTY(QVariantList compressedFiles READ compressedFiles NOTIFY compressedFilesChanged)
    Q_PROPERTY(QVariantMap compressStats READ compressStats NOTIFY compressStatsChanged)
    Q_PROPERTY(QVariantList archiveEntries READ archiveEntries NOTIFY archiveEntriesChanged)
    Q_PROPERTY(QVariantMap extractStats READ extractStats NOTIFY extractStatsChanged)
    Q_PROPERTY(QVariantMap verifyStats READ verifyStats NOTIFY verifyStatsChanged)
    Q_PROPERTY(QVariantMap testStats READ testStats NOTIFY testStatsChanged)
    Q_PROPERTY(QVariantMap repairStats READ repairStats NOTIFY repairStatsChanged)

    Q_PROPERTY(QString backend READ backend CONSTANT)
    Q_PROPERTY(bool avx2 READ avx2 CONSTANT)
    Q_PROPERTY(int idealThreads READ idealThreads CONSTANT)

public:
    explicit ArchiveController(QObject* parent = nullptr);
    ~ArchiveController() override;

    [[nodiscard]] bool busy() const noexcept { return busy_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool cancelRequested() const noexcept
    {
        return cancel_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] double progress() const noexcept { return progress_; }
    [[nodiscard]] QString status() const { return status_; }
    [[nodiscard]] QString currentName() const { return currentName_; }
    [[nodiscard]] double elapsed() const noexcept { return elapsed_; }
    [[nodiscard]] QString lastError() const { return lastError_; }

    [[nodiscard]] QVariantList compressedFiles() const { return compressedFiles_; }
    [[nodiscard]] QVariantMap compressStats() const { return compressStats_; }
    [[nodiscard]] QVariantList archiveEntries() const { return archiveEntries_; }
    [[nodiscard]] QVariantMap extractStats() const { return extractStats_; }
    [[nodiscard]] QVariantMap verifyStats() const { return verifyStats_; }
    [[nodiscard]] QVariantMap testStats() const { return testStats_; }
    [[nodiscard]] QVariantMap repairStats() const { return repairStats_; }

    [[nodiscard]] QString backend() const;
    [[nodiscard]] bool avx2() const;
    [[nodiscard]] QString buildType() const;
    [[nodiscard]] int idealThreads() const;

    // level: 0 store, 1 fast, 2 balanced, 3 maximum — уровень сжатия
    // policy: 0 auto, 1 huffman, 2 rans, 3 store — энтропийный кодек
    // redundancy: 0 off, 1 low, 2 medium, 3 high, 4 maximum  -- уровень избыточности
    Q_INVOKABLE void compress(const QStringList& inputs,
                              const QString& output,
                              int level,
                              int policy,
                              int threads,
                              int redundancy);
    Q_INVOKABLE void extract(const QString& archive,
                             const QString& destination,
                             bool overwrite);
    Q_INVOKABLE void listArchive(const QString& archive);
    // deep == false — только проверка заголовка, трейлера и размеров.
    Q_INVOKABLE void verify(const QString& archive, bool deep);
    // Глубокая проверка плюс пробное извлечение во временный каталог.
    Q_INVOKABLE void testArchive(const QString& archive);
    // Раскодирует контейнер Рида–Соломона и перезаписывает его, если какой-то
    // кадр пришлось исправлять, восстанавливая потраченную на это чётность.
    Q_INVOKABLE void repair(const QString& archive);
    Q_INVOKABLE void cancel();

    Q_INVOKABLE QString suggestArchivePath(const QStringList& inputs) const;
    Q_INVOKABLE QString suggestDestination(const QString& archive) const;
    Q_INVOKABLE QString formatBytes(qint64 bytes) const;
    Q_INVOKABLE QString fileName(const QString& path) const;
    Q_INVOKABLE QString parentDirectory(const QString& path) const;
    // Локальный путь в виде file:// URL для Qt Quick-диалогов.  Для каталога
    // добавляется завершающий слэш, чтобы диалог открылся внутри него.
    Q_INVOKABLE QUrl localFileUrl(const QString& path, bool directory = false) const;
    // Обратное преобразование: URL из drag&drop или диалога → локальный путь.
    // QUrl::toLocalFile() сам декодирует %20/%23 и собирает UNC-путь, поэтому
    // ручной разбор строки в QML не нужен.  Для нелокальной схемы (http:, ...)
    // возвращается исходный URL строкой.
    Q_INVOKABLE QString urlToLocalPath(const QUrl& url) const;
    Q_INVOKABLE bool isDirectory(const QString& path) const;
    Q_INVOKABLE qint64 fileSize(const QString& path) const;

signals:
    void busyChanged();
    void progressChanged();
    void statusChanged();
    void lastErrorChanged();
    void compressedFilesChanged();
    void compressStatsChanged();
    void archiveEntriesChanged();
    void extractStatsChanged();
    void verifyStatsChanged();
    void testStatsChanged();
    void repairStatsChanged();
    void finished(bool success, const QString& message);

private:
    using Job = std::function<void()>;

    void startJob(Job job, const QString& status);
    void publishProgress(const QString& status, double progress, const QString& current,
                         double elapsed);
    void setError(const QString& error);
    // Помощник рабочего потока: пересылает неудачную задачу в поток GUI.
    // Отменённая задача показывается как «остановлена», а не как ошибка.
    void failJob(const QString& error);
    // Помечает задачу завершённой *до* испускания `finished`, чтобы обработчики
    // могли сразу запустить следующую (например, список после сжатия).
    void completeJob(bool success, const QString& message);

    void reportProgress(const lza::Progress& progress);
    void applyCompressStats(const lza::ArchiveStats& stats,
                            const QString& level,
                            const QString& codec);
    void applyExtractStats(const lza::ArchiveStats& stats);
    void applyVerifyStats(const lza::VerifyReport& report);
    void applyTestStats(const lza::TestReport& report);
    void applyRepairStats(const lza::RepairReport& report);
    void applyEntries(const std::vector<lza::ArchiveEntryInfo>& entries,
                      qint64 archiveBytes);

    std::thread worker_;
    std::atomic_bool busy_{false};
    std::atomic_bool cancel_{false};

    double progress_ = 0.0;
    QString status_;
    QString currentName_;
    QString lastError_;
    double elapsed_ = 0.0;

    QVariantList compressedFiles_;
    QVariantMap compressStats_;
    QVariantList archiveEntries_;
    QVariantMap extractStats_;
    QVariantMap verifyStats_;
    QVariantMap testStats_;
    QVariantMap repairStats_;

    std::chrono::steady_clock::time_point lastProgress_;
};
