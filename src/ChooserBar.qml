import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// What a file chooser's window adds to a Folio window, along the bottom:
// New Folder when saving or picking a folder, the name to save under,
// Cancel, and the button that answers. (The app's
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
    readonly property bool hasKeyboard: nameField.activeFocus || newFolderButton.activeFocus || cancelButton.activeFocus
                                        || answerButton.activeFocus
    // Saving, or picking a folder, the folder wanted may not exist yet. Only
    // in a real folder (not Recents, the trash or a plugin's view), as the
    // pane's own New Folder.
    readonly property bool makesFolders: chooser.mode !== "open"
    readonly property bool canMakeFolder: !!pane && pane.paneBackend.path.startsWith("/") && !pane.inTrash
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

    // New Folder sits before the name (or the answer, picking a folder), so
    // Shift+Tab from there reaches it, and Tab from it goes back.
    readonly property bool newFolderReachable: newFolderButton.visible && newFolderButton.enabled
    // Tab and Shift+Tab between New Folder and where the bar takes the
    // keyboard; false when the keyboard should leave the bar instead.
    function moveWithin(step) {
        if (step > 0 && newFolderButton.activeFocus) {
            focusKeyboard()
            return true
        }
        if (step < 0 && newFolderReachable && (nameField.activeFocus || (!naming && answerButton.activeFocus))) {
            newFolderButton.forceActiveFocus(Qt.BacktabFocusReason)
            return true
        }
        return false
    }

    // The pane's own New Folder, as its menu and Ctrl+Shift+N open it.
    function newFolder() {
        if (canMakeFolder)
            pane.openNewFolder(pane.paneBackend.path)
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
    // The files' shortcuts are off while the name is typed, but naming a
    // file and needing a folder for it go together.
    Shortcut {
        sequence: "Ctrl+Shift+N"
        enabled: root.makesFolders && root.canMakeFolder && root.hasKeyboard && !root.waiting
        onActivated: root.newFolder()
    }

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

            PlainButton {
                id: newFolderButton
                visible: root.makesFolders
                enabled: root.canMakeFolder
                text: qsTr("New Folder")
                onClicked: root.newFolder()
                // Wayland sends Shift+Tab as Backtab with no Shift, which the
                // window's Shift+Backtab doesn't take.
                Keys.onTabPressed: root.host.moveKeyboard(1)
                Keys.onBacktabPressed: root.host.moveKeyboard(-1)
            }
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
                // Picking a folder, the answer is where Tab lands in the bar.
                Keys.onBacktabPressed: (event) => {
                    if (root.naming)
                        event.accepted = false
                    else
                        root.host.moveKeyboard(-1)
                }
            }
        }
    }

    ConfirmDialog {
        id: confirm
        anchors.fill: parent
        onVisibleChanged: if (!visible && root.pane) root.pane.focusView()
    }
}
