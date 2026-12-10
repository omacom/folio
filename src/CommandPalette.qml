import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Ctrl+K: go to a folder, or run an action, by typing. Typed letters find
// folders gone to most, pinned and in Home, then those here, in order
// though not side by side ("wkfp" finds ~/Work/folio-plus); a path typed
// from / or ~ goes there, offering the folders it could go on into. Typed
// after ">", they find Folio's actions instead, each with its keys, so the
// palette also teaches them. Up and Down pick, Enter goes, Escape leaves.
FolioDialog {
    id: dialog

    // The pane it opened over, whose folder and actions it uses.
    property var pane: null
    property bool shown: false
    property int current: 0
    // What it offers as it opens, read once, so typing only narrows it.
    property var folders: []
    property var actions: []

    readonly property bool acting: field.text.startsWith(">")
    readonly property string query: (acting ? field.text.slice(1) : field.text).trim()
    readonly property bool typingPath: !acting && (query.startsWith("/") || query.startsWith("~"))
    readonly property int rowHeight: Math.round(36 * theme.textScale)
    readonly property var rows: !shown ? [] : acting ? matchActions() : typingPath ? pathRows() : matchFolders()
    readonly property var picked: current >= 0 && current < rows.length ? rows[current] : null

    title: acting ? qsTr("Run an Action") : qsTr("Go to a Folder")
    cardWidth: 600
    visible: shown
    onScrimClicked: close()

    function open(over, startWith) {
        pane = over
        folders = gatherFolders()
        actions = gatherActions()
        field.text = startWith || ""
        current = 0
        shown = true
        field.forceActiveFocus()
    }
    function close() {
        shown = false
        if (pane)
            pane.focusView()
    }

    // ~ for the home folder, as typed.
    function shorten(path) {
        const home = places.home
        return path === home ? "~" : path.startsWith(home + "/") ? "~" + path.slice(home.length) : path
    }
    function expand(path) { return path === "~" ? places.home : path.startsWith("~/") ? places.home + path.slice(1) : path }

    // How well `q` matches `text`: its letters in order, scoring more for
    // letters side by side, at a word's start, and in the last part (the
    // name); -1 when they aren't all there.
    function fuzzy(q, text) {
        if (q.length === 0)
            return 0
        const t = text.toLocaleLowerCase()
        const s = q.toLocaleLowerCase()
        const nameStart = t.lastIndexOf("/") + 1
        let score = 0, at = 0, last = -2
        for (const ch of s) {
            if (ch === " ")
                continue
            const found = t.indexOf(ch, at)
            if (found < 0)
                return -1
            score += 1
            if (found === last + 1)
                score += 3
            const before = found > 0 ? t[found - 1] : "/"
            if ("/ -_.".includes(before))
                score += 4
            if (found >= nameStart)
                score += 2
            last = found
            at = found + 1
        }
        return score - t.length * 0.01
    }

    function folderRow(path, name, icon) {
        return { kind: "folder", path: path, name: name || path.slice(path.lastIndexOf("/") + 1) || "/",
                 detail: path.startsWith("/") ? shorten(path) : "", icon: icon || "folder" }
    }
    // Most used first, then pinned, Home's places and the views, each once.
    function gatherFolders() {
        const seen = {}
        const out = []
        const add = row => {
            if (!seen[row.path]) {
                seen[row.path] = true
                out.push(row)
            }
        }
        for (const f of places.frequent(200))
            add(folderRow(f.path, f.name))
        for (const p of places.pinned)
            add(folderRow(p.path, p.name, p.icon))
        for (const p of places.places)
            add(folderRow(p.path, p.name, p.icon))
        for (const v of places.views)
            add(folderRow(v.path, v.icon === "recent" ? qsTr("Recents") : qsTr("Trash"), v.icon))
        return out
    }
    function matchFolders() {
        if (query.length === 0)
            return folders.slice(0, 12)
        // The folders in the one shown join in, after those known.
        const here = pane && pane.paneBackend.path.startsWith("/")
                     ? places.subfolders(pane.paneBackend.path, "", 200).map(p => folderRow(p)) : []
        const scored = []
        const seen = {}
        folders.concat(here).forEach((row, i) => {
            if (seen[row.path])
                return
            seen[row.path] = true
            // Its name matching counts a little more than its path.
            const inPath = fuzzy(query, row.detail || row.name), inName = fuzzy(query, row.name)
            if (inPath < 0 && inName < 0)
                return
            const s = Math.max(inPath, inName >= 0 ? inName + 1 : -1)
            scored.push({ row: row, score: s - i * 0.002 })
        })
        scored.sort((a, b) => b.score - a.score)
        return scored.slice(0, 30).map(s => s.row)
    }
    // A path typed: the folder itself, if it's there, then the folders its
    // last part could be the start of.
    function pathRows() {
        const typed = expand(query)
        const cut = typed.lastIndexOf("/")
        const parent = cut <= 0 ? "/" : typed.slice(0, cut)
        const rest = typed.slice(cut + 1)
        const out = []
        if (places.isFolder(typed))
            out.push(folderRow(typed.length > 1 && typed.endsWith("/") ? typed.slice(0, -1) : typed))
        for (const p of places.subfolders(parent, rest, 30))
            if (!out.length || p !== out[0].path)
                out.push(folderRow(p))
        return out
    }

    function action(name, keys, run, when) {
        return when === false ? null : { kind: "action", name: name, keys: keys || "", run: run }
    }
    // Folio's actions, as they stand as it opens: Undo names what it undoes.
    function gatherActions() {
        if (!pane)
            return []
        const p = pane, b = pane.paneBackend, ops = pane.paneFileOps, host = pane.host
        const local = b.path.startsWith("/")
        const trash = ops.inTrash(b.path)
        const files = p.selectedPaths()
        const item = p.current && p.current.path ? p.current : null
        const split = !!host && !!host.split
        return [
            action(ops.undoName, "Ctrl+Z", () => ops.undo(), ops.undoName.length > 0),
            action(qsTr("Redo"), "Ctrl+Shift+Z", () => ops.redo()),
            action(qsTr("New Folder"), "Ctrl+Shift+N", () => p.openNewFolder(b.path), local && !trash),
            action(qsTr("New Window"), "Ctrl+N", () => b.newWindow()),
            action(qsTr("Split into Two Panes"), "Ctrl+Alt+N", () => host.openSplit(), !!host && !split),
            action(qsTr("Close the Right Pane"), "Ctrl+W", () => host.closeSplit(), split),
            action(qsTr("Rename…"), "F2", () => p.openRename(item), !!item && !trash),
            action(qsTr("Duplicate"), "Ctrl+Shift+D", () => ops.duplicate(item.path), !!item && !trash),
            action(qsTr("Move to Trash"), "Delete", () => p.deleteSelected(), files.length > 0 && !trash),
            action(qsTr("Copy"), "Ctrl+C", () => ops.copy(files), files.length > 0),
            action(qsTr("Cut"), "Ctrl+X", () => ops.cut(files), files.length > 0),
            action(qsTr("Paste"), "Ctrl+V", () => ops.paste(b.path), local && !trash),
            action(qsTr("Copy Path"), "Ctrl+Shift+C", () => ops.yank(files.length > 0 ? files : [b.path])),
            action(qsTr("Select All"), "Ctrl+A", () => b.folder.selectAll()),
            action(qsTr("Open Terminal Here"), "", () => ops.openTerminal(b.path), local && !trash),
            action(places.isPinned(b.path) ? qsTr("Unpin This Folder") : qsTr("Pin This Folder"), "Ctrl+P",
                   () => p.togglePin(b.path), local && !trash),
            action(b.folder.showHidden ? qsTr("Hide Hidden Files") : qsTr("Show Hidden Files"), "Ctrl+H",
                   () => b.folder.showHidden = !b.folder.showHidden),
            action(qsTr("Columns View"), "Ctrl+1", () => p.viewMode = "columns"),
            action(qsTr("List View"), "Ctrl+2", () => p.viewMode = "list"),
            action(qsTr("Grid View"), "Ctrl+3", () => p.viewMode = "grid"),
            action(qsTr("Zoom In"), "Ctrl++", () => p.zoomBy(1)),
            action(qsTr("Zoom Out"), "Ctrl+-", () => p.zoomBy(-1)),
            action(qsTr("Actual Size"), "Ctrl+0", () => p.zoom = 1),
            action(qsTr("Next Sort Order"), "Ctrl+S", () => p.stepSort(1)),
            action(qsTr("Folders First"), "Ctrl+Alt+S", () => p.toggleFoldersFirst()),
            action(qsTr("Go Home"), "Alt+Home", () => b.navigate(places.home)),
            action(qsTr("Go Up"), "Backspace", () => b.goUp(), local && b.path !== "/"),
            action(qsTr("Go Back"), "Alt+Left", () => b.back()),
            action(qsTr("Go Forward"), "Alt+Right", () => b.forward()),
            action(qsTr("Edit the Path"), "Ctrl+L", () => p.editPath()),
            action(qsTr("Search Below"), "/", () => p.searchBelow(), b.path !== "recent:"),
            action(qsTr("Empty Trash…"), "", () => p.emptyTrash()),
            action(qsTr("Refresh"), "F5", () => { b.folder.reload(); places.refresh(); plugins.refresh() }),
            action(qsTr("Keyboard Shortcuts"), "?", () => host.helpVisible = true, !!host),
        ].filter(a => a !== null)
    }
    function matchActions() {
        if (query.length === 0)
            return actions
        const scored = []
        actions.forEach((a, i) => {
            const s = fuzzy(query, a.name)
            if (s >= 0)
                scored.push({ row: a, score: s - i * 0.001 })
        })
        scored.sort((a, b) => b.score - a.score)
        return scored.map(s => s.row)
    }

    function moveSelection(by) {
        if (rows.length === 0)
            return
        current = Math.max(0, Math.min(rows.length - 1, current + by))
        list.positionViewAtIndex(current, ListView.Contain)
    }
    // Goes, or runs, once the palette is out of the way: an action may open
    // a dialog where it was.
    // A folder goes in this pane, or with `across` (Alt+Return) on the
    // split's other side, opening the split if there's none.
    function choose(across) {
        const row = picked
        if (!row)
            return
        const target = pane
        const host = target.host
        close()
        if (row.kind !== "folder") {
            Qt.callLater(row.run)
        } else if (across && host && typeof host.otherPane === "function") {
            const other = host.otherPane(target)
            if (other) {
                other.paneBackend.navigate(row.path)
                other.focusView()
            } else {
                host.openSplit()
                if (host.rightPane)
                    host.rightPane.paneBackend.navigate(row.path)
            }
        } else {
            target.paneBackend.navigate(row.path)
        }
    }

    Keys.onEscapePressed: dialog.close()

    PlainField {
        id: field
        objectName: "paletteField"
        Layout.fillWidth: true
        placeholderText: qsTr("Type a folder, or > for an action")
        onTextChanged: dialog.current = 0
        onAccepted: dialog.choose()
        Keys.onDownPressed: dialog.moveSelection(1)
        Keys.onUpPressed: dialog.moveSelection(-1)
        Keys.onPressed: (event) => {
            // Alt alone: Ctrl+Alt is what AltGr sends on some layouts, and
            // stays an ordinary Return.
            const held = event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.ShiftModifier | Qt.MetaModifier)
            if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && held === Qt.AltModifier) {
                dialog.choose(true)
                event.accepted = true
            } else if (event.key === Qt.Key_PageDown || event.key === Qt.Key_PageUp) {
                dialog.moveSelection(event.key === Qt.Key_PageDown ? 8 : -8)
                event.accepted = true
            }
        }
    }
    ListView {
        id: list
        objectName: "paletteRows"
        Layout.fillWidth: true
        // Always as tall, so the card stays put while typing narrows it.
        Layout.preferredHeight: 8 * dialog.rowHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        model: dialog.rows
        currentIndex: dialog.current
        ScrollBar.vertical: FolioScrollBar { }
        delegate: Rectangle {
            id: row
            required property var modelData
            required property int index
            readonly property bool picked: index === dialog.current
            objectName: "paletteRow"
            width: list.width
            height: dialog.rowHeight
            radius: Math.min(4, theme.radius)
            color: picked ? Qt.alpha(theme.accent, 0.18) : "transparent"
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 10
                anchors.rightMargin: 12
                spacing: 10
                Glyph {
                    visible: row.modelData.kind === "folder"
                    name: row.modelData.icon || "folder"
                    color: row.picked ? theme.brightForeground : theme.secondaryForeground
                }
                FolioText {
                    horizontalAlignment: Text.AlignLeft
                    elide: Text.ElideRight
                    Layout.maximumWidth: list.width * 0.5
                    text: row.modelData.name
                    color: row.picked ? theme.brightForeground : theme.foreground
                }
                FolioText {
                    Layout.fillWidth: true
                    horizontalAlignment: row.modelData.kind === "action" ? Text.AlignRight : Text.AlignLeft
                    elide: Text.ElideMiddle
                    size: 11
                    color: theme.secondaryForeground
                    text: row.modelData.kind === "action" ? row.modelData.keys : row.modelData.detail
                }
            }
            MouseArea {
                anchors.fill: parent
                onClicked: {
                    dialog.current = row.index
                    dialog.choose()
                }
            }
        }
        FolioText {
            anchors.left: parent.left
            anchors.leftMargin: 10
            y: (dialog.rowHeight - height) / 2
            visible: dialog.rows.length === 0
            color: theme.secondaryForeground
            text: dialog.acting ? qsTr("No action by that name.") : qsTr("No folder matches.")
        }
    }
}
