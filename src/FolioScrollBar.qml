import QtQuick
import QtQuick.Controls

// A thin scroll bar that shows while scrolling or hovered (or when its
// policy keeps it on), and simply appears and disappears: no fading.
ScrollBar {
    id: bar

    readonly property bool scrollable: size > 0 && size < 1
    readonly property bool expanded: hovered || pressed
    property bool scrolled: false

    z: 1
    interactive: true
    hoverEnabled: true
    visible: policy !== ScrollBar.AlwaysOff && scrollable
    padding: vertical ? 2 : 1
    minimumSize: Math.min(0.5, 24 / Math.max(1, vertical ? height : width))

    Timer {
        id: hideTimer
        interval: 800
        onTriggered: bar.scrolled = false
    }

    onPositionChanged: {
        if (visible) {
            scrolled = true
            hideTimer.restart()
        }
    }
    onVisibleChanged: {
        if (!visible) {
            hideTimer.stop()
            scrolled = false
        }
    }

    contentItem: Item {
        implicitWidth: bar.vertical ? 8 : 6
        implicitHeight: bar.vertical ? 8 : 6
        visible: bar.policy === ScrollBar.AlwaysOn || bar.active || bar.expanded || bar.scrolled

        Rectangle {
            x: bar.vertical ? (bar.mirrored ? 0 : parent.width - width) : 0
            y: bar.vertical ? 0 : parent.height - height
            width: bar.vertical ? (bar.expanded ? 6 : 4) : parent.width
            height: bar.vertical ? parent.height : (bar.expanded ? 6 : 4)
            radius: Math.min((bar.vertical ? width : height) / 2, theme.radius)
            color: Qt.alpha(theme.foreground, bar.pressed ? 0.5 : bar.hovered ? 0.38 : 0.28)
        }
    }
    background: null
    // Material fades the bar in and out of its active state; drop that.
    transitions: []
}
