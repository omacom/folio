import QtQuick
import QtQuick.Layouts

// Renaming (F2, or a pinned bookmark's label), and naming a new folder
// (Ctrl+Shift+N): the name with everything but its extension selected (or the
// whole label or suggested name for a pin or new folder), so typing replaces
// it right away. Enter renames or creates, Escape leaves disk, bookmarks and
// undo history untouched; a clash or save problem is said here, never
// overwriting.
FolioDialog {
    id: dialog

    property var item: null
    property string folder: ""
    property string pinPath: ""
    property string problem: ""
    readonly property bool creating: folder.length > 0
    readonly property bool renamingPin: pinPath.length > 0

    title: creating ? qsTr("New Folder") : qsTr("Rename")
    visible: item !== null || creating || renamingPin
    onScrimClicked: close()

    function open(target) {
        problem = ""
        folder = ""
        pinPath = ""
        item = target
        // From the path: in search results the name is the path from where
        // the search started ("sub/x.txt").
        const name = target.path.slice(target.path.lastIndexOf("/") + 1)
        field.text = name
        const dot = fileOps.extensionStart(name, target.isDir)
        field.forceActiveFocus()
        field.select(0, dot > 0 ? dot : name.length)
    }
    function openNewFolder(where) {
        problem = ""
        item = null
        pinPath = ""
        folder = where
        field.text = fileOps.suggestNewFolderName(where)
        field.forceActiveFocus()
        field.selectAll()
    }
    function openPin(path, name) {
        if (!path)
            return
        problem = ""
        item = null
        folder = ""
        pinPath = path
        const trimmed = path.length > 1 ? path.replace(/\/+$/, "") : path
        const fallback = trimmed.slice(trimmed.lastIndexOf("/") + 1) || trimmed
        field.text = name && name.length > 0 ? name : fallback
        field.forceActiveFocus()
        field.selectAll()
    }
    function close() {
        item = null
        folder = ""
        pinPath = ""
        problem = ""
    }
    function submit() {
        problem = creating    ? fileOps.createFolder(folder, field.text)
                : renamingPin ? places.renamePin(pinPath, field.text)
                              : fileOps.rename(item.path, field.text)
        if (problem.length > 0)
            return
        close()
    }

    // On the dialog, not the field, so Escape still cancels after Tab has
    // moved the keyboard to a button.
    Keys.onEscapePressed: dialog.close()

    PlainField {
        id: field
        Layout.fillWidth: true
        onAccepted: dialog.submit()
    }
    // Aligned explicitly, so that it's mirrored: a problem that starts with
    // a file name would otherwise follow the name's script.
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.problem.length > 0
        text: dialog.problem
        color: theme.red
        wrapMode: Text.Wrap
    }
    actions: [
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.creating ? qsTr("New Folder") : qsTr("Rename")
            primary: true
            onClicked: dialog.submit()
        }
    ]
}
