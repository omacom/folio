import QtQuick
import QtQuick.Controls

// A thin scroll bar that shows while scrolling or hovered (or when its
// policy keeps it on), and simply appears and disappears: no fading. Where
// the desktop turns overlay scrolling off, it stays up whenever there's more
// to scroll.
ScrollBar {
    id: bar
    padding: 2
    policy: theme.scrollBarsShown ? ScrollBar.AlwaysOn : ScrollBar.AsNeeded
    contentItem: Rectangle {
        implicitWidth: 4
        implicitHeight: 4
        radius: Math.min(2, theme.radius)
        color: Qt.alpha(theme.foreground, bar.pressed ? 0.5 : 0.28)
        visible: bar.size < 1 && (bar.policy === ScrollBar.AlwaysOn || bar.active || bar.hovered)
    }
    background: null
    // Material fades the bar in and out of its active state; drop that.
    transitions: []
}
