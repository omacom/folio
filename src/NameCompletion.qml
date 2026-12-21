import QtQuick
import QtQuick.Controls

// The matching names in the folder a file is being named in, listed over the
// field's edge. The field keeps the keyboard: its owner calls move() on Up
// and Down, pickCurrent() on Tab or Return while a row is highlighted, and
// applies the name picked here. The list never takes focus itself, and
// showing it never changes what's been typed.
Rectangle {
    id: root

    // Names to show, in order.
    property var names: []
    // The highlighted row, -1 while the list is only being shown.
    property int currentIndex: -1
    readonly property bool highlighted: visible && currentIndex >= 0 && currentIndex < names.length
    // Rows shown before the list scrolls.
    property int maxRows: 6
    readonly property int rowHeight: Math.round(34 * theme.textScale)
    readonly property int padding: 4

    signal picked(string name)

    visible: false
    implicitHeight: Math.min(names.length, maxRows) * rowHeight + padding * 2
    height: implicitHeight
    color: theme.darkBackground
    border.width: 1
    border.color: Qt.alpha(theme.foreground, 0.18)
    radius: Math.min(6, theme.radius)
    clip: true

    onNamesChanged: currentIndex = -1
    onVisibleChanged: if (!visible) currentIndex = -1

    // Moves the highlight one row, starting at the top or bottom when none is
    // highlighted yet, and keeps it in view.
    function move(by) {
        if (names.length === 0)
            return
        if (by > 0)
            currentIndex = currentIndex < 0 ? 0 : Math.min(names.length - 1, currentIndex + 1)
        else if (by < 0)
            currentIndex = currentIndex < 0 ? names.length - 1 : Math.max(0, currentIndex - 1)
        if (currentIndex >= 0)
            list.positionViewAtIndex(currentIndex, ListView.Contain)
    }
    function pickCurrent() {
        if (highlighted)
            pick(currentIndex)
    }
    function pick(index) {
        if (index < 0 || index >= names.length)
            return
        const name = names[index]
        currentIndex = -1
        picked(name)
    }

    ListView {
        id: list
        anchors.fill: parent
        anchors.topMargin: root.padding
        anchors.bottomMargin: root.padding
        clip: true
        model: root.names
        currentIndex: root.currentIndex
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        ScrollBar.vertical: FolioScrollBar { }
        delegate: Rectangle {
            required property var modelData
            required property int index
            width: list.width
            height: root.rowHeight
            radius: Math.min(4, theme.radius)
            color: index === root.currentIndex ? Qt.alpha(theme.accent, 0.18) : "transparent"
            FolioText {
                anchors.fill: parent
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                horizontalAlignment: Text.AlignLeft
                verticalAlignment: Text.AlignVCenter
                text: modelData
                color: index === root.currentIndex ? theme.brightForeground : theme.foreground
                elide: Text.ElideRight
            }
            MouseArea {
                anchors.fill: parent
                onClicked: root.pick(index)
            }
        }
    }
}
