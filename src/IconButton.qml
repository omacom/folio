import QtQuick
import Folio 1.0
import QtQuick.Controls

// A square toolbar button holding one glyph. `text` is its accessible name
// and tooltip, never drawn.
AbstractButton {
    id: button

    property string glyph
    property bool active: false
    // Greyed out until hovered or in use.
    property bool quiet: false
    property real glyphSize: 18
    readonly property bool pointerHovered: button.hovered && InputMode.pointer

    implicitWidth: Math.round(36 * theme.textScale)
    implicitHeight: Math.round(36 * theme.textScale)
    focusPolicy: Qt.NoFocus
    hoverEnabled: true

    Accessible.name: text
    // Its own tooltip, painted in the theme's colors.
    FolioToolTip {
        visible: button.pointerHovered && button.text.length > 0
        text: button.text
    }

    background: Rectangle {
        radius: Math.min(4, theme.radius)
        color: button.active ? Qt.alpha(theme.accent, 0.16)
             : button.pointerHovered && button.enabled ? Qt.alpha(theme.foreground, 0.08)
             : "transparent"
    }

    contentItem: Item {
        Glyph {
            anchors.centerIn: parent
            name: button.glyph
            size: button.glyphSize
            color: !button.enabled ? Qt.alpha(theme.foreground, 0.35)
                 : button.active ? theme.brightForeground
                 : button.quiet && !button.pointerHovered ? Qt.alpha(theme.secondaryForeground, 0.6)
                 : theme.foreground
        }
    }
}
