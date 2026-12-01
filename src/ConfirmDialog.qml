import QtQuick
import QtQuick.Layouts

// Asks before something that can't be undone (emptying the trash, deleting
// for good). Enter confirms, Escape or a click outside cancels. Asked about
// erasing a whole drive, Enter cancels instead, and the button that erases
// it is red: that one only goes ahead when it's chosen.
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
            id: cancelButton
            width: Math.min(implicitWidth, actions.width)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        }
        PlainButton {
            id: confirmButton
            width: Math.min(implicitWidth, actions.width)
            text: dialog.action
            primary: !dialog.erasing
            destructive: dialog.erasing
            onClicked: dialog.accept()
        }
    }
}
