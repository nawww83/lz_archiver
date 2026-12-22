#include "archivecontroller.h"

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QTimer>

#include <cstdio>
#include <random>

namespace {

bool write_file(const QString& path, const QByteArray& data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write(data) == data.size();
}

bool same_file(const QString& a, const QString& b)
{
    QFile first(a);
    QFile second(b);
    if (!first.open(QIODevice::ReadOnly) || !second.open(QIODevice::ReadOnly)) {
        return false;
    }
    if (first.size() != second.size()) {
        return false;
    }
    constexpr qint64 kChunk = 1 << 20;
    while (!first.atEnd()) {
        const QByteArray left = first.read(kChunk);
        const QByteArray right = second.read(kChunk);
        if (left != right) {
            return false;
        }
    }
    return true;
}

// Проверяет преобразование QUrl из drag&drop и диалогов в локальный путь:
// ведущий слэш Unix-пути не должен теряться, а %20/%23 из URL — раскодироваться.
int check_url_paths(const ArchiveController& controller)
{
    int failures = 0;
    const auto expect = [&](const QUrl& url,
                            const QString& expected,
                            const char* what) {
        const QString actual = controller.urlToLocalPath(url);
        if (actual != expected) {
            std::fprintf(stderr, "self-test: %s: got '%s', expected '%s'\n", what,
                         actual.toUtf8().constData(),
                         expected.toUtf8().constData());
            ++failures;
            return;
        }
        std::printf("path: %s -> %s\n", what, actual.toUtf8().constData());
    };

    // Круговое преобразование: пробел и решётка кодируются в URL как %20/%23,
    // но в пути обязаны остаться собой.
    const QString tricky = QDir::toNativeSeparators(
        QDir::tempPath() + QStringLiteral("/lza a #1.lza"));
    expect(QUrl::fromLocalFile(tricky), tricky, "roundtrip with space and hash");

#if defined(Q_OS_WIN)
    // file:///C:/dir/file%20%231.lza → C:/dir/file #1.lza (нативные разделители).
    expect(QUrl(QStringLiteral("file:///C:/dir/file%20%231.lza")),
           QDir::toNativeSeparators(QStringLiteral("C:/dir/file #1.lza")),
           "windows drive path");
#endif
    // Ведущий слэш Unix-пути нельзя терять: ручной substring(8) делал из
    // file:///home/user/archive.lza относительный home/user/archive.lza.
    // Сравнение с toNativeSeparators() верно и на Unix, и на Windows.
    expect(QUrl(QStringLiteral("file:///home/user/archive.lza")),
           QDir::toNativeSeparators(QStringLiteral("/home/user/archive.lza")),
           "unix absolute path");

    // Нелокальная схема возвращается строкой URL, а не путём.
    const QUrl remote(QStringLiteral("https://example.com/a.lza"));
    if (controller.urlToLocalPath(remote) != remote.toString()) {
        std::fprintf(stderr, "self-test: a non-local URL was converted to a path\n");
        ++failures;
    }

    // Обратное преобразование (диалоги и «открыть папку»): «#» и «%» обязаны
    // попасть в URL закодированными, иначе Qt.openUrlExternally уйдёт по
    // обрезанному адресу; у каталога должен остаться завершающий слэш.
    const QString trickyDir = QDir::toNativeSeparators(
        QDir::tempPath() + QStringLiteral("/lza dir #1 100%"));
    const QString dirUrl = controller.localFileUrl(trickyDir, true).toString();
    if (!dirUrl.contains(QStringLiteral("%23")) ||
        !dirUrl.contains(QStringLiteral("%25")) ||
        !dirUrl.endsWith(QLatin1Char('/'))) {
        std::fprintf(stderr, "self-test: local file url: '%s'\n",
                     dirUrl.toUtf8().constData());
        ++failures;
    } else {
        std::printf("path: directory url -> %s\n", dirUrl.toUtf8().constData());
    }
    return failures;
}

// Сквозная проверка контроллера из QML-страниц без GUI: сжать смешанный набор
// входов, прочитать список, проверить архив и снова его извлечь.  Используется
// в `LzArchiver --self-test`, чтобы дымовой тест GUI-сборки шёл на CI.
int run_self_test(QGuiApplication& app, ArchiveController& controller)
{
    std::fprintf(stderr, "self-test: starting\n");
    int failures = check_url_paths(controller);
    // Значок окна берётся из qrc: если путь в CMake изменится, иконка
    // молча исчезнет — пусть самотест это заметит.
    if (QGuiApplication::windowIcon().isNull()) {
        std::fprintf(stderr, "self-test: window icon is missing\n");
        ++failures;
    }
    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::fprintf(stderr, "self-test: cannot create a temporary directory\n");
        return 1;
    }

    const QString source = temp.filePath(QStringLiteral("input"));
    if (!QDir().mkpath(source + QStringLiteral("/nested"))) {
        std::fprintf(stderr, "self-test: cannot create the input tree\n");
        return 1;
    }

    QByteArray text;
    for (int i = 0; i < 4000; ++i) {
        text += "lz archiver self test line ";
        text += QByteArray::number(i);
        text += " — повторяющийся текст для проверки совпадений\n";
    }
    std::mt19937 rng(1234567);
    QByteArray noise(512 * 1024, Qt::Uninitialized);
    for (char& byte : noise) {
        byte = static_cast<char>(rng() & 0xFF);
    }
    const QByteArray small("tiny file\n");

    if (!write_file(source + QStringLiteral("/text.txt"), text) ||
        !write_file(source + QStringLiteral("/noise.bin"), noise) ||
        !write_file(source + QStringLiteral("/nested/малый.txt"), small)) {
        std::fprintf(stderr, "self-test: cannot write the sample files\n");
        return 1;
    }

