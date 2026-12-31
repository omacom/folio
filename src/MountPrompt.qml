import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// GVfs's password request while connecting to another machine whose keys
// aren't set up, or its question about a server it can't vouch for (a key
// seen for the first time, a certificate that can't be verified), put to
// the user in the window. The wording comes from GVfs, already translated.
FolioDialog {
    id: prompt

    // GVfs's, or the kernel's for a Windows or Samba share mounted with it:
    // both ask the same way.
    readonly property var mounter: backend.kernelShares && backend.kernelShares.asking ? backend.kernelShares
                                                                                         : backend.mounter
    readonly property bool question: mounter.choices.length > 0

    title: question ? qsTr("Check the server") : qsTr("Sign in")
    cardWidth: 600
    spacing: 18
    visible: mounter.asking

    // Each request starts fresh, whichever way the last one closed
    // (Connect, Cancel, Escape or GVfs giving up), so a password typed for
    // one machine is never offered to the next, nor kept once it's closed.
    // Keeping the password is asked each time, never carried over from the
    // last one, so none is kept that wasn't meant to be.
    // A question takes the keyboard with none of its answers picked, so Tab
    // goes to them and nothing is answered by a stray Enter. A password
    // request starts at the user when there's none yet.
    function reset() {
        password.text = ""
        password.revealed = false
        if (visible && question) {
            forceActiveFocus()
        } else if (visible) {
            user.text = mounter.user
            domain.text = mounter.domain
            rememberBox.checked = false
            if (user.text.length === 0)
                user.forceActiveFocus()
            else
                password.forceActiveFocus()
        }
    }

    onVisibleChanged: reset()
    // Defensive: initialize even if loaded already visible (no false -> true transition).
    Component.onCompleted: if (visible) reset()

    function submit() {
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
        visible: !prompt.question
        Layout.fillWidth: true
        placeholderText: qsTr("User")
        label: qsTr("user")
        glyph: "user"
        onAccepted: (domain.visible ? domain : password).forceActiveFocus()
    }
    PlainField {
        id: domain
        visible: !prompt.question && prompt.mounter.needsDomain
        Layout.fillWidth: true
        placeholderText: qsTr("Domain or workgroup")
        label: qsTr("domain")
        glyph: "domain"
        onAccepted: password.forceActiveFocus()
    }
    PlainField {
        id: password
        visible: !prompt.question
        Layout.fillWidth: true
        placeholderText: qsTr("Password")
        label: qsTr("password")
        revealable: true
        echoMode: revealed ? TextInput.Normal : TextInput.Password
        onAccepted: prompt.submit()
    }

    FolioCheckBox {
        id: rememberBox
        visible: !prompt.question && prompt.mounter.canRemember
        Layout.fillWidth: true
        // GVfs's, kept in the keyring, or the kernel's, kept by the system: from
        // here, both mount the next time without asking.
        text: qsTr("Remember credentials (auto mounts on first access)")
    }
    // GVfs asking again, after the server turned the last answer down: said
    // above the buttons, ending where they end, in room kept for it so the
    // card doesn't grow when it shows.
    FolioText {
        objectName: "retrying"
        readonly property bool shown: !prompt.question && prompt.mounter.retrying === true
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignRight
        visible: !prompt.question
        opacity: shown ? 1 : 0
        text: qsTr("Wrong user name or password. Try again.")
        color: theme.red
        elide: Text.ElideRight
    }

    actions: [
        // A question's own answers, none of them the default: going ahead
        // with a server that couldn't be checked takes a deliberate click.
        Repeater {
            model: prompt.mounter.choices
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
            visible: !prompt.question
            width: Math.min(implicitWidth, prompt.actionsWidth)
            text: qsTr("Connect")
            primary: true
            onClicked: prompt.submit()
        }
    ]
}
