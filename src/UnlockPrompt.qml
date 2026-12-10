import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

FolioDialog {
    id: prompt

    property string volume: ""
    property string identity: ""
    property string volumeKey: ""
    property string driveName: ""
    property var onAccepted: null
    property var onCancelled: null
    // 0 = forget immediately, 1 = remember until logout
    property int rememberMode: 1

    title: qsTr("Unlock")
    cardWidth: 560
    spacing: 18
    visible: volume.length > 0

    function open(volumePath, id, key, name, accepted, cancelled) {
        volume = volumePath
        identity = id || ""
        volumeKey = key || ""
        driveName = name || ""
        onAccepted = accepted || null
        onCancelled = cancelled || null
        rememberMode = 1
        password.text = ""
        password.forceActiveFocus()
    }

    function closePrompt() {
        const cb = onCancelled
        volume = ""
        password.text = ""
        onAccepted = null
        onCancelled = null
        if (cb)
            cb()
    }

    function submit() {
        if (volume.length === 0)
            return
        const v = volume
        const id = identity
        const key = volumeKey
        const pass = password.text
        const mode = rememberMode
        const cb = onAccepted
        volume = ""
        password.text = ""
        onAccepted = null
        onCancelled = null
        if (cb)
            cb()
        places.unlockAndMount(v, id, key, pass, mode)
    }

    Shortcut { sequence: "Escape"; enabled: prompt.visible; context: Qt.WindowShortcut; onActivated: prompt.closePrompt() }

    // While the dialog is open, Enter/Return confirms (unless Cancel is focused).
    Keys.onPressed: (event) => {
        if (!prompt.visible)
            return
        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
            if (cancelButton.activeFocus)
                prompt.closePrompt()
            else
                prompt.submit()
            event.accepted = true
        }
    }

    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: prompt.driveName.length > 0
              ? qsTr("Enter the passphrase to unlock %1.").arg(prompt.driveName)
              : qsTr("Enter the passphrase to unlock this drive.")
        color: theme.foreground
        wrapMode: Text.Wrap
    }

    PlainField {
        id: password
        Layout.fillWidth: true
        placeholderText: qsTr("Passphrase")
        echoMode: TextInput.Password
        onAccepted: prompt.submit()
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: 6

        FolioText {
            text: qsTr("Passphrase")
            color: theme.secondaryForeground
            size: 11
            font.letterSpacing: 0.6
            font.capitalization: Font.AllUppercase
        }

        ButtonGroup { id: rememberGroup }

        RadioButton {
            id: forgetRadio
            ButtonGroup.group: rememberGroup
            checked: prompt.rememberMode === 0
            onToggled: if (checked) prompt.rememberMode = 0
            focusPolicy: Qt.StrongFocus
            text: qsTr("Forget passphrase immediately")
            Keys.onReturnPressed: prompt.submit()
            Keys.onEnterPressed: prompt.submit()
        }
        RadioButton {
            id: sessionRadio
            ButtonGroup.group: rememberGroup
            checked: prompt.rememberMode === 1
            onToggled: if (checked) prompt.rememberMode = 1
            focusPolicy: Qt.StrongFocus
            text: qsTr("Remember passphrase until you logout")
            Keys.onReturnPressed: prompt.submit()
            Keys.onEnterPressed: prompt.submit()
        }

    }

    actions: [
        PlainButton {
            id: cancelButton
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Cancel")
            onClicked: prompt.closePrompt()
        },
        PlainButton {
            id: unlockButton
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Unlock")
            primary: true
            onClicked: prompt.submit()
        }
    ]
}
