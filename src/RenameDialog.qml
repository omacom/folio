import QtQuick
import QtQuick.Layouts

// Renaming (F2), and naming a new folder (Ctrl+Shift+N) or a new text file
// (F7): the name with everything but its extension selected (or the whole
// suggested name for a new folder), so typing replaces it right away. Enter renames or creates,
// Escape leaves disk and undo history untouched; a clash with an existing
// name is said here, never overwritten.
FolioDialog {
    id: dialog

    property var item: null
    property string folder: ""
    property string problem: ""
    // What's being made in `folder`: a folder, or an empty text file.
    property bool makingFile: false
    readonly property bool creating: folder.length > 0
    readonly property string createTitle: makingFile ? qsTr("New Text File") : qsTr("New Folder")

    title: creating ? createTitle : qsTr("Rename")
    visible: item !== null || creating
    onScrimClicked: close()

    function open(target) {
        problem = ""
        folder = ""
        makingFile = false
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
        makingFile = false
        folder = where
        field.text = fileOps.suggestNewFolderName(where)
        field.forceActiveFocus()
        field.selectAll()
    }
    // The name without its ".txt" is selected, so typing keeps it a text file.
    function openNewFile(where) {
        problem = ""
        item = null
        makingFile = true
        folder = where
        const name = fileOps.suggestNewFileName(where)
        field.text = name
        const dot = fileOps.extensionStart(name, false)
        field.forceActiveFocus()
        field.select(0, dot > 0 ? dot : name.length)
    }
    function close() {
        item = null
        folder = ""
        problem = ""
    }
    function submit() {
        problem = !creating ? fileOps.rename(item.path, field.text)
                : makingFile ? fileOps.createFile(folder, field.text)
                : fileOps.createFolder(folder, field.text)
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
            text: dialog.creating ? dialog.createTitle : qsTr("Rename")
            primary: true
            onClicked: dialog.submit()
        }
    ]
}
