import QtQuick
import QtQuick.Controls

// A thin scroll bar that shows while scrolling or hovered (or when its
// policy keeps it on), and simply appears and disappears: no fading.
ScrollBar {
    id: bar
    padding: 2

    // KineticScroll moves contentY directly, so Flickable.moving/flicking
    // never turn on and Controls' ScrollBar.active stays false. Keep the bar
    // visible for a moment after any content change instead.
    property bool scrollPulse: false
    Timer {
        id: hideTimer
        interval: 700
        onTriggered: bar.scrollPulse = false
    }
    Connections {
        target: bar.parent
        function onContentYChanged() {
            if (bar.orientation === Qt.Vertical) {
                bar.scrollPulse = true
                hideTimer.restart()
            }
        }
        function onContentXChanged() {
            if (bar.orientation === Qt.Horizontal) {
                bar.scrollPulse = true
                hideTimer.restart()
            }
        }
    }

    contentItem: Rectangle {
        implicitWidth: 4
        implicitHeight: 4
        radius: Math.min(2, theme.radius)
        color: Qt.alpha(theme.foreground, bar.pressed ? 0.5 : 0.28)
        visible: bar.size < 1 && (bar.policy === ScrollBar.AlwaysOn || bar.active || bar.hovered || bar.scrollPulse)
    }
    background: null
    // Material fades the bar in and out of its active state; drop that.
    transitions: []
}
