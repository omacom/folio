import QtQuick
import QtQuick.Layouts

// Escape or a click outside cancels. Enter normally confirms, but when
// erasing a drive or deleting on a drive without trash, Cancel starts
// focused and the destructive button is red.
FolioDialog {
    id: dialog

    property string message
    property string action
    property var onConfirm: null
    property bool erasing: false

    cardWidth: 480
    edge: theme.red
    visible: false
    onScrimClicked: close()

    function ask(heading, body, button, confirm, erases) {
        title = heading
        message = body
        action = button
        onConfirm = confirm
        erasing = erases === true
        visible = true
        if (erasing)
            cancelButton.forceActiveFocus()
        else
            confirmButton.forceActiveFocus()
    }
    function close() { visible = false; onConfirm = null }
    function accept() {
        const run = onConfirm
        close()
        if (run)
            run()
    }

    Keys.onEscapePressed: dialog.close()

    // Aligned explicitly, so that it's mirrored: a message that starts with
    // a file name would otherwise follow the name's script.
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: dialog.message
        color: theme.foreground
        wrapMode: Text.Wrap
    }
    actions: [
        PlainButton {
            id: cancelButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        },
        PlainButton {
            id: confirmButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.action
            primary: !dialog.erasing
            destructive: dialog.erasing
            onClicked: dialog.accept()
        }
    ]
}
