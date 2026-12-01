import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A dialog checkbox: Folio's accent fill and check glyph, with no ripple or
// animation. Return and Enter toggle it as Space does.
AbstractButton {
    id: box

    checkable: true
    Accessible.name: text
    Keys.onReturnPressed: toggle()
    Keys.onEnterPressed: toggle()

    contentItem: RowLayout {
        spacing: 10
        Rectangle {
            implicitWidth: 18
            implicitHeight: 18
            radius: Math.min(3, theme.radius)
            color: box.checked ? theme.accent : "transparent"
            border.width: box.checked ? 0 : 1
            border.color: box.visualFocus ? theme.accent : Qt.alpha(theme.foreground, 0.4)
            Glyph {
                anchors.centerIn: parent
                visible: box.checked
                name: "check"
                size: 14
                stroke: 2
                color: theme.accentForeground
            }
        }
        FolioText {
            text: box.text
            color: box.visualFocus ? theme.brightForeground : theme.foreground
        }
    }
}
