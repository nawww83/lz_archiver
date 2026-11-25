import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: window

    width: 1180
    height: 820
    minimumWidth: 940
    minimumHeight: 660
    visible: true
    title: "LZ Archiver"
    color: "#0b1016"

    Material.theme: Material.Dark
    Material.accent: "#2dd4bf"
    Material.primary: "#10161e"
    Material.background: "#0b1016"
    Material.foreground: "#e2e8f0"

    property bool toastSuccess: true
    // Истина, когда пользователь закрыл окно во время фоновой операции:
    // закрытие откладывается до сигнала finished, а задача отменяется.
    property bool closePending: false

    onClosing: (close) => {
        if (!archive.busy) {
            return
        }
        // Рабочий поток нельзя прервать мгновенно, а деструктор контроллера
        // ждёт join(). Поэтому окно остаётся на экране со статусом отмены и
        // закрывается из onFinished, а не исчезает с зависшим процессом.
        close.accepted = false
        window.closePending = true
        archive.cancel()
    }

    Item {
        anchors.fill: parent

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 70
                color: "#0b1016"

                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: 1
                    color: "#1c2632"
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 22
                    anchors.rightMargin: 18
                    spacing: 12

                    Rectangle {
                        Layout.preferredWidth: 40
                        Layout.preferredHeight: 40
                        radius: 11
                        color: "#12332e"
                        border.width: 1
                        border.color: "#2dd4bf"

                        Text {
                            anchors.centerIn: parent
                            text: "LZ"
                            color: "#5eead4"
                            font.pixelSize: 15
                            font.weight: Font.Bold
                            font.family: "Consolas"
                        }
                    }

                    ColumnLayout {
                        spacing: 0
                        Text {
                            text: "LZ Archiver"
                            color: "#f1f5f9"
                            font.pixelSize: 20
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: "LZ77 · Huffman · rANS · AVX2"
                            color: "#64748b"
                            font.pixelSize: 11
                        }
                    }

                    Item { Layout.fillWidth: true }

                    Rectangle {
                        Layout.preferredHeight: 26
                        Layout.preferredWidth: backendLabel.implicitWidth + 18
                        radius: 13
                        color: "#101a24"
                        border.width: 1
                        border.color: "#22303f"

                        Text {
                            id: backendLabel
                            anchors.centerIn: parent
                            text: archive.avx2 ? "AVX2" : "scalar"
                            color: archive.avx2 ? "#5eead4" : "#94a3b8"
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                    }

                    ToolButton {
                        text: "?"
                        font.pixelSize: 14
                        onClicked: aboutDialog.open()
                        ToolTip.visible: hovered
                        ToolTip.text: "О программе"
                    }
                }
            }

            TabBar {
                id: tabs
                Layout.fillWidth: true
                Layout.preferredHeight: 46
                currentIndex: 0
                background: Rectangle { color: "#0b1016" }

                TabButton {
                    text: "Сжать"
                    width: 124
                    font.pixelSize: 13
                }
                TabButton {
                    text: "Извлечь"
                    width: 124
                    font.pixelSize: 13
                }
            }

            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: tabs.currentIndex

                CompressPage { }
                ExtractPage { }
            }
        }

        Rectangle {
            id: toast
            z: 100
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.rightMargin: 20
            anchors.topMargin: 18
            width: 330
            height: 58
            radius: 11
            visible: opacity > 0.01
            opacity: 0
            color: window.toastSuccess ? "#102b26" : "#34171b"
            border.width: 1
            border.color: window.toastSuccess ? "#2dd4bf" : "#f87171"

            Behavior on opacity { NumberAnimation { duration: 180 } }

            Text {
                id: toastText
                anchors.fill: parent
                anchors.margins: 13
                verticalAlignment: Text.AlignVCenter
                color: window.toastSuccess ? "#d1fae5" : "#fecdd3"
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                // Две строки — высота блока; дальше elide обрезает длинный путь
                // или текст ошибки, вместо того чтобы вылезать за рамку.
                maximumLineCount: 2
                elide: Text.ElideRight
            }

            Timer {
                id: toastTimer
                interval: 3200
                onTriggered: toast.opacity = 0
            }
        }
    }

    footer: Rectangle {
        height: 40
        color: "#080c11"

        Rectangle {
            anchors.top: parent.top
            width: parent.width
            height: 1
            color: "#18222d"
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 18
            anchors.rightMargin: 14
            spacing: 10

            Rectangle {
                Layout.preferredWidth: 7
                Layout.preferredHeight: 7
                radius: 4
                color: archive.busy ? (archive.cancelRequested ? "#f59e0b" : "#2dd4bf")
                                    : (archive.lastError.length > 0 ? "#f87171" : "#334155")
            }

            Text {
                text: archive.status.length > 0 ? archive.status
                                                : "Готово к работе"
                color: "#94a3b8"
                font.pixelSize: 11
                elide: Text.ElideRight
                Layout.fillWidth: true
            }

            Text {
                text: "формат v2 · solid-блоки"
                color: "#475569"
                font.pixelSize: 11
            }
        }
    }

    Connections {
        target: archive
        function onFinished(success, message) {
            window.toastSuccess = success
            toastText.text = message
            // Ошибку с путём или подробностью показываем дольше, чем успех.
            toastTimer.interval = success ? 3200 : 6500
            toast.opacity = 1
            toastTimer.restart()
            if (window.closePending) {
                window.closePending = false
                window.close()
            }
        }
    }

    Dialog {
        id: aboutDialog
        title: "О программе"
        modal: true
        anchors.centerIn: parent
        width: 430

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Text {
                text: "LZ Archiver 1.0"
                color: "#f1f5f9"
                font.pixelSize: 18
                font.weight: Font.DemiBold
            }
            Text {
                text: "Архиватор с собственным LZ77-препроцессором и энтропийным "
                      + "кодированием Huffman / rANS. Каждый блок сжимается независимо, "
                      + "кодек выбирается эвристикой по данным."
                color: "#94a3b8"
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Text {
                text: "• Уровни: быстрый, сбалансированный, максимальный, без сжатия\n"
                      + "• Окно поиска: 4 МиБ, хеш-цепочки + ленивое сопоставление\n"
                      + "• SIMD: AVX2 с скалярным запасным путём\n"
                      + "• Целостность: XXH64 для каждого блока"
                color: "#64748b"
                font.pixelSize: 12
                lineHeight: 1.35
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Text {
                text: "SIMD-бэкенд: " + archive.backend + " · " + archive.buildType
                color: "#5eead4"
                font.pixelSize: 11
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                Button {
                    text: "Закрыть"
                    onClicked: aboutDialog.close()
                }
            }
        }
    }
}
