import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Asks what to do when a name is already taken where files are going,
// before anything is copied or moved: replace what's there (it goes to the
// trash, so undo can bring it back), merge a folder into the folder, skip
// it, or keep both, the new one under a "(copy)" name. Keep Both is the
// default; Escape or a click outside cancels the whole operation.
FolioDialog {
    id: dialog

    readonly property var clash: fileOps.clash
    readonly property bool merge: clash.merge === true
    readonly property bool canTrash: clash.canTrash !== false
    readonly property int others: clash.others || 0

    title: qsTr("“%1” already exists in %2.").arg(clash.name || "").arg(clash.folder || "")
    visible: !!clash.name
    onScrimClicked: fileOps.dropClash()
    // Each clash starts on Keep Both; "for the others" is asked afresh for
    // each operation.
    function reset() {
        forAll.checked = false
        if (visible)
            keepBoth.forceActiveFocus()
    }

    onClashChanged: if (visible && clash.name) keepBoth.forceActiveFocus()
    onVisibleChanged: reset()
    // Defensive: focus even if loaded already visible (no false -> true transition).
    Component.onCompleted: if (visible) reset()

    function answer(choice) {
        fileOps.answerClash(choice, forAll.checked && others > 0)
    }

    Keys.onEscapePressed: fileOps.dropClash()

    FolioText {
        Layout.fillWidth: true
        text: dialog.canTrash
              ? (dialog.merge ? qsTr("Merging adds what's in this folder to the one there. What has the same name inside is replaced, and the replaced items go to the trash.")
                              : qsTr("Replacing moves the one there now to the trash."))
              : (dialog.merge ? qsTr("Merging adds what's in this folder to the one there. What has the same name inside is deleted permanently, as this drive has no trash.")
                              : qsTr("Replacing deletes the one there now permanently, as this drive has no trash."))
        color: theme.foreground
        wrapMode: Text.Wrap
    }

    FolioCheckBox {
        id: forAll
        visible: dialog.others > 0
        Layout.fillWidth: true
        text: qsTr("Do this for the other %Ln clashes", "", dialog.others)
    }

    actions: [
        PlainButton {
            id: replace
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.merge ? qsTr("Merge") : qsTr("Replace")
            onClicked: dialog.answer("replace")
            KeyNavigation.right: skip
        },
        PlainButton {
            id: skip
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Skip")
            onClicked: dialog.answer("skip")
            KeyNavigation.left: replace
            KeyNavigation.right: keepBoth
        },
        PlainButton {
            id: keepBoth
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Keep Both")
            primary: true
            onClicked: dialog.answer("both")
            KeyNavigation.left: skip
        }
    ]
}