    const QString archive = temp.filePath(QStringLiteral("sample.lza"));
    const QString target = temp.filePath(QStringLiteral("output"));
    const QStringList inputs{
        source + QStringLiteral("/text.txt"),
        source + QStringLiteral("/noise.bin"),
        source + QStringLiteral("/nested"),
    };

    int stage = 0;
    QObject::connect(&controller, &ArchiveController::finished, &app,
                     [&](bool ok, const QString& message) {
                         if (!ok) {
                             std::fprintf(stderr, "self-test: stage %d failed: %s\n", stage,
                                          message.toUtf8().constData());
                             app.exit(1);
                             return;
                         }
                         switch (stage) {
                         case 0:
                             std::printf("compress: %s, ratio %.3f, %d files\n",
                                         message.toUtf8().constData(),
                                         controller.compressStats()
                                             .value(QStringLiteral("ratio"))
                                             .toDouble(),
                                         controller.compressStats()
                                             .value(QStringLiteral("files"))
                                             .toInt());
                             stage = 1;
                             controller.listArchive(archive);
                             break;
                         case 1: {
                             const int entries = controller.archiveEntries().size();
                             std::printf("list: %d entries\n", entries);
                             if (entries < 3) {
                                 std::fprintf(stderr, "self-test: expected at least 3 entries\n");
                                 app.exit(1);
                                 return;
                             }
                             stage = 2;
                             controller.verify(archive, true);
                             break;
                         }
                         case 2: {
                             const QVariantMap stats = controller.verifyStats();
                             std::printf("verify: %s, %llu blocks, %lld problems\n",
                                         message.toUtf8().constData(),
                                         stats.value(QStringLiteral("blocks"))
                                             .toULongLong(),
                                         stats.value(QStringLiteral("problemsTotal"))
                                             .toLongLong());
                             if (!stats.value(QStringLiteral("ok")).toBool()) {
                                 std::fprintf(stderr, "self-test: archive did not verify\n");
                                 app.exit(1);
                                 return;
                             }
                             stage = 3;
                             controller.extract(archive, target, true);
                             break;
                         }
                         case 3: {
                             struct Pair {
                                 const char* original;
                                 const char* restored;
                             };
                             const Pair pairs[] = {
                                 {"input/text.txt", "output/text.txt"},
                                 {"input/noise.bin", "output/noise.bin"},
                                 {"input/nested/малый.txt", "output/nested/малый.txt"},
                             };
                             for (const auto& pair : pairs) {
                                 const QString left =
                                     temp.filePath(QString::fromUtf8(pair.original));
                                 const QString right =
                                     temp.filePath(QString::fromUtf8(pair.restored));
                                 if (!same_file(left, right)) {
                                     std::fprintf(stderr, "self-test: mismatch for %s\n",
                                                  pair.original);
                                     ++failures;
                                 }
                             }
                             std::printf("extract: %s, %d mismatches\n",
                                         message.toUtf8().constData(), failures);
                             app.exit(failures == 0 ? 0 : 1);
                             return;
                         }
                         default:
                             app.exit(1);
                             return;
                         }
                     });

    // Прогоняет весь стек контроллера; когда процессор способен выполнять ядро
    // Рида–Соломона, архив пишется ещё и с чётностью, поэтому круговой проход
    // через контейнер восстановления тоже проверяется дымовым тестом.
    controller.compress(inputs, archive, 2, 0, 2, controller.avx2() ? 3 : 0);
    return app.exec();
}

} // namespace

int main(int argc, char* argv[])
{
    QGuiApplication app(argc, argv);
    QGuiApplication::setOrganizationName(QStringLiteral("LZ Archiver"));
    QGuiApplication::setApplicationName(QStringLiteral("LZ Archiver"));
    QGuiApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    // Значок окна и панели задач.  На Windows тот же значок встроен в .exe
    // через resources/app.rc, но QIcon нужен и другим платформам, и окнам,
    // которые не берут иконку из ресурсов.
    QGuiApplication::setWindowIcon(QIcon(QStringLiteral(":/resources/icon.png")));

    const bool selfTest = app.arguments().contains(QStringLiteral("--self-test"));

    // `--screenshot <файл>` один раз отрисовывает главное окно и выходит; так
    // проверяют раскладку без ручных действий.
    QString screenshotPath;
    const QStringList arguments = app.arguments();
    const int shotIndex = arguments.indexOf(QStringLiteral("--screenshot"));
    if (shotIndex >= 0 && shotIndex + 1 < arguments.size()) {
        screenshotPath = arguments[shotIndex + 1];
    }

    QQuickStyle::setStyle(QStringLiteral("Material"));

    ArchiveController controller;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("archive"), &controller);

    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreationFailed, &app,
        [] { QCoreApplication::exit(-1); }, Qt::QueuedConnection);
    engine.load(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    if (engine.rootObjects().isEmpty()) {
        return -1;
    }
    if (selfTest) {
        return run_self_test(app, controller);
    }
    if (!screenshotPath.isEmpty()) {
        QTimer::singleShot(900, &app, [&engine, screenshotPath] {
            auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst());
            if (window == nullptr) {
                std::fprintf(stderr, "screenshot: no window\n");
                QCoreApplication::exit(1);
                return;
            }
            const QImage image = window->grabWindow();
            if (image.isNull() || !image.save(screenshotPath)) {
                std::fprintf(stderr, "screenshot: cannot save %s\n",
                             screenshotPath.toUtf8().constData());
                QCoreApplication::exit(1);
                return;
            }
            std::fprintf(stderr, "screenshot: %s (%dx%d)\n",
                         screenshotPath.toUtf8().constData(), image.width(), image.height());
            QCoreApplication::exit(0);
        });
    }
    return app.exec();
}
