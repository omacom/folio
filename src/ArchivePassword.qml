import QtQuick
import QtQuick.Layouts

FolioDialog {
    id: prompt
    title: fileOps.passwordPrompt
    Keys.onEscapePressed: fileOps.cancel()

    PlainField {
        id: password
        Layout.fillWidth: true
        placeholderText: qsTr("Password")
        echoMode: TextInput.Password
        Component.onCompleted: forceActiveFocus()
        onAccepted: if (text.length) fileOps.answerPassword(text)
    }

    RowLayout {
        Layout.alignment: Qt.AlignRight
        spacing: 10
        PlainButton {
            text: qsTr("Cancel")
            onClicked: fileOps.cancel()
        }
        PlainButton {
            text: qsTr("Extract")
            primary: true
            enabled: password.text.length > 0
            onClicked: fileOps.answerPassword(password.text)
        }
    }
}
