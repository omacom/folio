import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Other Application… from an item's Open With menu: any app installed that
// takes a file or a folder, not only those that say they can open its type.
// The type's own apps come first, the default on top. Typing also finds
// programs without desktop entries. Enter opens the picked one.
FolioDialog {
    id: dialog

    // The file to open, and its type when the menu knew it.
    property string path: ""
    // {id, name, isDefault}, the type's apps first, then the rest by name.
    property var apps: []
    property int current: 0
    readonly property int rowHeight: Math.round(34 * theme.textScale)
    readonly property var shown: {
        const input = field.text.trim()
        const q = input.toLocaleLowerCase()
        if (!q)
            return apps.filter(app => !app.searchOnly)
        const matches = apps.filter(app => app.name.toLocaleLowerCase().includes(q)
                                 || (app.executable || "").toLocaleLowerCase().includes(q)
                                 || (app.aliases || []).some(alias => alias.toLocaleLowerCase().includes(q)))
        const program = fileOps.applicationPath(input)
        if (program)
            matches.unshift({ name: program, program: program })
        return matches
    }
    readonly property var picked: current >= 0 && current < shown.length ? shown[current] : null

    title: qsTr("Open With")
    visible: path.length > 0
    onScrimClicked: close()

    function open(target, knownMime) {
        path = target
        apps = fileOps.allApps(target, knownMime || "")
        field.text = ""
        current = 0
        field.forceActiveFocus()
    }
    function close() { path = "" }
    // The keys step the list without leaving the field, so typing narrows it
    // as the cursor moves. Not `step`, which FolioDialog keeps for Tab.
    function moveSelection(by) {
        if (shown.length === 0)
            return
        current = Math.max(0, Math.min(shown.length - 1, current + by))
    }
    function choose() {
        if (!picked)
            return
        const target = path
        const app = picked
        close()
        if (app.program)
            fileOps.openWithProgram(target, app.program)
        else
            fileOps.openWith(target, app.id)
    }

    Keys.onEscapePressed: dialog.close()

    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: dialog.path.slice(dialog.path.lastIndexOf("/") + 1)
        color: theme.secondaryForeground
        elide: Text.ElideRight
    }
    PlainField {
        id: field
        Layout.fillWidth: true
        placeholderText: qsTr("Search applications")
        // A query that leaves fewer apps than the cursor was on picks the first.
        onTextChanged: dialog.current = 0
        onAccepted: dialog.choose()
        Keys.onDownPressed: dialog.moveSelection(1)
        Keys.onUpPressed: dialog.moveSelection(-1)
    }
    ListView {
        id: list
        Layout.fillWidth: true
        Layout.preferredHeight: Math.min(5, dialog.shown.length) * dialog.rowHeight
        visible: dialog.shown.length > 0
        clip: true
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        model: dialog.shown
        currentIndex: dialog.current
        ScrollBar.vertical: FolioScrollBar { }
        delegate: Rectangle {
            required property var modelData
            required property int index
            width: list.width
            height: dialog.rowHeight
            radius: Math.min(4, theme.radius)
            color: index === dialog.current ? Qt.alpha(theme.accent, 0.18) : "transparent"
            FolioText {
                anchors.fill: parent
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                horizontalAlignment: Text.AlignLeft
                verticalAlignment: Text.AlignVCenter
                text: modelData.isDefault ? qsTr("%1 (default)").arg(modelData.name) : modelData.name
                color: index === dialog.current ? theme.brightForeground : theme.foreground
                elide: modelData.program ? Text.ElideMiddle : Text.ElideRight
            }
            // A click picks without taking the keyboard from the field, so
            // typing still narrows the list; a double click opens at once.
            MouseArea {
                anchors.fill: parent
                onClicked: {
                    dialog.current = index
                    field.forceActiveFocus()
                }
                onDoubleClicked: {
                    dialog.current = index
                    dialog.choose()
                }
            }
        }
    }
    FolioText {
        Layout.fillWidth: true
        visible: dialog.shown.length === 0
        text: qsTr("No applications found.")
        color: theme.secondaryForeground
        horizontalAlignment: Text.AlignHCenter
    }
    actions: [
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Open")
            primary: true
            enabled: dialog.picked !== null
            opacity: enabled ? 1 : 0.45
            onClicked: dialog.choose()
        }
    ]
}
