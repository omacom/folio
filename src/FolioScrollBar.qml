import QtQuick
import QtQuick.Controls

// A thin scroll bar that shows while scrolling or hovered (or when its
// policy keeps it on), and simply appears and disappears: no fading.
ScrollBar {
    id: bar

    readonly property bool verticalBar: orientation === Qt.Vertical
    readonly property bool scrollable: size > 0 && size < 1
    readonly property bool expanded: hovered || pressed
    property bool scrolled: false

    z: 1
    interactive: true
    hoverEnabled: true
    visible: policy !== ScrollBar.AlwaysOff && scrollable
    padding: verticalBar ? 2 : 1
    minimumSize: Math.min(0.5, 24 / Math.max(1, verticalBar ? height : width))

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
        implicitWidth: bar.verticalBar ? 8 : 6
        implicitHeight: bar.verticalBar ? 8 : 6
        visible: bar.scrollable && (bar.policy === ScrollBar.AlwaysOn || bar.active || bar.hovered || bar.pressed || bar.scrolled)

        Rectangle {
            x: bar.verticalBar ? (bar.mirrored ? 0 : parent.width - width) : 0
            y: bar.verticalBar ? 0 : parent.height - height
            width: bar.verticalBar ? (bar.expanded ? 6 : 4) : parent.width
            height: bar.verticalBar ? parent.height : (bar.expanded ? 6 : 4)
            radius: Math.min((bar.verticalBar ? width : height) / 2, theme.radius)
            color: Qt.alpha(theme.foreground, bar.pressed ? 0.5 : bar.hovered ? 0.38 : 0.28)
        }
    }
    background: null
    // Material fades the bar in and out of its active state; drop that.
    transitions: []
}
