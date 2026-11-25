import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Dialogs
import QtQuick.Layouts

Item {
    id: page

    property var inputs: []
    property bool outputTouched: false

    // Путь из QUrl (drag & drop, диалоги).  QUrl::toLocalFile() внутри
    // контроллера сам декодирует %20/%23 и сохраняет ведущий слэш Unix-пути;
    // обычная строка пути возвращается как есть.
    function pathFromUrl(u) {
        if (typeof u === "string") {
            return u
        }
        return archive.urlToLocalPath(u)
    }

    function paths() {
        return inputs.map(function (entry) { return entry.path })
    }

    function totalSize() {
        let total = 0
        for (let i = 0; i < inputs.length; ++i) {
            total += inputs[i].size || 0
        }
        return total
    }

    // Подставляет путь к архиву по входным данным, пока пользователь не изменил
    // его вручную: одна папка даёт <папка>.lza рядом с ней, один файл —
    // <имя файла>.lza, несколько элементов — archive.lza.
    function refreshSuggestion() {
        if (outputTouched) {
            return
        }
        outputField.text = inputs.length > 0 ? archive.suggestArchivePath(paths()) : ""
    }

    // Открывает диалог сохранения уже в нужном каталоге и с подставленным
    // именем: иначе при выборе пути приходится вручную набирать имя папки.
    function openSaveDialog() {
        let target = outputField.text.trim()
        if (target.length === 0 && inputs.length > 0) {
            target = archive.suggestArchivePath(paths())
        }
        if (target.length > 0) {
            saveDialog.currentFolder =
                archive.localFileUrl(archive.parentDirectory(target), true)
            saveDialog.selectedFile = archive.localFileUrl(target)
        }
        saveDialog.open()
    }

    function addPaths(list) {
        let next = inputs.slice()
        for (let i = 0; i < list.length; ++i) {
            const p = pathFromUrl(list[i])
            if (!p || p.length === 0) {
                continue
            }
            let duplicate = false
            for (let k = 0; k < next.length; ++k) {
                if (next[k].path.toLowerCase() === p.toLowerCase()) {
                    duplicate = true
                    break
                }
            }
            if (duplicate) {
                continue
            }
            next.push({
                path: p,
                name: archive.fileName(p),
                isDir: archive.isDirectory(p),
                size: archive.fileSize(p)
            })
        }
        inputs = next
        refreshSuggestion()
    }

    function removeAt(index) {
        const next = inputs.slice()
        if (index >= 0 && index < next.length) {
            next.splice(index, 1)
            inputs = next
        }
        if (inputs.length === 0) {
            outputTouched = false
            outputField.text = ""
        } else {
            refreshSuggestion()
        }
    }

    function clearInputs() {
        inputs = []
        outputTouched = false
        outputField.text = ""
    }

    function levelValue() {
        return levelCombo.model[levelCombo.currentIndex].value
    }

    function codecValue() {
        return codecCombo.model[codecCombo.currentIndex].value
    }

    function redundancyValue() {
        return redundancyCombo.model[redundancyCombo.currentIndex].value
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 20
        spacing: 14

        // Путь к архиву — в самом верху: имя подставляется сразу при выборе
        // папки, и его видно, не прокручивая настройки.
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: outputRow.implicitHeight + 20
            radius: 14
            color: "#0f151d"
            border.width: 1
            border.color: "#1f2a38"

            RowLayout {
                id: outputRow
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 14
                spacing: 8

                Text {
                    text: "Архив"
                    color: "#dbe4f0"
                    font.pixelSize: 13
                    font.weight: Font.DemiBold
                }
                TextField {
                    id: outputField
                    Layout.fillWidth: true
                    placeholderText: "C:/path/to/archive.lza"
                    enabled: !archive.busy
                    onTextEdited: page.outputTouched = true
                    ToolTip.visible: hovered
                    ToolTip.text: "Куда сохранить архив .lza"
                }
                ToolButton {
                    text: "…"
                    enabled: !archive.busy
                    onClicked: page.openSaveDialog()
                    ToolTip.visible: hovered
                    ToolTip.text: "Выбрать, куда сохранить архив .lza"
                }
            }
        }

        DropZone {
            Layout.fillWidth: true
            title: "Перетащите файлы или папки"
            hint: "Содержимое папок добавляется рекурсивно; символические ссылки пропускаются"
            interactive: !archive.busy
            onUrlsDropped: function (urls) { page.addPaths(urls) }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 14

            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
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
                        spacing: 8

                        Text {
                            text: "Входные данные"
                            color: "#dbe4f0"
                            font.pixelSize: 14
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: inputs.length === 0
                                  ? "пусто"
                                  : inputs.length + " · " + archive.formatBytes(page.totalSize())
                            color: "#64748b"
                            font.pixelSize: 12
                        }
                        Item { Layout.fillWidth: true }

                        Button {
                            text: "Файлы…"
                            enabled: !archive.busy
                            onClicked: fileDialog.open()
                            ToolTip.visible: hovered
                            ToolTip.text: "Добавить отдельные файлы в список"
                        }
                        Button {
                            text: "Папка…"
                            enabled: !archive.busy
                            onClicked: folderDialog.open()
                            ToolTip.visible: hovered
                            ToolTip.text: "Добавить папку целиком, вместе с подпапками"
                        }
                        ToolButton {
                            text: "✕"
                            enabled: !archive.busy && inputs.length > 0
                            onClicked: page.clearInputs()
                            ToolTip.visible: hovered
                            ToolTip.text: "Очистить список"
                        }
                    }

                    FileList {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        entries: page.inputs
                        removable: !archive.busy
                        emptyText: "Перетащите файлы вверх или выберите их кнопками"
                        onRemoveRequested: function (index) { page.removeAt(index) }
                    }

                    Rectangle {
                        id: resultPanel
                        Layout.fillWidth: true
                        Layout.preferredHeight: visible ? implicitHeight : 0
                        visible: archive.compressStats.outputBytes !== undefined
                        implicitHeight: resultColumn.implicitHeight + 24
                        radius: 14
                        color: "#131a23"
                        border.width: 1
                        border.color: "#243041"

                        ColumnLayout {
                            id: resultColumn
                            anchors.fill: parent
                            anchors.margins: 12
                            spacing: 8

                            RowLayout {
                                Layout.fillWidth: true
                                Text {
                                    text: "Результат"
                                    color: "#dbe4f0"
                                    font.pixelSize: 13
                                    font.weight: Font.DemiBold
                                }
                                Text {
                                    text: (archive.compressStats.level || "")
                                          + " · " + (archive.compressStats.codec || "")
                                          + (archive.compressStats.redundancy !== undefined
                                             && archive.compressStats.redundancy !== "нет"
                                             ? " · RS " + archive.compressStats.redundancy
                                             : "")
                                    color: "#64748b"
                                    font.pixelSize: 11
                                }
                                Item { Layout.fillWidth: true }
                                Text {
                                    text: archive.compressStats.matches !== undefined
                                          ? archive.compressStats.matches + " совпадений · "
                                            + Number(archive.compressStats.matchPercent).toFixed(1) + "% покрытия"
                                          : ""
                                    color: "#64748b"
                                    font.pixelSize: 11
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10

                                StatCard {
                                    Layout.fillWidth: true
                                    label: "Размер архива"
                                    value: archive.formatBytes(archive.compressStats.outputBytes || 0)
                                    hint: "вход " + archive.formatBytes(archive.compressStats.inputBytes || 0)
                                          + (archive.compressStats.redundancyBytes > 0
                                             ? " · чётность +"
                                               + archive.formatBytes(archive.compressStats.redundancyBytes)
                                             : "")
                                }
                                StatCard {
                                    Layout.fillWidth: true
                                    label: "Коэффициент"
                                    value: Number(archive.compressStats.ratio || 0).toFixed(2) + "×"
                                    hint: (archive.compressStats.files || 0) + " файлов · "
                                          + (archive.compressStats.blocks || 0) + " блоков"
                                          + (archive.compressStats.solidGroups > 0
                                             ? " · solid " + archive.compressStats.solidGroups
                                             : "")
                                          + (archive.compressStats.duplicateFiles > 0
                                             ? " · копий " + archive.compressStats.duplicateFiles
                                               + " (" + Math.round(100
                                                   * archive.compressStats.duplicateFiles
                                                   / archive.compressStats.files) + "%)"
                                             : "")
                                }
                                StatCard {
                                    Layout.fillWidth: true
                                    label: "Скорость"
                                    value: (Number(archive.compressStats.speed || 0) / 1e6).toFixed(1)
                                           + " МБ/с"
                                    hint: "сжатие"
                                }
                                StatCard {
                                    Layout.fillWidth: true
                                    label: "Время"
                                    value: Number(archive.compressStats.seconds || 0).toFixed(2) + " с"
                                    hint: archive.compressStats.avx2 ? "AVX2" : "scalar"
                                    accent: "#93c5fd"
                                }
                            }
                        }
                    }
                }
            }

            Rectangle {
                Layout.preferredWidth: 342
                Layout.fillHeight: true
                radius: 14
                color: "#0f151d"
                border.width: 1
                border.color: "#1f2a38"

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 16
                    spacing: 8

                    Text {
                        text: "Настройки"
                        color: "#dbe4f0"
                        font.pixelSize: 14
                        font.weight: Font.DemiBold
                    }

                    Flickable {
                        id: settingsFlick
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: 60
                        contentWidth: width
                        contentHeight: settingsColumn.implicitHeight
                        clip: true
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                        ColumnLayout {
                            id: settingsColumn
                            width: settingsFlick.width - 6
                            spacing: 5

                            Text {
                                text: "Уровень сжатия"
                                color: "#7c8ba1"
                                font.pixelSize: 11
                            }
                            ComboBox {
                                id: levelCombo
                                Layout.fillWidth: true
                                enabled: !archive.busy
                                textRole: "text"
                                valueRole: "value"
                                currentIndex: 1
                                model: [
                                    { text: "Быстрый", value: 1 },
                                    { text: "Сбалансированный", value: 2 },
                                    { text: "Максимальный", value: 3 },
                                    { text: "Без сжатия", value: 0 }
                                ]
                                ToolTip.visible: hovered
                                ToolTip.text: "Глубина поиска совпадений и размер блока LZ77. "
                                              + "Сбалансированный — по умолчанию."
                            }
                            Text {
                                text: levelCombo.currentIndex === 0
                                      ? "Небольшая глубина поиска, минимум времени."
                                      : levelCombo.currentIndex === 1
                                        ? "Оптимальный баланс скорости и размера."
                                        : levelCombo.currentIndex === 2
                                          ? "Глубокий поиск совпадений, максимум сжатия."
                                          : "Только контейнер, данные копируются как есть."
                                color: "#5b6b80"
                                font.pixelSize: 11
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                                Layout.bottomMargin: 6
                            }

                            Text {
                                text: "Энтропийный кодек"
                                color: "#7c8ba1"
                                font.pixelSize: 11
                            }
                            ComboBox {
                                id: codecCombo
                                Layout.fillWidth: true
                                enabled: !archive.busy
                                textRole: "text"
                                valueRole: "value"
                                currentIndex: 0
                                model: [
                                    { text: "Авто (эвристика)", value: 0 },
                                    { text: "Huffman", value: 1 },
                                    { text: "rANS", value: 2 },
                                    { text: "Без энтропии", value: 3 }
                                ]
                                ToolTip.visible: hovered
                                ToolTip.text: "Кодирование после LZ77. «Авто» выбирает Huffman "
                                              + "или rANS по статистике блока."
                            }

                            Text {
                                text: "Избыточность"
                                color: "#7c8ba1"
                                font.pixelSize: 11
                            }
                            ComboBox {
                                id: redundancyCombo
                                Layout.fillWidth: true
                                enabled: !archive.busy && archive.avx2
                                textRole: "text"
                                valueRole: "value"
                                currentIndex: 0
                                model: [
                                    { text: "Нет", value: 0 },
                                    { text: "Низкая · +4,5 %", value: 1 },
                                    { text: "Средняя · +7,1 %", value: 2 },
                                    { text: "Высокая · +13,3 %", value: 3 },
                                    { text: "Максимальная · +26,7 %", value: 4 }
                                ]
                                ToolTip.visible: hovered
                                ToolTip.text: "Чётность Рида–Соломона поверх всего архива: "
                                              + "испорченный сектор диска исправляется при чтении. "
                                              + (archive.avx2
                                                 ? "Требует AVX2 (есть)."
                                                 : "Нужен процессор с AVX2.")
                            }
                            Text {
                                text: !archive.avx2
                                      ? "Недоступно: процессор не поддерживает AVX2."
                                      : redundancyCombo.currentIndex === 0
                                        ? "Архив без резерва: порча сектора необратима."
                                        : redundancyCombo.currentIndex === 1
                                          ? "Переживёт сектор 4Кн; в полном кадре — дыру до 24 КиБ."
                                          : redundancyCombo.currentIndex === 2
                                            ? "Переживёт сектор 4Кн; в полном кадре — дыру до 40 КиБ."
                                            : redundancyCombo.currentIndex === 3
                                              ? "Переживёт сектор 4Кн; в полном кадре — дыру до 79 КиБ."
                                              : "Переживёт сектор 4Кн; в полном кадре — дыру до 187 КиБ."
                                color: "#5b6b80"
                                font.pixelSize: 11
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                                Layout.bottomMargin: 6
                            }

                            Text {
                                text: "Потоки CPU"
                                color: "#7c8ba1"
                                font.pixelSize: 11
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                SpinBox {
                                    id: threadsSpin
                                    from: 1
                                    to: Math.max(64, archive.idealThreads)
                                    value: archive.idealThreads
                                    editable: false
                                    enabled: !archive.busy
                                    ToolTip.visible: hovered
                                    ToolTip.text: "Сколько блоков сжимать одновременно. "
                                                  + "По умолчанию — число логических ядер."
                                }
                                Text {
                                    text: "блоков параллельно"
                                    color: "#5b6b80"
                                    font.pixelSize: 11
                                }
                                Item { Layout.fillWidth: true }
                            }
                        }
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
                        enabled: inputs.length > 0
                                 && outputField.text.trim().length > 0
                        text: "Создать архив"
                        font.pixelSize: 14
                        font.weight: Font.DemiBold
                        onClicked: archive.compress(page.paths(), outputField.text,
                                                    page.levelValue(), page.codecValue(),
                                                    threadsSpin.value,
                                                    page.redundancyValue())
                        ToolTip.visible: hovered
                        ToolTip.text: "Сжать отмеченные файлы и папки в архив .lza"
                    }
                    Button {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 46
                        visible: archive.busy
                        enabled: !archive.cancelRequested
                        text: archive.cancelRequested ? "Отмена…" : "Отменить сжатие"
                        font.pixelSize: 14
                        font.weight: Font.DemiBold
                        Material.background: "#3a2a12"
                        Material.foreground: "#fbbf24"
                        onClicked: archive.cancel()
                        ToolTip.visible: hovered
                        ToolTip.text: "Прервать сжатие; недописанный архив удаляется"
                    }
                }

                // Индикатор прокрутки настроек.  Он живёт в панели, а не в
                // колонке настроек, поэтому settingsFlick ему не родитель и не
                // брат: anchors.top: settingsFlick.top недопустим.  Смещение
                // считаем через mapToItem — оно пересчитывается при раскладке.
                Rectangle {
                    id: scrollHint
                    visible: settingsFlick.contentHeight > settingsFlick.height + 1
                    anchors.right: parent.right
                    anchors.rightMargin: 5
                    anchors.top: parent.top
                    anchors.topMargin: settingsFlick.mapToItem(parent, 0, 0).y
                                    + settingsFlick.visibleArea.yPosition * settingsFlick.height
                    width: 4
                    height: Math.max(28, settingsFlick.height * settingsFlick.visibleArea.heightRatio)
                    radius: 2
                    color: "#3b4a5f"
                    z: 2
                }
            }
        }
    }

    FileDialog {
        id: fileDialog
        title: "Выберите файлы для архива"
        fileMode: FileDialog.OpenFiles
        nameFilters: ["Все файлы (*)"]
        onAccepted: {
            const list = []
            for (let i = 0; i < selectedFiles.length; ++i) {
                list.push(selectedFiles[i])
            }
            page.addPaths(list)
        }
    }

    FolderDialog {
        id: folderDialog
        title: "Выберите папку для архива"
        onAccepted: page.addPaths([selectedFolder])
    }

    FileDialog {
        id: saveDialog
        title: "Сохранить архив"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "lza"
        nameFilters: ["Архив LZ (*.lza)", "Все файлы (*)"]
        onAccepted: {
            outputField.text = page.pathFromUrl(selectedFile)
            page.outputTouched = true
        }
    }
}
