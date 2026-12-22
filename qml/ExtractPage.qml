import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Dialogs
import QtQuick.Layouts

Item {
    id: page

    property bool destinationTouched: false

    // Путь из QUrl (drag & drop, диалоги).  QUrl::toLocalFile() внутри
    // контроллера сам декодирует %20/%23 и сохраняет ведущий слэш Unix-пути;
    // обычная строка пути возвращается как есть.
    function pathFromUrl(u) {
        if (typeof u === "string") {
            return u
        }
        return archive.urlToLocalPath(u)
    }

    // Папку результата открываем тем же localFileUrl, что и диалоги: он
    // кодирует «#» и «%» (иначе Qt.openUrlExternally уходил по обрезанному
    // адресу) и сам добавляет завершающий слэш для каталога.
    function openExternal(path) {
        if (!path || path.length === 0) {
            return
        }
        Qt.openUrlExternally(archive.localFileUrl(path, true))
    }

    function pickArchive(path) {
        archiveField.text = path;
        if (!destinationTouched) {
            destinationField.text = archive.suggestDestination(path);
        }
        archive.listArchive(archiveField.text);
    }

    function scrollToResult() {
        page.stickToBottom = true;
        settleTimer.restart();
        page.scrollToBottom();
    }

    function scrollToBottom() {
        scroller.contentY = Math.max(0, scroller.contentHeight - scroller.height);
    }

    property bool stickToBottom: false


    function refreshListing() {
        if (archiveField.text.trim().length > 0) {
            if (!destinationTouched) {
                destinationField.text = archive.suggestDestination(archiveField.text);
            }
            archive.listArchive(archiveField.text);
        }
    }

    Flickable {
        id: scroller
        anchors.fill: parent
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: width
        contentHeight: contentColumn.implicitHeight + 32
        onContentHeightChanged: if (page.stickToBottom) page.scrollToBottom()

        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
        }

        ColumnLayout {
            id: contentColumn
            x: 16
            y: 16
            width: scroller.width - 32
            spacing: 12

            RowLayout {
                Layout.fillWidth: true
                Layout.minimumHeight: 420
                spacing: 12

                Rectangle {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.preferredHeight: 480
                    radius: 14
                    color: "#0f151d"
                    border.width: 1
                    border.color: "#1f2a38"

                    ColumnLayout {
                        anchors.fill: parent
                        anchors.margins: 12
                        spacing: 8

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                text: "Содержимое архива"
                                color: "#dbe4f0"
                                font.pixelSize: 14
                                font.weight: Font.DemiBold
                            }
                            Text {
                                text: archive.extractStats.files !== undefined ? (archive.extractStats.files + " файлов · " + archive.extractStats.dirs + " папок") : ""
                                color: "#64748b"
                                font.pixelSize: 12
                            }
                            Item {
                                Layout.fillWidth: true
                            }
                            Button {
                                text: "Обновить"
                                enabled: !archive.busy && archiveField.text.trim().length > 0
                                onClicked: page.refreshListing()
                                ToolTip.visible: hovered
                                ToolTip.text: "Перечитать список файлов и блоков из архива"
                            }
                        }

                        FileList {
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            entries: archive.archiveEntries
                            emptyText: "Перетащите архив .lza в окно или выберите файл справа"
                        }
                    }
                }

                Rectangle {
                    Layout.preferredWidth: 342
                    Layout.preferredHeight: rightColumn.implicitHeight + 32
                    radius: 14
                    color: "#0f151d"
                    border.width: 1
                    border.color: "#1f2a38"

                    ColumnLayout {
                        id: rightColumn
                        anchors.fill: parent
                        anchors.margins: 16
                        spacing: 5

                        Text {
                            text: "Распаковка"
                            color: "#dbe4f0"
                            font.pixelSize: 14
                            font.weight: Font.DemiBold
                            Layout.bottomMargin: 4
                        }

                        Text {
                            text: "Архив"
                            color: "#7c8ba1"
                            font.pixelSize: 11
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6
                            TextField {
                                id: archiveField
                                Layout.fillWidth: true
                                placeholderText: "C:/path/to/archive.lza"
                                enabled: !archive.busy
                                onTextEdited: page.destinationTouched = false
                            }
                            ToolButton {
                                text: "…"
                                enabled: !archive.busy
                                onClicked: archiveDialog.open()
                                ToolTip.visible: hovered
                                ToolTip.text: "Выбрать архив .lza"
                            }
                        }
                        Item {
                            implicitHeight: 4
                        }

                        Text {
                            text: "Папка назначения"
                            color: "#7c8ba1"
                            font.pixelSize: 11
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6
                            TextField {
                                id: destinationField
                                Layout.fillWidth: true
                                placeholderText: "C:/path/to/output"
                                enabled: !archive.busy
                                onTextEdited: page.destinationTouched = true
                            }
                            ToolButton {
                                text: "…"
                                enabled: !archive.busy
                                onClicked: destinationDialog.open()
                                ToolTip.visible: hovered
                                ToolTip.text: "Выбрать папку назначения"
                            }
                        }
                        Item {
                            implicitHeight: 4
                        }

                        CheckBox {
                            id: overwriteCheck
                            text: "Перезаписывать существующие файлы"
                            checked: true
                            enabled: !archive.busy
                            ToolTip.visible: hovered
                            ToolTip.text: "Если выключено, извлечение остановится, " + "когда файл с таким именем уже существует"
                        }

                        CheckBox {
                            id: deepCheck
                            text: "Глубокая проверка (декодировать блоки)"
                            checked: true
                            enabled: !archive.busy
                            ToolTip.visible: hovered
                            ToolTip.text: "Декодировать каждый блок и сверить XXH64. " + "Без галочки проверяются только заголовки, " + "футер и размеры — это намного быстрее."
                        }

                        Item {
                            implicitHeight: 4
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            visible: archive.busy
                            spacing: 8
                            ProgressBar {
                                Layout.fillWidth: true
                                Layout.preferredHeight: 6
                                from: 0
                                to: 100
                                value: archive.progress
                            }
                            Text {
                                text: Math.round(archive.progress) + "%"
                                color: "#cbd5e1"
                                font.pixelSize: 11
                                font.family: "Consolas"
                            }
                            Text {
                                visible: archive.elapsed > 0
                                text: archive.elapsed.toFixed(1) + " с"
                                color: "#64748b"
                                font.pixelSize: 11
                            }
                        }

                        Text {
                            visible: archive.busy && archive.currentName.length > 0
                            text: archive.currentName
                            color: "#64748b"
                            font.pixelSize: 11
                            elide: Text.ElideMiddle
                            Layout.fillWidth: true
                        }

                        Text {
                            visible: archive.lastError.length > 0 && !archive.busy
                            text: archive.lastError
                            color: "#f87171"
                            font.pixelSize: 11
                            wrapMode: Text.WordWrap
                            Layout.fillWidth: true
                        }

                        Button {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 46
                            visible: !archive.busy
                            highlighted: true
                            enabled: archiveField.text.trim().length > 0
                                     && destinationField.text.trim().length > 0
                            text: "Извлечь архив"
                            font.pixelSize: 14
                            font.weight: Font.DemiBold
                            onClicked: archive.extract(archiveField.text,
                                                       destinationField.text,
                                                       overwriteCheck.checked)
                            ToolTip.visible: hovered
                            ToolTip.text: "Распаковать все файлы архива в папку назначения"
                        }
                        Button {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 46
                            visible: archive.busy
                            enabled: !archive.cancelRequested
                            text: archive.cancelRequested ? "Отмена…" : "Отменить извлечение"
                            font.pixelSize: 14
                            font.weight: Font.DemiBold
                            Material.background: "#3a2a12"
                            Material.foreground: "#fbbf24"
                            onClicked: archive.cancel()
                            ToolTip.visible: hovered
                            ToolTip.text: "Прервать извлечение; уже распакованные файлы остаются"
                        }
                        Button {
                            Layout.fillWidth: true
                            text: "Открыть папку назначения"
                            enabled: !archive.busy && destinationField.text.trim().length > 0
                            onClicked: page.openExternal(destinationField.text)
                            ToolTip.visible: hovered
                            ToolTip.text: "Открыть папку с распакованными файлами в проводнике"
                        }
                        Button {
                            Layout.fillWidth: true
                            text: "Проверить целостность"
                            enabled: !archive.busy && archiveField.text.trim().length > 0
                            onClicked: archive.verify(archiveField.text, deepCheck.checked)
                            ToolTip.visible: hovered
                            ToolTip.text: "Только чтение архива: структура, футер и блоки. " + "Ничего не записывает на диск. Галочка " + "«Глубокая проверка» включает сверку XXH64."
                        }
                        Button {
                            Layout.fillWidth: true
                            text: "Протестировать"
                            enabled: !archive.busy && archiveField.text.trim().length > 0
                            onClicked: archive.testArchive(archiveField.text)
                            ToolTip.visible: hovered
                            ToolTip.text: "Глубокая проверка и пробная распаковка во " + "временную папку. Нужно свободное место; " + "папка удаляется автоматически."
                        }
                        Button {
                            Layout.fillWidth: true
                            text: "Восстановить избыточность"
                            enabled: !archive.busy && archiveField.text.trim().length > 0
                            onClicked: archive.repair(archiveField.text)
                            ToolTip.visible: hovered
                            ToolTip.text: "Исправить повреждённые сектора по чётности Рида–Соломона "
                                          + "и заново записать чётность, потраченную на исправление. "
                                          + "Если повреждений нет, файл не изменяется."
                        }

                        Text {
                            Layout.fillWidth: true
                            text: "Проверка ничего не пишет на диск · тест дополнительно " + "распаковывает временную копию"
                            color: "#5b6b80"
                            font.pixelSize: 10
                            wrapMode: Text.WordWrap
                        }
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: archive.extractStats.outputBytes !== undefined
                onVisibleChanged: if (visible) page.scrollToResult()
                implicitHeight: archiveColumn.implicitHeight + 24
                radius: 14
                color: "#0f151d"
                border.width: 1
                border.color: "#1f2a38"

                ColumnLayout {
                    id: archiveColumn
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        Text {
                            text: "Архив"
                            color: "#dbe4f0"
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: archiveField.text
                            color: "#64748b"
                            font.pixelSize: 11
                            elide: Text.ElideMiddle
                            Layout.fillWidth: true
                        }
                        Text {
                            visible: archive.extractStats.recovered === true
                            text: (archive.extractStats.unreadableBytes || 0) > 0
                                  ? "RS: нечитаемый сектор восстановлен по чётности"
                                  : ((archive.extractStats.repairedFrames || 0) > 0
                                     ? "RS: исправлено " + (archive.extractStats.repairedFrames || 0) + " кадров"
                                     : "RS: чётность проверена")
                            color: (archive.extractStats.repairedFrames || 0) > 0
                                   || (archive.extractStats.unreadableBytes || 0) > 0 ? "#fbbf24" : "#4ade80"
                            font.pixelSize: 11
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        StatCard {
                            Layout.fillWidth: true
                            label: "Размер архива"
                            value: archive.formatBytes(archive.extractStats.outputBytes || 0)
                            accent: "#93c5fd"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Исходный размер"
                            value: archive.formatBytes(archive.extractStats.inputBytes || 0)
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Коэффициент"
                            value: Number(archive.extractStats.ratio || 0).toFixed(2) + "×"
                            hint: (archive.extractStats.files || 0) + " файлов"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Время"
                            value: Number(archive.extractStats.seconds || 0).toFixed(2) + " с"
                            hint: archive.extractStats.avx2 ? "AVX2" : "scalar"
                        }
                    }
                }
            }

            Rectangle {
                id: verifyCard
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? verifyColumn.implicitHeight + 24 : 0
                visible: archive.verifyStats.ok !== undefined
                onVisibleChanged: if (visible) page.scrollToResult()
                radius: 14
                color: "#0f151d"
                border.width: 1
                border.color: archive.verifyStats.ok === false ? "#7f1d1d" : "#1f6f43"

                ColumnLayout {
                    id: verifyColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Text {
                            text: archive.verifyStats.ok ? "Архив цел" : "Обнаружены повреждения"
                            color: archive.verifyStats.ok ? "#4ade80" : "#f87171"
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: (archive.verifyStats.deep ? "глубокая" : "быстрая") + " проверка · " + Number(archive.verifyStats.seconds || 0).toFixed(2) + " с"
                            color: "#64748b"
                            font.pixelSize: 11
                        }
                        Item {
                            Layout.fillWidth: true
                        }
                        Text {
                            text: archive.verifyStats.footerOk ? "футер OK" : "футер повреждён"
                            color: archive.verifyStats.footerOk ? "#64748b" : "#f87171"
                            font.pixelSize: 11
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: archive.verifyStats.redundancyContainer === true
                        spacing: 8

                        Text {
                            text: "Чётность: " + (archive.verifyStats.redundancy || "")
                                  + " · " + (archive.verifyStats.recoveryFrames || 0) + " кадров"
                            color: "#7c8ba1"
                            font.pixelSize: 11
                        }
                        Text {
                            visible: (archive.verifyStats.repairedFrames || 0) > 0
                            text: "исправлено " + (archive.verifyStats.repairedFrames || 0)
                                  + " (" + archive.formatBytes(archive.verifyStats.repairedBytes || 0) + ")"
                            color: "#fbbf24"
                            font.pixelSize: 11
                        }
                        Text {
                            visible: (archive.verifyStats.unreadableBytes || 0) > 0
                            text: "нечитаемых " + archive.formatBytes(archive.verifyStats.unreadableBytes || 0)
                            color: "#fbbf24"
                            font.pixelSize: 11
                        }
                        Text {
                            visible: archive.verifyStats.headerFromTrailer === true
                            text: "заголовок взят из трейлера"
                            color: "#fbbf24"
                            font.pixelSize: 11
                        }
                        Item {
                            Layout.fillWidth: true
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        StatCard {
                            Layout.fillWidth: true
                            label: "Проверено"
                            value: archive.formatBytes(archive.verifyStats.verifiedBytes || 0)
                            hint: archive.verifyStats.deep ? "из " + archive.formatBytes(archive.verifyStats.originalBytes || 0) : "только заголовки"
                            accent: archive.verifyStats.ok ? "#4ade80" : "#f87171"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Блоки"
                            value: String(archive.verifyStats.blocks || 0)
                            hint: archive.verifyStats.deep ? (archive.verifyStats.badBlocks || 0) + " повреждено" : (archive.verifyStats.level || "")
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Файлы"
                            value: String(archive.verifyStats.files || 0)
                            hint: (archive.verifyStats.dirs || 0) + " папок"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Проблемы"
                            value: String(archive.verifyStats.problemsTotal || 0)
                            hint: (archive.verifyStats.badFiles || 0) + " файлов затронуто"
                            accent: archive.verifyStats.problemsTotal ? "#f87171" : "#4ade80"
                        }
                    }

                    Repeater {
                        model: archive.verifyStats.problems || []
                        delegate: Text {
                            required property var modelData
                            Layout.fillWidth: true
                            text: "• " + (modelData.member.length ? modelData.member : "архив") + ": " + modelData.message
                            color: "#fca5a5"
                            font.pixelSize: 11
                            wrapMode: Text.WrapAnywhere
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        visible: (archive.verifyStats.problemsTotal || 0) > (archive.verifyStats.problems || []).length
                        text: "…и ещё " + ((archive.verifyStats.problemsTotal || 0) - (archive.verifyStats.problems || []).length) + " проблем"
                        color: "#fca5a5"
                        font.pixelSize: 11
                    }
                }
            }
            Rectangle {
                id: testCard
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? testColumn.implicitHeight + 24 : 0
                visible: archive.testStats.ok !== undefined
                onVisibleChanged: if (visible) page.scrollToResult()
                radius: 14
                color: "#0f151d"
                border.width: 1
                border.color: archive.testStats.ok === false ? "#7f1d1d" : "#1f6f43"

                ColumnLayout {
                    id: testColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Text {
                            text: archive.testStats.ok ? "Тест архива пройден" : "Тест архива не пройден"
                            color: archive.testStats.ok ? "#4ade80" : "#f87171"
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: "проверка + пробная распаковка · " + Number(archive.testStats.seconds || 0).toFixed(2) + " с"
                            color: "#64748b"
                            font.pixelSize: 11
                        }
                        Item {
                            Layout.fillWidth: true
                        }
                        Text {
                            text: archive.testStats.extracted ? "распаковка OK" : "распаковка не выполнена"
                            color: archive.testStats.extracted ? "#64748b" : "#f87171"
                            font.pixelSize: 11
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        StatCard {
                            Layout.fillWidth: true
                            label: "Проверено"
                            value: archive.formatBytes(archive.testStats.verifiedBytes || 0)
                            hint: "из " + archive.formatBytes(archive.testStats.originalBytes || 0)
                            accent: archive.testStats.ok ? "#4ade80" : "#f87171"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Распаковано"
                            value: String(archive.testStats.extractedFiles || 0)
                            hint: archive.formatBytes(archive.testStats.extractedBytes || 0)
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Распаковка"
                            value: archive.testStats.extracted ? Number(archive.testStats.extractSeconds || 0).toFixed(2) + " с" : "—"
                            hint: archive.testStats.extracted ? "во временную папку" : "пропущена"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Проблемы"
                            value: String(archive.testStats.problemsTotal || 0)
                            hint: archive.testStats.ok ? "архив исправен" : "есть повреждения"
                            accent: archive.testStats.problemsTotal ? "#f87171" : "#4ade80"
                        }
                    }

                    Repeater {
                        model: archive.testStats.problems || []
                        delegate: Text {
                            required property var modelData
                            Layout.fillWidth: true
                            text: "• " + (modelData.member.length ? modelData.member : "архив") + ": " + modelData.message
                            color: "#fca5a5"
                            font.pixelSize: 11
                            wrapMode: Text.WrapAnywhere
                        }
                    }
                }
            }
            Rectangle {
                id: repairCard
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? repairColumn.implicitHeight + 24 : 0
                visible: archive.repairStats.level !== undefined
                onVisibleChanged: if (visible) page.scrollToResult()
                radius: 14
                color: "#0f151d"
                border.width: 1
                border.color: archive.repairStats.rewritten ? "#1f6f43" : "#243041"

                ColumnLayout {
                    id: repairColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Text {
                            text: archive.repairStats.rewritten
                                  ? "Чётность восстановлена"
                                  : "Повреждений не найдено"
                            color: archive.repairStats.rewritten ? "#4ade80" : "#dbe4f0"
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: "восстановление · " + Number(archive.repairStats.seconds || 0).toFixed(2) + " с"
                            color: "#64748b"
                            font.pixelSize: 11
                        }
                        Item {
                            Layout.fillWidth: true
                        }
                        Text {
                            text: archive.repairStats.rewritten
                                  ? "файл перезаписан"
                                  : "файл не изменён"
                            color: "#64748b"
                            font.pixelSize: 11
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        StatCard {
                            Layout.fillWidth: true
                            label: "Уровень"
                            value: archive.repairStats.level || ""
                            hint: "Рид–Соломон"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Кадров"
                            value: String(archive.repairStats.frames || 0)
                            hint: "всего в контейнере"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Исправлено"
                            value: String(archive.repairStats.repairedFrames || 0)
                            hint: archive.formatBytes(archive.repairStats.repairedBytes || 0)
                            accent: (archive.repairStats.repairedFrames || 0) > 0 ? "#4ade80" : "#64748b"
                        }
                        StatCard {
                            Layout.fillWidth: true
                            label: "Заголовок"
                            value: archive.repairStats.headerFromTrailer ? "трейлер" : "основной"
                            hint: archive.repairStats.headerFromTrailer ? "ведущий сектор был испорчен" : "копии совпадают"
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        visible: (archive.repairStats.unreadableBytes || 0) > 0
                        text: "Диск не отдал " + archive.formatBytes(archive.repairStats.unreadableBytes || 0)
                              + " — эти сектора восстановлены по чётности и записаны заново"
                        color: "#7c8ba1"
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
                    }
                }
            }
        }
    }

    Rectangle {
        id: scrollHint
        visible: scroller.contentHeight > scroller.height + 1
        anchors.right: parent.right
        anchors.rightMargin: 5
        anchors.top: scroller.top
        anchors.topMargin: scroller.visibleArea.yPosition * scroller.height
        width: 4
        height: Math.max(28, scroller.height * scroller.visibleArea.heightRatio)
        radius: 2
        color: "#3b4a5f"
        z: 2
    }

    Timer {
        id: settleTimer
        interval: 60
        repeat: true
        property int ticks: 0
        onRunningChanged: if (running) ticks = 0
        onTriggered: {
            page.scrollToBottom();
            if (++ticks >= 8) {
                page.stickToBottom = false;
                stop();
            }
        }
    }

    DropArea {
        anchors.fill: parent
        enabled: !archive.busy
        onDropped: function (drag) {
            if (drag.hasUrls && drag.urls.length > 0) {
                page.pickArchive(page.pathFromUrl(drag.urls[0]));
            }
        }
    }

    FileDialog {
        id: archiveDialog
        title: "Открыть архив"
        fileMode: FileDialog.OpenFile
        nameFilters: ["Архивы LZ (*.lza)", "Все файлы (*)"]
        onAccepted: page.pickArchive(page.pathFromUrl(selectedFile))
    }

    FolderDialog {
        id: destinationDialog
        title: "Папка назначения"
        onAccepted: {
            destinationField.text = page.pathFromUrl(selectedFolder);
            page.destinationTouched = true;
        }
    }
}
