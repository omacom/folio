import QtQuick
import QtQuick.Layouts

// Add Server… (Connect to Server): what kind of server, its name or address, the
// folder on it, the user and a name for the sidebar, so nobody has to
// know to type smb:// into the path bar. A whole address pasted into the
// server field fills the rest in. Connecting mounts it through GVfs, which
// asks for a password when it needs one, and keeps it in the sidebar once
// it's mounted. From a kept server's Edit…, the same fields change it.
// A Windows or Samba share can be mounted with the kernel's SMB client
// instead (KernelShares), with a few options of its own.
FolioDialog {
    id: dialog

    property bool shown: false
    // The server being edited: its sidebar row, or null for a new one.
    property var editing: null
    property string kind: "smb"
    // The scheme of the address edited or pasted (davs, ftps), kept as it
    // was; empty for one made from the fields alone.
    property string scheme: ""
    property string problem: ""
    // Mounted with the kernel's SMB client, and how.
    property bool useKernel: false
    property string version: "3.1.1"
    readonly property var versions: [
        { id: "3.1.1", label: "SMB 3.1.1" },
        { id: "3.0", label: "SMB 3.0" },
        { id: "2.1", label: "SMB 2.1" },
        { id: "default", label: qsTr("Negotiated") }
    ]
    readonly property bool kernelShown: kind === "smb" && useKernel
    function kernelOptions() {
        if (!kernelShown)
            return ({})
        // Encryption and multichannel need SMB 3: not asked of 2.1.
        const three = version !== "2.1"
        // Left empty or out of range: as near as it can be, one by default.
        const channels = Math.min(16, Math.max(1, parseInt(channelsField.text, 10) || 1))
        return { version: version, seal: three && sealBox.checked, channels: three ? channels : 1,
                 hard: hardBox.checked }
    }
    // Kept options with what's left out filled in, to compare with the
    // dialog's own; none for a server GVfs mounts.
    function fullOptions(kernel) {
        if (!kernel || Object.keys(kernel).length === 0)
            return ({})
        return { version: kernel.version || "3.1.1", seal: kernel.seal === true, channels: kernel.channels || 1,
                 hard: kernel.hard === true }
    }
    readonly property var kinds: [
        { id: "smb", label: qsTr("Windows or Samba") },
        { id: "nfs", label: "NFS" },
        { id: "sftp", label: "SFTP" },
        { id: "dav", label: "WebDAV" },
        { id: "ftp", label: "FTP" }
    ]

    title: editing ? qsTr("Edit Server") : qsTr("Connect to Server")
    // Wide enough for the kinds of server side by side, in a monospaced
    // font too; a narrow window puts the last ones on a line of their own.
    cardWidth: 620
    spacing: 14
    visible: shown
    onScrimClicked: close()
    Keys.onEscapePressed: close()

    function open(server) {
        editing = server || null
        problem = ""
        const fields = editing ? backend.fieldsFromAddress(editing.address) : ({})
        kind = fields.kind || "smb"
        scheme = fields.scheme || ""
        host.text = fields.server || ""
        folder.text = fields.folder || ""
        user.text = fields.user || ""
        label.text = editing ? editing.name : ""
        const kernel = editing && editing.kernel ? editing.kernel : ({})
        useKernel = Object.keys(kernel).length > 0
        version = kernel.version || "3.1.1"
        sealBox.checked = kernel.seal === true
        channelsField.text = String(kernel.channels || 1)
        hardBox.checked = kernel.hard === true
        shown = true
        host.forceActiveFocus()
    }
    function close() {
        shown = false
        editing = null
        problem = ""
    }
    // Another kind of server is another server: what was typed for one
    // (a share, a user) means nothing to the next, so it starts empty.
    function choose(id) {
        if (id === kind)
            return
        kind = id
        scheme = ""
        problem = ""
        host.text = ""
        folder.text = ""
        user.text = ""
        label.text = ""
        host.forceActiveFocus()
    }
    // A whole address pasted in, or typed and left, sets every field from
    // it; not while it's being typed, when "sftp://m" would already be one.
    function takeAddress() {
        const text = host.text.trim()
        if (!text.includes("://") && !text.startsWith("\\\\"))
            return
        const fields = backend.fieldsFromAddress(text)
        if (!fields.kind)
            return
        kind = fields.kind
        scheme = fields.scheme
        host.text = fields.server
        folder.text = fields.folder
        if (fields.user)
            user.text = fields.user
    }
    function submit() {
        takeAddress()
        const made = backend.serverFromFields(kind, host.text, folder.text, user.text, scheme)
        if (made.problem) {
            problem = made.problem
            return
        }
        // A new address is another server: the old one is let go of and
        // the new one connected to, asking for its password as Connect
        // does. A new name alone is only saved.
        const moved = editing && backend.serverAddress(editing.address) !== made.address
        const name = label.text
        const kernel = kernelOptions()
        const kernelOn = Object.keys(kernel).length > 0
        const wasKernel = !!editing && !!editing.kernel && Object.keys(editing.kernel).length > 0
        // Mounted another way, or with other options, is mounted again.
        const remount = !!editing && JSON.stringify(fullOptions(editing.kernel)) !== JSON.stringify(kernel)
        if (!editing) {
            if (kernelOn)
                backend.connectKernel(made.address, kernel, name)
            else
                backend.connectTo(made.address, name)
        } else if (moved || remount) {
            // Let go of first, while its row still says where it's mounted
            // and how, so every pane on it leaves; then changed, and
            // connected to: the same share as another user would otherwise
            // open the old mount on its way out. A share the kernel mounted
            // is forgotten, so one kept with its password isn't mounted
            // from boot on as it was. GVfs's password is forgotten when the
            // kernel mounts it now, or it moved to another server, as Remove
            // would; on the same one it still signs in. Left as it was
            // when it can't be let go of (in use, say): connected again, its
            // old mount would open with the old options.
            const old = editing.address
            const pane = backend
            const store = places
            const then = done => {
                if (done === false)
                    return
                store.editServer(old, made.address, name, kernel)
                if (kernelOn)
                    pane.connectKernel(made.address, kernel, name)
                else
                    pane.connectTo(made.address, name)
            }
            if (wasKernel || kernelOn || !store.sameSignIn(old, made.address))
                store.forgetServerPassword(old, then)
            else
                store.disconnectServer(old, then)
        } else {
            places.editServer(editing.address, made.address, name, kernel)
        }
        close()
    }

    // The kinds of server, one picked.
    // On one line when they fit, stretched alike to the fields' width;
    // otherwise as wide as they need, the rest on the next line.
    Flow {
        id: kindRow
        objectName: "kindRow"
        Layout.fillWidth: true
        spacing: 6
        readonly property var needed: {
            let total = 0, shown = 0
            for (let i = 0; i < kindButtons.count; ++i) {
                const button = kindButtons.itemAt(i)
                if (button && button.visible) {
                    total += button.implicitWidth
                    shown += 1
                }
            }
            return { total: total + spacing * Math.max(0, shown - 1), shown: shown }
        }
        readonly property real extra: needed.shown > 1 && needed.total <= width
                                      ? Math.floor((width - needed.total) / needed.shown) : 0
        Repeater {
            id: kindButtons
            model: dialog.kinds
            PlainButton {
                required property var modelData
                width: implicitWidth + kindRow.extra
                objectName: "kind-" + modelData.id
                // Editing, it's that server: only its own kind shows.
                visible: !dialog.editing || dialog.kind === modelData.id
                text: modelData.label
                primary: dialog.kind === modelData.id
                onClicked: dialog.choose(modelData.id)
            }
        }
    }
    PlainField {
        id: host
        objectName: "server"
        Layout.fillWidth: true
        placeholderText: qsTr("Server, as in nas.local or 192.168.1.10")
        label: qsTr("server")
        glyph: "server"
        // Pasted (the paste itself goes on as usual), then read.
        Keys.onPressed: (event) => {
            if (event.matches(StandardKey.Paste))
                Qt.callLater(dialog.takeAddress)
        }
        onEditingFinished: dialog.takeAddress()
        onAccepted: dialog.submit()
    }
    PlainField {
        id: user
        objectName: "user"
        // NFS lets in machines, not users.
        visible: dialog.kind !== "nfs"
        Layout.fillWidth: true
        // Left empty, each kind does its own thing: Windows asks when it
        // connects, SSH goes as the local user, FTP as anonymous.
        placeholderText: dialog.kind === "smb" ? qsTr("User (asked when connecting, if empty)")
                       : dialog.kind === "sftp" ? qsTr("User (yours, if empty)")
                       : dialog.kind === "ftp" ? qsTr("User (anonymous, if empty)")
                       : qsTr("User (optional)")
        label: qsTr("user")
        glyph: "user"
        onAccepted: dialog.submit()
    }
    PlainField {
        id: folder
        objectName: "folder"
        Layout.fillWidth: true
        placeholderText: dialog.kind === "smb" ? qsTr("Shared folder")
                       : dialog.kind === "nfs" ? qsTr("Exported folder, as in /srv/share")
                       : qsTr("Folder (optional)")
        label: dialog.kind === "smb" ? qsTr("shared folder") : dialog.kind === "nfs" ? qsTr("exported folder") : qsTr("folder")
        glyph: "folder"
        onAccepted: dialog.submit()
    }
    PlainField {
        id: label
        objectName: "label"
        Layout.fillWidth: true
        placeholderText: qsTr("Name in the sidebar (optional)")
        label: qsTr("name")
        glyph: "tag"
        onAccepted: dialog.submit()
    }
    // The kernel's SMB client: quicker, above all over a VPN, and a real
    // folder every program sees; mounted for whoever is at the machine, as
    // a USB drive is, without the system's password.
    FolioCheckBox {
        id: kernelBox
        objectName: "useKernel"
        visible: dialog.kind === "smb"
        Layout.fillWidth: true
        checked: dialog.useKernel
        onToggled: dialog.useKernel = checked
        text: qsTr("Mount with the kernel's SMB client (faster)")
    }
    Flow {
        id: versionRow
        visible: dialog.kernelShown
        Layout.fillWidth: true
        spacing: 6
        Repeater {
            model: dialog.versions
            PlainButton {
                required property var modelData
                objectName: "version-" + modelData.id
                text: modelData.label
                primary: dialog.version === modelData.id
                onClicked: dialog.version = modelData.id
            }
        }
    }
    FolioCheckBox {
        id: sealBox
        objectName: "seal"
        visible: dialog.kernelShown
        enabled: dialog.version !== "2.1"
        Layout.fillWidth: true
        text: qsTr("Encrypt the traffic")
    }
    // Multichannel: more than one connection to the server at once, over
    // several network cards, or over one when the server offers it.
    PlainField {
        id: channelsField
        objectName: "channels"
        visible: dialog.kernelShown
        enabled: dialog.version !== "2.1"
        Layout.fillWidth: true
        text: "1"
        // 1 to 16, key by key: IntValidator would let 20 be typed, to be
        // cut to 16 behind the user's back.
        validator: RegularExpressionValidator { regularExpression: /[1-9]|1[0-6]/ }
        inputMethodHints: Qt.ImhDigitsOnly
        placeholderText: qsTr("Connections at once (multichannel), 1 to 16")
        label: qsTr("connections at once")
        onAccepted: dialog.submit()
    }
    FolioCheckBox {
        id: hardBox
        objectName: "hard"
        visible: dialog.kernelShown
        Layout.fillWidth: true
        text: qsTr("Wait for the server when it goes away, rather than failing")
    }
    // Aligned explicitly, so that it's mirrored: a problem that starts with
    // a server's name would otherwise follow the name's script.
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
            objectName: "connect"
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.editing ? qsTr("Save") : qsTr("Connect")
            primary: true
            onClicked: dialog.submit()
        }
    ]
}
