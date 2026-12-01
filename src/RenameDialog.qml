import QtQuick
import QtQuick.Layouts

// Renaming (F2), and naming a newly created folder: the name with everything
// but its extension selected, so typing replaces the name and keeps the type.
// Enter renames, Escape leaves it alone (or removes a newly created folder);
// a clash with an existing name is said here, never overwritten.
FolioDialog {
    id: dialog

    property var item: null
    property string problem: ""

    title: qsTr("Rename")
    visible: item !== null
    onScrimClicked: cancel()

    function open(target) {
        problem = ""
        item = target
        // From the path: in search results the name is the path from where
        // the search started ("sub/x.txt").
        const name = target.path.slice(target.path.lastIndexOf("/") + 1)
        field.text = name
        const dot = fileOps.extensionStart(name, target.isDir)
        field.forceActiveFocus()
        field.select(0, dot > 0 ? dot : name.length)
    }
    function close() { item = null }
    function cancel() {
        if (item && item.created) {
            problem = fileOps.discardNewFolder(item.path)
            if (problem.length > 0)
                return
        }
        close()
    }
    function submit() {
        problem = fileOps.rename(item.path, field.text)
        if (problem.length > 0)
            return
        close()
    }

    // On the dialog, not the field, so Escape still cancels after Tab has
    // moved the keyboard to a button.
    Keys.onEscapePressed: dialog.cancel()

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
        textFormat: Text.PlainText
        color: theme.red
        wrapMode: Text.Wrap
    }
    Flow {
        id: actions
        Layout.fillWidth: true
        readonly property real singleLineWidth: {
            let total = 0, shown = 0
            for (let i = 0; i < children.length; ++i) {
                const child = children[i]
                if (child.visible && child.implicitWidth > 0) {
                    total += child.implicitWidth
                    shown++
                }
            }
            return shown > 0 ? total + (shown - 1) * spacing : 0
        }
        Layout.alignment: Qt.AlignRight
        Layout.maximumWidth: Math.ceil(singleLineWidth)
        spacing: 10
        PlainButton {
            width: Math.min(implicitWidth, actions.width)
            text: qsTr("Cancel")
            onClicked: dialog.cancel()
        }
        PlainButton {
            width: Math.min(implicitWidth, actions.width)
            text: qsTr("Rename")
            primary: true
            onClicked: dialog.submit()
        }
    }
}
