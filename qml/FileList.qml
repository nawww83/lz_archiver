import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root

    property var entries: []
    property bool removable: false
    property bool showPacked: false
    property string emptyText: "Список пуст"
    property int rowHeight: 52
    signal removeRequested(int index)

    function secondary(entry) {
        if (entry.isDir) {
            return entry.blocks > 0 ? "папка · " + entry.blocks + " блоков" : "папка"
        }
        const parts = []
        // Пустой файл — это не «файл без размера»: formatBytes(0) даёт «0 Б»,
        // поэтому проверяем наличие поля, а не его величину.
        if (entry.size !== undefined && entry.size !== null) {
            parts.push(archive.formatBytes(entry.size))
        }
        if (entry.blocks > 0) {
            parts.push(entry.blocks + " бл.")
        }
        return parts.length > 0 ? parts.join(" · ") : "файл"
    }

    function packedText(entry) {
        if (!root.showPacked || entry.isDir || !entry.packed || entry.packed <= 0) {
            return ""
        }
        return "→ " + archive.formatBytes(entry.packed)
    }

    ListView {
        id: view
        anchors.fill: parent
        clip: true
        model: root.entries
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {
            id: verticalBar
            policy: ScrollBar.AsNeeded
        }

        delegate: Rectangle {
            required property int index
            required property var modelData

            width: view.width
            height: root.rowHeight
            color: index % 2 === 0 ? "#111821" : "transparent"
            radius: 6

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 12
                // Полоса прокрутки рисуется поверх делегата.  Пока содержимое
                // не помещается в список (size < 1), сдвигаем правую границу
                // строки на ширину ползунка, иначе он закрывает кнопку ✕ и
                // хвост длинного имени.  Материальная полоса прокрутки держит
                // visible == true и при AsNeeded, поэтому ориентируемся на size.
                anchors.rightMargin: 8 + (verticalBar.size < 1.0 ? verticalBar.width : 0)
                spacing: 10

                Rectangle {
                    Layout.preferredWidth: 8
                    Layout.preferredHeight: 8
                    radius: 4
                    color: modelData.isDir ? "#f59e0b" : "#38bdf8"
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 1

                    Text {
                        text: modelData.name
                        color: "#e2e8f0"
                        font.pixelSize: 13
                        elide: Text.ElideMiddle
                        Layout.fillWidth: true
                    }
                    Text {
                        text: root.secondary(modelData)
                        color: "#64748b"
                        font.pixelSize: 11
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }

                Text {
                    visible: text.length > 0
                    text: root.packedText(modelData)
                    color: "#5eead4"
                    font.pixelSize: 12
                    font.family: "Consolas"
                }

                ToolButton {
                    visible: root.removable
                    text: "✕"
                    font.pixelSize: 12
                    implicitWidth: 28
                    implicitHeight: 28
                    onClicked: root.removeRequested(index)
                    ToolTip.visible: hovered
                    ToolTip.text: "Убрать из списка"
                }
            }
        }
    }

    Text {
        anchors.centerIn: parent
        visible: root.entries.length === 0
        text: root.emptyText
        color: "#5b6b80"
        font.pixelSize: 13
    }
}
