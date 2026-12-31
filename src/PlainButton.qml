import QtQuick
import QtQuick.Controls

// A dialog button: the accent when it's the main choice, red when it
// erases something, quiet otherwise. No ripple, no animation.
AbstractButton {
    id: button
    property bool primary: false
    property bool destructive: false
    readonly property bool filled: primary || destructive
    readonly property color fill: destructive ? theme.red : theme.accent

    leftPadding: 16
    rightPadding: 16
    implicitWidth: Math.max(88, Math.ceil(implicitContentWidth) + leftPadding + rightPadding)
    implicitHeight: Math.max(Math.round(36 * theme.textScale), Math.ceil(implicitContentHeight) + 12)
    hoverEnabled: true
    Accessible.name: text
    // Tab reaches it, a click doesn't take the keyboard: clicking acts, and
    // leaves the keyboard where it was.
    focusPolicy: Qt.TabFocus
    // Return and Enter press it as Space does, and a button that has the
    // keyboard keeps these keys from the window's shortcuts (Space previews).
    // Keypad Enter carries a keypad flag even when no modifier is held.
    function plainKey(event) { return event.modifiers === Qt.NoModifier || event.modifiers === Qt.KeypadModifier }
    function pressEnter(event) {
        event.accepted = plainKey(event)
        if (event.accepted)
            clicked()
    }
    Keys.onShortcutOverride: (event) => event.accepted = plainKey(event)
                                                         && [Qt.Key_Space, Qt.Key_Return, Qt.Key_Enter].includes(event.key)
    Keys.onReturnPressed: (event) => pressEnter(event)
    Keys.onEnterPressed: (event) => pressEnter(event)

    background: Rectangle {
        radius: Math.min(4, theme.radius)
        color: button.filled ? (button.hovered ? Qt.lighter(button.fill, 1.08) : button.fill)
             : button.hovered ? Qt.alpha(theme.foreground, 0.10)
             : Qt.alpha(theme.foreground, 0.05)

        // A ring around the button that has the keyboard, however it got
        // there (Tab, or a dialog opening on it). It sits clear of the
        // button, so it shows on a fill of the accent too.
        Rectangle {
            visible: button.activeFocus
            anchors.fill: parent
            anchors.margins: -3
            radius: parent.radius + 3
            color: "transparent"
            border.width: 2
            border.color: button.destructive ? theme.red : theme.accent
        }
    }
    contentItem: FolioText {
        id: label
        text: button.text
        color: button.destructive ? theme.background : button.primary ? theme.accentForeground : theme.foreground
        font.weight: button.filled ? Font.DemiBold : Font.Normal
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
    }
}
