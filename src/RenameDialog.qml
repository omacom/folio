import QtQuick
import QtQuick.Layouts

// Renaming (F2), and naming a new folder (Ctrl+Shift+N): the name with
// everything but its extension selected (or the whole suggested name for a
// new folder), so typing replaces it right away. Enter renames or creates,
// arrow keys confirm and step to the adjacent item while renaming, Escape
// leaves disk and undo history untouched; a clash with an existing name is
// said here, never overwritten.
FolioDialog {
    id: dialog

    property var item: null
    property string folder: ""
    property string problem: ""
    property var stepHandler: null
    readonly property bool creating: folder.length > 0

    title: creating ? qsTr("New Folder") : qsTr("Rename")
    visible: item !== null || creating
    onScrimClicked: close()

    function open(target) {
        problem = ""
        folder = ""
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
        if (stepHandler && stepHandler.close)
            stepHandler.close()
        stepHandler = null
        problem = ""
        item = null
        folder = where
        field.text = fileOps.suggestNewFolderName(where)
        field.forceActiveFocus()
        field.selectAll()
    }
    function close() {
        if (stepHandler && stepHandler.close)
            stepHandler.close()
        stepHandler = null
        item = null
        folder = ""
        problem = ""
    }
    function submit() {
        problem = creating ? fileOps.createFolder(folder, field.text)
                           : fileOps.rename(item.path, field.text)
        if (problem.length > 0)
            return
        close()
    }
    function step(key) {
        problem = fileOps.rename(item.path, field.text)
        if (problem.length > 0)
            return
        const next = stepHandler ? stepHandler.next(key) : null
        if (!next) {
            close()
            return
        }
        open(next)
    }

    // On the dialog, not the field, so Escape still cancels after Tab has
    // moved the keyboard to a button.
    Keys.onEscapePressed: dialog.close()

    PlainField {
        id: field
        Layout.fillWidth: true
        onAccepted: dialog.submit()
        Keys.onPressed: (event) => {
            if (dialog.creating || !dialog.item || !dialog.stepHandler)
                return
            if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier | Qt.ShiftModifier))
                return
            const vertical = event.key === Qt.Key_Up || event.key === Qt.Key_Down
            const horizontal = dialog.stepHandler.horizontal
                && (event.key === Qt.Key_Left || event.key === Qt.Key_Right)
            if (!vertical && !horizontal)
                return
            event.accepted = true
            dialog.step(event.key)
        }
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
