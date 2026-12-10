import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A dialog checkbox: Folio's accent fill and check glyph, with no ripple or
// animation. Return and Enter toggle it as Space does.
AbstractButton {
    id: box

    checkable: true
    Accessible.name: text
    // Told as a click is, so whatever reacts to the box hears it.
    Keys.onReturnPressed: { toggle(); toggled() }
    Keys.onEnterPressed: { toggle(); toggled() }

    contentItem: RowLayout {
        spacing: 10
        Rectangle {
            implicitWidth: Math.round(18 * theme.textScale)
            implicitHeight: Math.round(18 * theme.textScale)
            radius: Math.min(3, theme.radius)
            color: box.checked ? theme.accent : "transparent"
            border.width: box.checked ? 0 : 1
            border.color: box.visualFocus ? theme.accent : Qt.alpha(theme.foreground, 0.4)
            // The ring the buttons show for the keyboard, clear of the box so
            // it shows round a ticked one too.
            Rectangle {
                visible: box.visualFocus
                anchors.fill: parent
                anchors.margins: -3
                radius: parent.radius + 3
                color: "transparent"
                border.width: 2
                border.color: theme.accent
            }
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
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.Wrap
            text: box.text
            color: box.visualFocus ? theme.brightForeground : theme.foreground
        }
    }
}
