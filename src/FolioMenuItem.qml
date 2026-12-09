import QtQuick
import QtQuick.Controls
import "Format.js" as Format

// A menu entry: its label, the key that does the same on the right, and for
// a submenu Folio's own arrow. Highlighted (by mouse or keyboard) it takes a
// tint of the accent; no ripple, no animation.
MenuItem {
    id: entry

    property string keys
    // Said while it's highlighted, by the pointer or the arrow keys, for an
    // entry that needs a word more than its label.
    property string tip
    FolioToolTip {
        visible: entry.tip.length > 0 && entry.highlighted
        text: entry.tip
    }
    // Hidden entries take no room, and the arrow keys pass over them: Menu
    // skips only entries that are disabled or out of the tab chain, so
    // Return would otherwise run one nobody can see.
    property bool shown: true

    // Hover is off by default here; with it, the pointer highlights an
    // entry and opens a submenu on its own, as menus elsewhere do. Paused
    // while stepping with the keyboard so scrolling a long menu doesn't
    // steal the highlight under a stationary pointer.
    hoverEnabled: !menu || !menu.ignoreHover
    visible: shown
    height: shown ? implicitHeight : 0
    activeFocusOnTab: shown
    implicitHeight: Math.max(32, Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
    leftPadding: 14
    rightPadding: 14

    background: Rectangle {
        implicitWidth: 220
        x: 4
        width: parent.width - 8
        radius: theme.controlRadius
        color: entry.highlighted && entry.enabled ? theme.selectedBackground : "transparent"
    }

    contentItem: Item {
        implicitWidth: label.implicitWidth + hint.implicitWidth + 40
        implicitHeight: label.implicitHeight
        FolioText {
            id: label
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            text: entry.text
            color: !entry.enabled ? theme.secondaryForeground
                 : entry.highlighted ? (theme.hasSelectedForeground ? theme.selectedForeground : theme.brightForeground)
                 : theme.foreground
        }
        FolioText {
            id: hint
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            visible: !entry.subMenu
            text: Format.keys(entry.keys)
            color: entry.highlighted && entry.enabled && theme.selectedFilled
                 ? Qt.alpha(theme.selectedForeground, 0.8) : theme.secondaryForeground
            size: 11
        }
    }

    // Placed by hand, so mirrored by hand: the arrow and the check go to the
    // left, and the arrow points where the submenu opens.
    arrow: Glyph {
        x: entry.mirrored ? 14 : entry.width - width - 14
        anchors.verticalCenter: parent.verticalCenter
        visible: !!entry.subMenu
        name: entry.mirrored ? "back" : "forward"
        size: 12
        color: !entry.enabled ? theme.secondaryForeground
             : entry.highlighted && theme.selectedFilled ? theme.selectedForeground : theme.foreground
    }
    indicator: Glyph {
        x: entry.mirrored ? 14 : entry.width - width - 14
        anchors.verticalCenter: parent.verticalCenter
        visible: entry.checked
        name: "check"
        size: 14
        color: entry.highlighted && entry.enabled && theme.selectedFilled ? theme.selectedForeground : theme.accent
    }
}
