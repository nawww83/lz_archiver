import QtQuick
import QtQuick.Layouts

// Зона приёма файлов с пунктирной рамкой.  Обычный DropArea был бы невидим,
// поэтому компонент сам рисует рамку и пересылает URL.
Rectangle {
    id: zone

    property string title: "Перетащите файлы сюда"
    property string hint: "или используйте кнопки ниже"
    property bool interactive: true
    signal urlsDropped(var urls)

    implicitHeight: 126
    radius: 14
    color: drop.containsDrag ? "#14312c" : "#10161e"
    border.width: drop.containsDrag ? 2 : 1
    border.color: drop.containsDrag ? "#2dd4bf" : "#2b3949"

    Behavior on color { ColorAnimation { duration: 120 } }
    Behavior on border.color { ColorAnimation { duration: 120 } }

    DropArea {
        id: drop
        anchors.fill: parent
        enabled: zone.interactive
        onDropped: function (drag) {
            if (drag.hasUrls) {
                zone.urlsDropped(drag.urls)
            }
        }
    }

    ColumnLayout {
        anchors.centerIn: parent
        spacing: 4

        Text {
            text: "⇩"
            color: drop.containsDrag ? "#5eead4" : "#3b82f6"
            font.pixelSize: 30
            Layout.alignment: Qt.AlignHCenter
        }
        Text {
            text: zone.title
            color: "#dbe4f0"
            font.pixelSize: 15
            font.weight: Font.DemiBold
            Layout.alignment: Qt.AlignHCenter
        }
        Text {
            text: zone.hint
            color: "#71809a"
            font.pixelSize: 12
            Layout.alignment: Qt.AlignHCenter
        }
    }
}
