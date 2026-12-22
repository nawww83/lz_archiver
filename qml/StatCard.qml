import QtQuick
import QtQuick.Layouts

Rectangle {
    id: card

    property string label: ""
    property string value: ""
    property string hint: ""
    property color accent: "#2dd4bf"

    implicitHeight: 82
    implicitWidth: 150
    radius: 12
    color: "#131a23"
    border.width: 1
    border.color: "#243041"

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.topMargin: 11
        anchors.bottomMargin: 11
        spacing: 2

        Text {
            text: card.label.toUpperCase()
            color: "#7c8ba1"
            font.pixelSize: 10
            font.letterSpacing: 1.1
            elide: Text.ElideRight
            Layout.fillWidth: true
        }

        Text {
            text: card.value
            color: card.accent
            font.pixelSize: 21
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            Layout.fillWidth: true
        }

        Text {
            visible: text.length > 0
            text: card.hint
            color: "#64748b"
            font.pixelSize: 11
            elide: Text.ElideRight
            Layout.fillWidth: true
        }
    }
}
