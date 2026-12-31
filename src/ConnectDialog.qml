import QtQuick
import QtQuick.Layouts

// Add Server… (Connect to Server): what kind of server, its name or address, the
// folder on it, the user and a name for the sidebar, so nobody has to
// know to type smb:// into the path bar. A whole address pasted into the
// server field fills the rest in. Connecting mounts it through GVfs, which
// asks for a password when it needs one, and keeps it in the sidebar once
// it's mounted. From a kept server's Edit…, the same fields change it.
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
        if (!editing) {
            backend.connectTo(made.address, name)
        } else if (moved) {
            // Let go of first, while its row still says where it's mounted,
            // so every pane on it leaves; then changed, and connected to:
            // the same share as another user would otherwise open the old
            // mount on its way out. Moved to another server, the old one's
            // password is forgotten, as Remove would; on the same one it
            // still signs in.
            const old = editing.address
            const pane = backend
            const store = places
            const then = () => {
                store.editServer(old, made.address, name)
                pane.connectTo(made.address, name)
            }
            if (!store.sameSignIn(old, made.address))
                store.forgetServerPassword(old, then)
            else
                store.disconnectServer(old, then)
        } else {
            places.editServer(editing.address, made.address, name)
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
