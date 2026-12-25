import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// What a file chooser's window adds to a Folio window, along the bottom:
// the name to save under, Cancel, and the button that answers. (The app's
// filters are at the foot of the sidebar, with the other ways of showing
// the files.)
// The answer comes from the pane used last, with what's selected there;
// Return on a file or a double click answers with it, and so does
// Ctrl+Return from anywhere. It lies over the whole window, so that asking
// before replacing a file covers it.
Item {
    id: root

    required property var pane
    readonly property int barHeight: bar.height
    readonly property var host: ApplicationWindow.window
    readonly property bool naming: chooser.mode === "save"
    // Keys go to the name or the Replace prompt, not the window's shortcuts.
    readonly property bool asking: confirm.visible
    readonly property bool typing: nameField.activeFocus || asking
    // Whether the window's Tab has stopped here.
    readonly property bool hasKeyboard: nameField.activeFocus || cancelButton.activeFocus || answerButton.activeFocus
    // Something else in the window is asking a question: the bar waits
    // for it, rather than answering the app from under it.
    readonly property bool waiting: asking || (!!pane && pane.asking) || (!!host && host.helpVisible)
    // The selection, or (outside directory mode) the item under the cursor.
    function picked() {
        if (!pane || pane.loadedPath !== pane.paneBackend.folder.path)
            return []
        return chooser.mode === "directory" ? pane.paneBackend.folder.selectedPaths() : pane.selectedPaths()
    }

    function answer(items) {
        const backend = pane.paneBackend
        // Wait until the new folder's rows have loaded before confirming a
        // directory choice, rather than misreading stale rows as empty.
        if (chooser.mode === "directory" && pane.loadedPath !== backend.folder.path)
            return
        // The app asking couldn't read or write there: the folder is
        // unlocked for this Folio alone. Looked at in what's picked, since
        // answer() leaves out what it can't see itself. One folder picked to
        // open is gone into.
        const refuse = () => backend.showMessage(qsTr("Another app can't use an unlocked folder. Copy what it needs out of it first."))
        const goingIn = items.length === 1 && pane.current.isDir && pane.current.path === items[0]
        const wanted = chooser.mode === "directory" ? (items.length > 0 ? items : [backend.path])
                     : chooser.mode === "saveFiles" ? [backend.path]
                     : chooser.mode === "open" && !goingIn ? items : []
        if (wanted.some(path => fileOps.leadsToUnlocked(path))) {
            refuse()
            return
        }
        // So with a name typed to save as, read the way answer() reads it: a
        // bare name exactly as typed. A folder's is gone into.
        const typed = nameField.text
        if (naming && typed.trim().length > 0) {
            const path = typed.includes("/") || typed.startsWith("~") ? backend.typedPath(typed) : backend.path + "/" + typed
            if (fileOps.leadsToUnlocked(path)) {
                const inside = fileOps.unlockedFolder(path)
                if (inside !== "") {
                    backend.navigate(inside)
                    nameField.text = ""
                } else {
                    refuse()
                }
                return
            }
        }
        const paths = chooser.answer(backend.path, items, nameField.text)
        if (paths.length === 0) {
            // Nothing to answer with yet: a folder typed as the name is gone
            // into, and a folder picked to open is opened.
            if (naming && nameField.text.trim().length > 0) {
                // Read the way answer() reads it: a bare name exactly as
                // typed, and only a path the way the path bar does.
                const name = nameField.text
                const here = backend.path + "/" + name
                if (!name.includes("/") && !name.startsWith("~")) {
                    if (chooser.folders([here]).length > 0) {
                        backend.navigate(here)
                        nameField.text = ""
                    }
                } else if (backend.goTyped(name)) {
                    nameField.text = ""
                }
            } else if (pane.current.isDir) {
                backend.open(pane.current.path)
            }
            return
        }
        // One already there may be a link to an item in such a folder.
        if (paths.some(path => fileOps.leadsToUnlocked(path))) {
            refuse()
            return
        }
        // The app names the files it saves, so a folder taking one of those
        // names here can't be asked about: the files go somewhere else.
        const folders = chooser.mode === "saveFiles" ? chooser.folders(paths) : []
        if (folders.length > 0) {
            backend.showMessage(qsTr("A folder here is already called %1.").arg(folders[0].slice(folders[0].lastIndexOf("/") + 1)))
            return
        }
        const there = chooser.mode.startsWith("save") ? chooser.existing(paths) : []
        if (there.length === 0) {
            chooser.accept(paths)
            return
        }
        const names = there.map(path => path.slice(path.lastIndexOf("/") + 1))
        confirm.ask(names.length === 1 ? qsTr("Replace %1?").arg(names[0]) : qsTr("Replace %Ln files?", "", names.length),
                    names.length === 1 ? qsTr("%1 already exists here.").arg(names[0])
                                       : qsTr("These already exist here: %1").arg(names.join(", ")),
                    qsTr("Replace"), () => chooser.accept(paths))
    }

    // Tab arrives at the name when saving, and at the answer otherwise.
    function focusKeyboard() {
        if (naming)
            focusName()
        else
            answerButton.forceActiveFocus(Qt.TabFocusReason)
    }

    function focusName() {
        nameField.forceActiveFocus()
        const dot = fileOps.extensionStart(nameField.text, false)
        nameField.select(0, dot > 0 ? dot : nameField.text.length)
    }

    // Saving starts in the name, once the window has given the files the
    // keyboard.
    Connections {
        target: root.host
        function onSettledChanged() { if (root.naming) Qt.callLater(root.focusName) }
    }
    Connections {
        target: chooser
        function onDone() { root.host.close() }
    }
    // A file opened in the pane: the answer, first of the selection when
    // it's part of one; or when saving, the name to save under.
    Connections {
        target: root.pane ? root.pane.paneBackend : null
        function onChosen(path) {
            if (root.naming) {
                nameField.text = path.slice(path.lastIndexOf("/") + 1)
                root.focusName()
            } else if (chooser.mode === "open") {
                const items = root.picked()
                root.answer(items.includes(path) ? [path].concat(items.filter(p => p !== path)) : [path])
            }
        }
    }
    Shortcut { sequences: ["Ctrl+Return", "Ctrl+Enter"]; enabled: !root.waiting; onActivated: root.answer(root.picked()) }

    Rectangle {
        id: bar
        anchors.bottom: parent.bottom
        width: parent.width
        // As tall as the bar across the top, with the buttons inset evenly
        // from the window's bottom and side edges.
        height: Math.max(Math.round(60 * theme.textScale), Math.ceil(barRow.implicitHeight) + 16)
        color: theme.background
        enabled: !root.waiting
        Rectangle { width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }

        RowLayout {
            id: barRow
            anchors.fill: parent
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            spacing: 10

            PlainField {
                id: nameField
                visible: root.naming
                Layout.fillWidth: true
                text: chooser.name
                placeholderText: qsTr("Name")
                onAccepted: root.answer(root.picked())
                // The field keeps the window's Tab from moving on while it
                // types, so it moves on itself.
                Keys.onTabPressed: root.host.moveKeyboard(1)
                Keys.onBacktabPressed: root.host.moveKeyboard(-1)
            }
            Item { visible: !root.naming; Layout.fillWidth: true }
            PlainButton {
                id: cancelButton
                text: qsTr("Cancel")
                onClicked: chooser.cancel()
            }
            PlainButton {
                id: answerButton
                primary: true
                text: chooser.acceptLabel || (chooser.mode.startsWith("save") ? qsTr("Save")
                                            : chooser.mode === "directory" ? qsTr("Choose") : qsTr("Open"))
                onClicked: root.answer(root.picked())
            }
        }
    }

    ConfirmDialog {
        id: confirm
        anchors.fill: parent
        onVisibleChanged: if (!visible && root.pane) root.pane.focusView()
    }
}
