import QtQuick

Rectangle {
    id: divider
    required property real targetWidth
    readonly property bool dragging: grip.pressed
    signal resizeRequested(int newWidth)

    implicitWidth: 1
    color: Qt.alpha(theme.foreground, 0.1)
    z: 1

    MouseArea {
        id: grip
        anchors.centerIn: parent
        width: 11
        height: parent.height
        hoverEnabled: true
        cursorShape: Qt.SizeHorCursor
        preventStealing: true
        property real pressX
        property real initialWidth
        onPressed: mouse => {
            pressX = mapToItem(null, mouse.x, mouse.y).x
            initialWidth = divider.targetWidth
        }
        onPositionChanged: mouse => {
            if (!pressed) return
            const dx = mapToItem(null, mouse.x, mouse.y).x - pressX
            divider.resizeRequested(Math.round(initialWidth + (divider.LayoutMirroring.enabled ? -dx : dx)))
        }
    }
}
