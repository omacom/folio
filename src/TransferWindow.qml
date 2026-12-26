import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// What a closed window still has under way: its own small window, as
// Windows and macOS show a copy, with its progress and Cancel. Closing it
// stops the work, as Cancel does.
ApplicationWindow {
    id: win
    objectName: "transferWindow"

    // The work's last failure, kept on screen once it's over.
    property string error: ""
    property real progress: -1
    property string work: ""
    property int queued: 0
    // Where the current rate is counted from, for the time left.
    property real since: 0
    property real from: -1
    property string remaining: ""
    // Later work keeps running after a failure; its error waits until it ends.
    readonly property bool active: work !== "" || queued > 0
    readonly property bool failed: !active && error !== ""

    onProgressChanged: {
        const now = Date.now()
        if (from < 0 || progress < from) {
            since = now
            from = progress
            remaining = ""
        } else if (now - since > 3000 && progress > from) {
            const seconds = (1 - progress) * (now - since) / (progress - from) / 1000
            remaining = seconds < 60 ? "~" + Math.ceil(seconds) + " s" : "~" + Math.ceil(seconds / 60) + " min"
        }
    }

    function stop() {
        if (fileOps) {
            fileOps.clearQueue()
            fileOps.cancel()
        }
    }

    // It opens at one fixed size, so it floats; once it's on screen the
    // limit goes, or maximizing would grow the frame around a surface that
    // can't follow.
    readonly property int compactWidth: Math.round(460 * theme.textScale)
    readonly property int compactHeight: Math.round(116 * theme.textScale)
    property bool placed: false
    width: compactWidth
    height: compactHeight
    minimumWidth: compactWidth
    minimumHeight: compactHeight
    maximumWidth: placed ? 16777215 : compactWidth
    maximumHeight: placed ? 16777215 : compactHeight
    Timer { interval: 300; running: true; onTriggered: win.placed = true }
    visible: true
    title: {
        translator.language
        return qsTr("Files")
    }
    color: theme.background
    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    onClosing: stop()

    Binding { target: win; property: "work"; value: fileOps ? fileOps.busy : ""; when: !!fileOps; restoreMode: Binding.RestoreNone }
    Binding { target: win; property: "progress"; value: fileOps ? fileOps.progress : -1; when: !!fileOps; restoreMode: Binding.RestoreNone }
    Binding { target: win; property: "queued"; value: fileOps && fileOps.queued ? fileOps.queued : 0; when: !!fileOps; restoreMode: Binding.RestoreNone }
    Connections {
        target: fileOps
        function onFailed(message) { win.error = message }
    }

    // As Finder's copy window: the file, what's being done, its bar with a
    // round stop button at the end, and how far it is underneath.
    RowLayout {
        // Maximized or tiled, it stays as small as it opens, in the middle.
        anchors.centerIn: parent
        width: Math.min(parent.width, Math.round(460 * theme.textScale)) - 32
        spacing: 14

        Glyph {
            name: "file"
            size: 36
            color: theme.secondaryForeground
        }
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2

            FolioText {
                Layout.fillWidth: true
                text: win.failed ? win.error : win.work
                color: win.failed ? theme.red : theme.brightForeground
                elide: Text.ElideMiddle
                maximumLineCount: 2
                wrapMode: Text.Wrap
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6
                ProgressBar {
                    Layout.fillWidth: true
                    opacity: win.failed ? 0 : 1
                    indeterminate: !win.failed && win.progress < 0
                    value: Math.max(0, win.progress)
                }
                IconButton {
                    glyph: "close"
                    glyphSize: 14
                    implicitWidth: Math.round(26 * theme.textScale)
                    implicitHeight: implicitWidth
                    text: win.failed ? qsTr("Dismiss") : qsTr("Cancel")
                    onClicked: win.close()
                    // Tab reaches it, and Space or Return presses it. It
                    // doesn't start focused, so a stray key stops nothing.
                    objectName: "stopButton"
                    focusPolicy: Qt.TabFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    Rectangle {
                        anchors.fill: parent
                        visible: parent.activeFocus
                        color: "transparent"
                        radius: Math.min(4, theme.radius)
                        border.width: 2
                        border.color: theme.accent
                    }
                }
            }
            FolioText {
                Layout.fillWidth: true
                size: 11
                color: theme.secondaryForeground
                text: win.failed || win.progress < 0 ? " "
                      : Math.floor(win.progress * 100) + "%" + (win.remaining ? " · " + win.remaining : "")
                        + (win.queued > 0 ? "  +" + win.queued : "")
            }
        }
    }
}
