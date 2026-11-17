import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtCore

// GVfs's password request while connecting to another machine whose keys
// aren't set up, or its question about a server it can't vouch for (a key
// seen for the first time, a certificate that can't be verified), put to
// the user in the window. The wording comes from GVfs, already translated.
// Or a host's shared folders (smb://nas), to pick the one to open.
FolioDialog {
    id: prompt

    readonly property var mounter: backend.mounter
    readonly property bool picking: mounter.picking
    readonly property bool question: mounter.choices.length > 0 && !picking
    property bool remember: false

    Settings {
        category: "connect"
        property alias rememberPassword: prompt.remember
    }

    title: picking ? qsTr("Shared folders") : question ? qsTr("Check the server") : qsTr("Sign in")
    cardWidth: 600
    spacing: 18
    visible: mounter.asking

    // Each request starts fresh, whichever way the last one closed
    // (Connect, Cancel, Escape or GVfs giving up), so a password typed for
    // one machine is never offered to the next, nor kept once it's closed.
    // A question takes the keyboard with none of its answers picked, so Tab
    // goes to them and nothing is answered by a stray Enter.
    function reset() {
        password.text = ""
        if (visible && (question || picking)) {
            forceActiveFocus()
        } else if (visible) {
            user.text = mounter.user
            domain.text = mounter.domain
            rememberBox.checked = prompt.remember
            password.forceActiveFocus()
        }
    }

    onVisibleChanged: reset()
    // Defensive: initialize even if loaded already visible (no false -> true transition).
    Component.onCompleted: if (visible) reset()

    function submit() {
        if (prompt.mounter.canRemember)
            prompt.remember = rememberBox.checked
        prompt.mounter.providePassword(user.text, password.text, domain.text, rememberBox.checked)
    }

    // A click outside the card does nothing: GVfs waits for an answer,
    // which only the buttons or Escape give.
    Shortcut { sequence: "Escape"; enabled: prompt.visible; context: Qt.WindowShortcut; onActivated: prompt.mounter.cancel() }

    // Aligned explicitly, so that it's mirrored: GVfs may word it in
    // another language than Folio's.
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: prompt.mounter.prompt
        color: theme.foreground
        wrapMode: Text.Wrap
    }

    PlainField {
        id: user
        visible: !prompt.question && !prompt.picking
        Layout.fillWidth: true
        placeholderText: qsTr("User")
    }
    PlainField {
        id: domain
        visible: !prompt.question && !prompt.picking && prompt.mounter.needsDomain
        Layout.fillWidth: true
        placeholderText: qsTr("Domain or workgroup")
        onAccepted: password.forceActiveFocus()
    }
    PlainField {
        id: password
        visible: !prompt.question && !prompt.picking
        Layout.fillWidth: true
        placeholderText: qsTr("Password")
        echoMode: TextInput.Password
        onAccepted: prompt.submit()
    }

    FolioCheckBox {
        id: rememberBox
        visible: !prompt.question && prompt.mounter.canRemember
        Layout.fillWidth: true
        text: qsTr("Remember the password in the keyring")
    }

    // A host can share many folders, so they wrap rather than run off the
    // card, which scrolls when they don't all fit.
    Flow {
        id: shares
        visible: prompt.picking
        Layout.fillWidth: true
        spacing: 10
        Repeater {
            model: prompt.picking ? prompt.mounter.choices : []
            PlainButton {
                required property string modelData
                required property int index
                width: Math.min(implicitWidth, shares.width)
                text: modelData
                onClicked: prompt.mounter.choose(index)
            }
        }
    }

    actions: [
        // A question's own answers, none of them the default: going ahead
        // with a server that couldn't be checked takes a deliberate click.
        Repeater {
            model: prompt.question ? prompt.mounter.choices : []
            PlainButton {
                required property string modelData
                required property int index
                width: Math.min(implicitWidth, prompt.actionsWidth)
                text: modelData
                onClicked: prompt.mounter.choose(index)
            }
        },
        PlainButton {
            visible: !prompt.question
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Cancel")
            onClicked: prompt.mounter.cancel()
        },
        PlainButton {
            visible: !prompt.question && prompt.mounter.guestAllowed
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Connect as Guest")
            onClicked: prompt.mounter.connectAsGuest()
        },
        PlainButton {
            visible: !prompt.question && !prompt.picking
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Connect")
            primary: true
            onClicked: prompt.submit()
        }
    ]
}
