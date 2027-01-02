import QtQuick
import QtQuick.Layouts

// Choosing the username for an SFTP plugin item (such as a Tailnet machine):
// prefilled with any remembered username, all selected so typing replaces it.
// Leaving the field empty clears the saved username and falls back to the
// default SSH configuration.
FolioDialog {
    id: dialog

    property var item: null
    property string problem: ""

    title: item && item.name ? qsTr("Connect to %1").arg(item.name) : qsTr("Connect as")
    visible: item !== null
    onScrimClicked: close()

    function open(target) {
        problem = ""
        item = target
        field.text = target && target.path ? plugins.mountUser(target.path) : ""
        field.forceActiveFocus()
        field.selectAll()
    }
    function close() {
        item = null
        problem = ""
    }
    function submit() {
        if (!item || !item.path)
            return
        problem = backend.connectAs(item.path, field.text)
        if (problem.length > 0)
            return
        close()
    }

    Keys.onEscapePressed: dialog.close()

    PlainField {
        id: field
        Layout.fillWidth: true
        placeholderText: qsTr("User")
        onAccepted: dialog.submit()
    }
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
            text: qsTr("Connect")
            primary: true
            onClicked: dialog.submit()
        }
    ]
}
