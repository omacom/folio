import QtQuick

// "Loading…" with a turning arc, for a folder that is slow to list (a cloud
// mount, a sleeping disk). It waits `delay` after `active` turns on, so a
// folder that lists at once never shows it.
Row {
    id: notice
    property bool active: false
    property int delay: 300
    property bool due: false
    visible: active && due
    spacing: 8
    onActiveChanged: if (!active) due = false

    Timer {
        running: notice.active
        interval: notice.delay
        onTriggered: notice.due = true
    }
    Spinner {
        anchors.verticalCenter: parent.verticalCenter
    }
    FolioText {
        anchors.verticalCenter: parent.verticalCenter
        text: qsTr("Loading…")
        color: theme.secondaryForeground
    }
}
