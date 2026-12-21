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
    // Existing names in the folder shown that match the name being typed,
    // the folder they were read from, the request asking for them, the
    // generation whose answer drops an old highlight, whether a folder
    // reload still needs a fresh read, and whether Escape hid them until
    // the next edit.
    property var suggestions: []
    property string suggestionsFolder: ""
    property int suggestionRequest: 0
    property int suggestionGeneration: 0
    // True while the next names are being read: the old list stays up but
    // its rows can't be highlighted or picked until the answer replaces it.
    property bool suggestionsPending: false
    property bool folderRefreshPending: false
    property bool suggestionsDismissed: true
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
                        root.suggestionsDismissed = true
                        root.cancelSuggestions()
                        nameField.text = ""
                        backend.navigate(here)
                    }
                } else {
                    root.suggestionsDismissed = true
                    root.cancelSuggestions()
                    if (backend.goTyped(name))
                        nameField.text = ""
                    else {
                        root.suggestionsDismissed = false
                        root.refreshSuggestions()
                    }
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

    function focusName() {
        nameField.forceActiveFocus()
        const dot = fileOps.extensionStart(nameField.text, false)
        nameField.select(0, dot > 0 ? dot : nameField.text.length)
    }

    function cancelSuggestions() {
        root.suggestionRequest = 0
        root.suggestions = []
        root.suggestionsFolder = ""
        root.suggestionsPending = false
        root.suggestionGeneration += 1
        fileOps.cancelNameSuggestions()
    }
    function refreshSuggestions(force) {
        if (force === true)
            root.folderRefreshPending = true
        if (!root.naming || !root.pane || !root.pane.paneBackend || !nameField.activeFocus
                || root.suggestionsDismissed) {
            root.cancelSuggestions()
            return
        }
        const folder = root.pane.paneBackend.path
        if (folder !== root.suggestionsFolder) {
            root.suggestions = []
            root.suggestionsFolder = folder
        }
        // Keep the list up while the next answer is read, so typing doesn't
        // make it blink, but drop the highlight and block picking since it
        // may not match what's typed now.
        root.suggestionGeneration += 1
        root.suggestionsPending = true
        root.suggestionRequest = fileOps.requestNameSuggestions(folder, nameField.text,
                                                                 root.folderRefreshPending)
    }
    function applySuggestion(name) {
        if (name.length === 0)
            return
        // The list stays hidden until the next edit, so the picked name is
        // what gets saved, or what the next keystroke replaces.
        suggestionsDismissed = true
        root.cancelSuggestions()
        nameField.text = name
        nameField.forceActiveFocus()
        const dot = fileOps.extensionStart(name, false)
        nameField.select(0, dot > 0 ? dot : name.length)
    }
    onPaneChanged: root.refreshSuggestions(true)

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
                root.suggestionsDismissed = true
                root.cancelSuggestions()
                nameField.text = path.slice(path.lastIndexOf("/") + 1)
                root.focusName()
            } else if (chooser.mode === "open") {
                const items = root.picked()
                root.answer(items.includes(path) ? [path].concat(items.filter(p => p !== path)) : [path])
            }
        }
    }
    Connections {
        target: fileOps
        function onNameSuggestionsReady(request, names) {
            if (request !== root.suggestionRequest)
                return
            root.suggestions = names
            root.suggestionsFolder = root.pane && root.pane.paneBackend ? root.pane.paneBackend.path : ""
            root.suggestionsPending = false
            root.folderRefreshPending = false
        }
    }
    Connections {
        target: root.pane && root.pane.paneBackend ? root.pane.paneBackend.folder : null
        // The folder's listing changed, or it was loaded again: list it
        // afresh so both lists agree.
        function onPathChanged() { root.refreshSuggestions(true) }
        function onLoaded() { root.refreshSuggestions(true) }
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
                onTextEdited: {
                    root.suggestionsDismissed = false
                    root.refreshSuggestions()
                }
                onActiveFocusChanged: {
                    if (activeFocus)
                        root.refreshSuggestions()
                    else
                        root.cancelSuggestions()
                }
                onAccepted: {
                    if (completion.highlighted) {
                        completion.pickCurrent()
                        return
                    }
                    root.answer(root.picked())
                }
                // The field keeps the window's Tab from moving on while it
                // types, so it moves on itself; a highlighted suggestion is
                // taken instead.
                Keys.onTabPressed: (event) => {
                    if (completion.highlighted) {
                        completion.pickCurrent()
                        event.accepted = true
                    } else {
                        root.host.moveKeyboard(1)
                    }
                }
                Keys.onBacktabPressed: root.host.moveKeyboard(-1)
                Keys.onDownPressed: (event) => {
                    if (completion.visible) {
                        completion.move(1)
                        event.accepted = true
                    }
                }
                Keys.onUpPressed: (event) => {
                    if (completion.visible) {
                        completion.move(-1)
                        event.accepted = true
                    }
                }
                // Escape closes the list first; with no list it cancels the
                // dialog as before.
                Keys.onEscapePressed: (event) => {
                    if (completion.visible) {
                        root.suggestionsDismissed = true
                        root.cancelSuggestions()
                        completion.currentIndex = -1
                        event.accepted = true
                    } else {
                        event.accepted = false
                    }
                }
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

    NameCompletion {
        id: completion
        objectName: "nameCompletion"
        z: 1
        x: {
            // Read the field's geometry so moving or resizing the bar moves
            // the list with it, in either writing direction.
            nameField.width
            root.width
            return nameField.mapToItem(root, 0, 0).x
        }
        width: nameField.width
        y: bar.y - height - 8
        // Leave the top bar visible: what doesn't fit above the save bar
        // scrolls instead of going off the window.
        maxHeight: Math.max(0, bar.y - Math.round(60 * theme.textScale) - 16)
        generation: root.suggestionGeneration
        pending: root.suggestionsPending
        names: root.suggestions
        visible: root.naming && root.suggestions.length > 0 && nameField.activeFocus
                 && !root.suggestionsDismissed && !root.waiting
        onPicked: (name) => root.applySuggestion(name)
    }

    ConfirmDialog {
        id: confirm
        anchors.fill: parent
        onVisibleChanged: if (!visible && root.pane) root.pane.focusView()
    }
}
