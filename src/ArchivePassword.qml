import QtQuick
import QtQuick.Layouts

// Asks for the password of an archive that can't be extracted without it,
// again when the one given didn't open it. Escape, Cancel or a click
// outside stops the extraction; nothing is kept of what was typed.
FolioDialog {
    id: dialog

    readonly property var locked: fileOps.lockedArchive

    title: qsTr("“%1” is protected by a password.").arg(locked.name || "")
    visible: !!locked.name
    onScrimClicked: fileOps.cancel()
    Keys.onEscapePressed: fileOps.cancel()

    function reset() {
        password.text = ""
        if (visible)
            password.forceActiveFocus()
    }

    onVisibleChanged: reset()
    // Defensive: focus even if loaded already visible (no false -> true transition).
    Component.onCompleted: if (visible) reset()

    function submit() {
        if (password.text.length > 0)
            fileOps.answerPassword(password.text)
    }

    FolioText {
        visible: dialog.locked.wrong === true
        Layout.fillWidth: true
        text: qsTr("That password is wrong, or the archive is damaged.")
        color: theme.foreground
        wrapMode: Text.Wrap
    }

    PlainField {
        id: password
        objectName: "archivePassword"
        Layout.fillWidth: true
        placeholderText: qsTr("Password")
        echoMode: TextInput.Password
        onAccepted: dialog.submit()
    }

    actions: [
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: fileOps.cancel()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Extract")
            primary: true
            enabled: password.text.length > 0
            onClicked: dialog.submit()
        }
    ]
}
