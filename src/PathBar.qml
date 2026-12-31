import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// The breadcrumb path from the left edge; its folders take dropped
// files. Back and forward sit at the right end (and remain available on
// Alt+← / Alt+→ and the mouse's thumb buttons). The buttons for how a folder
// is shown are at the foot of the sidebar, clear of a titlebar's own.
Rectangle {
    id: bar

    // Ctrl+L: the path as text to edit. Enter goes there (or connects to a
    // server's address), Escape cancels, Tab completes a folder name.
    // Words that aren't a path are looked up in zoxide, and the folders it
    // knows for them are listed below, the best first (see Zoxide).
    property bool editing: false
    // Opened to jump (Ctrl+G) rather than to edit the path.
    property bool jumping: false
    // The suggestion ⏎ goes to, which ↑ and ↓ move; -1 for none.
    property int suggestion: 0
    readonly property var suggestions: editing ? backend.zoxide.matches : []
    readonly property bool suggesting: suggestions.length > 0
    // Whether the suggestions answer what's typed now. Until they do, they
    // are an earlier text's: ⏎ waits for the answer rather than go where
    // they point, and Tab doesn't take one.
    readonly property bool answered: !backend.zoxide.pending && backend.zoxide.text === pathField.text
    property bool acceptWhenAnswered: false
    // New suggestions start from the best one. A ⏎ that waited for them is
    // answered once `suggestions` has followed them, which this same signal
    // updates, maybe after this handler runs.
    Connections {
        target: backend.zoxide
        function onMatchesChanged() {
            bar.suggestion = 0
            if (bar.acceptWhenAnswered && bar.answered)
                Qt.callLater(bar.accept)
        }
    }
    // The right pane of a split has a close button (Ctrl+W).
    property bool closable: false
    // Hide back/forward when a narrow pane at large text scale needs the room
    // for the path and close button; Alt+← / Alt+→ still work.
    readonly property bool showNav: width >= Math.round((closable ? 180 : 120) * theme.textScale)
    signal closeRequested()
    signal editDone()

    function editPath() {
        searchDelay.stop()
        if (backend.folder.query.length === 0 && backend.folder.narrow.length === 0)
            searchField.text = ""
        jumping = false
        if (!editing) {
            pathField.text = backend.typedPath()
            editing = true
        }
        pathField.forceActiveFocus()
        pathField.selectAll()
        suggest()
    }
    // An empty path to type into, with the folders zoxide knows best
    // listed straight away: the path bar as a way to jump.
    function jump() {
        editPath()
        jumping = true
        pathField.clear()
        suggest()
    }
    function suggest() {
        suggestion = 0
        acceptWhenAnswered = false
        backend.suggest(pathField.text)
    }
    // ⏎: the suggestion picked, or what's typed when there's none.
    function accept() {
        if (!answered) {
            acceptWhenAnswered = true
            return
        }
        acceptWhenAnswered = false
        if (suggesting && suggestion >= 0 && suggestion < suggestions.length)
            takeSuggestion(suggestion)
        else if (backend.goTyped(pathField.text))
            stopEditing()
    }
    function stepSuggestion(delta) {
        const count = suggestions.length
        suggestion = (suggestion + delta + count) % count
    }
    // Goes where suggestion `index` points: a folder, or a file to select.
    function takeSuggestion(index) {
        if (index < 0 || index >= suggestions.length)
            return
        if (backend.goTyped(suggestions[index].path))
            stopEditing()
    }
    function stopEditing() {
        acceptWhenAnswered = false
        editing = false
        jumping = false
        backend.stopSuggesting()
        editDone()
    }
    // /: search this folder and every folder below it, as you type. The
    // results replace the folder until Escape, or until going elsewhere.
    readonly property bool searching: backend.folder.query.length > 0 || backend.folder.narrow.length > 0 || searchFocused
    readonly property bool searchFocused: searchField.activeFocus
    // Whether the field narrows this folder to what's typed, rather than
    // searching every folder below it.
    property bool narrowing: false
    function search() {
        // What narrowed this folder becomes the search, looking deeper.
        const narrowed = backend.folder.narrow
        narrowing = false
        if (narrowed.length > 0) {
            const q = narrowed.trim()
            if (q.length > 0) {
                searchField.text = narrowed
                backend.folder.query = q
                searchField.forceActiveFocus()
                searchField.cursorPosition = searchField.text.length
                return
            }
            backend.folder.narrow = ""
            searchField.text = ""
        }
        searchField.forceActiveFocus()
        searchField.selectAll()
    }
    // Letters and digits typed over the folder narrow it to the items whose
    // names contain them, from the first key, and the typing goes on in the
    // field. With a search up, they go on its query instead.
    function narrowBy(text) {
        if (backend.folder.query.length > 0 || searchDelay.running) {
            searchField.text += text
            searchDelay.restart()
        } else {
            narrowing = true
            searchField.text = backend.folder.narrow + text
            backend.folder.narrow = searchField.text
        }
        searchField.forceActiveFocus()
        searchField.cursorPosition = searchField.text.length
    }
    function endSearch() {
        searchDelay.stop()
        searchField.text = ""
        backend.folder.query = ""
        backend.folder.narrow = ""
        narrowing = false
        editDone()
    }
    Timer {
        id: searchDelay
        interval: 150
        onTriggered: backend.folder.query = searchField.text.trim()
    }
    // Going to another folder ends the search there.
    Connections {
        target: backend.folder
        function onQueryChanged() { if (backend.folder.query === "" && backend.folder.narrow === "" && !searchField.activeFocus) searchField.text = "" }
        function onNarrowChanged() {
            if (backend.folder.narrow === "" && !searchField.activeFocus) {
                bar.narrowing = false
                if (backend.folder.query === "")
                    searchField.text = ""
            }
        }
        // Going to another folder while typing (Alt+← and Alt+→ work from
        // the field) ends the filter or a pending search there too: what was
        // typed was for the folder left, and the keyboard goes back to the files.
        function onPathChanged() {
            const pendingSearch = searchDelay.running
            searchDelay.stop()
            if (!bar.narrowing && !pendingSearch)
                return
            bar.narrowing = false
            searchField.text = ""
            if (searchField.activeFocus)
                bar.editDone()
        }
    }

    // Transparent: the window draws one bar across the whole top, so the
    // path bars of one or two panes read as part of it.
    color: "transparent"
    implicitHeight: Math.round(60 * theme.textScale)

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 26
        anchors.rightMargin: 14
        spacing: 4

        PlainField {
            id: pathField
            Layout.fillWidth: true
            visible: bar.editing
            font.pixelSize: Math.round(14 * theme.textScale)
            placeholderText: bar.jumping ? qsTr("A folder you've been to, or a path")
                                         : qsTr("A folder, or a server's address like sftp://host/")
            onAccepted: bar.accept()
            onTextEdited: bar.suggest()
            Keys.onEscapePressed: bar.stopEditing()
            Keys.onDownPressed: (event) => {
                event.accepted = bar.suggesting
                if (bar.suggesting)
                    bar.stepSuggestion(1)
            }
            Keys.onUpPressed: (event) => {
                event.accepted = bar.suggesting
                if (bar.suggesting)
                    bar.stepSuggestion(-1)
            }
            // Tab takes the suggestion's path to go on typing from, which
            // completes folder names as before.
            Keys.onTabPressed: {
                if (bar.answered && bar.suggesting && bar.suggestion >= 0 && bar.suggestion < bar.suggestions.length) {
                    const picked = bar.suggestions[bar.suggestion]
                    text = picked.folder && !picked.typed.endsWith("/") ? picked.typed + "/" : picked.typed
                } else {
                    text = backend.completePath(text)
                }
                cursorPosition = text.length
                bar.suggest()
            }
            onActiveFocusChanged: if (!activeFocus && bar.editing) bar.stopEditing()
        }

        PlainField {
            id: searchField
            Layout.fillWidth: true
            visible: bar.searching && !bar.editing
            font.pixelSize: Math.round(14 * theme.textScale)
            // Room at the end for where it searches; padding isn't mirrored.
            readonly property int scopeRoom: scope.visible ? Math.ceil(scope.width) + 24 : 12
            leftPadding: LayoutMirroring.enabled ? scopeRoom + searchingSpinner.room : 12
            rightPadding: LayoutMirroring.enabled ? 12 : scopeRoom + searchingSpinner.room
            // Turning while the search goes through the folders, beside
            // where it searches.
            Spinner {
                id: searchingSpinner
                readonly property int room: visible ? width + 10 : 0
                visible: backend.folder.loading && backend.folder.query.length > 0
                anchors.right: scope.visible ? scope.left : parent.right
                anchors.rightMargin: scope.visible ? 10 : 12
                anchors.verticalCenter: parent.verticalCenter
            }
            // Where it searches, at the end of the field. Unlike a
            // placeholder, it stays while typing. Plugins' views have
            // nothing below them.
            FolioText {
                id: scope
                // Recents, Trash and plugins' views are named in C++, which
                // retranslating QML doesn't redo.
                readonly property string here: {
                    translator.language
                    return backend.crumbs.length > 0 ? backend.crumbs[backend.crumbs.length - 1].name : ""
                }
                // Reserve at least half the field for the typed query, eliding
                // or hiding the scope label in narrow split panes at large text scales.
                readonly property real maxRoom: Math.max(0, Math.floor(searchField.width * 0.5) - 24 - searchingSpinner.room)
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, maxRoom)
                visible: width >= 40
                elide: Text.ElideRight
                // Narrowing, like a plugin's view, looks no deeper than here.
                text: bar.narrowing || backend.path.startsWith("plugin:") ? qsTr("Search %1").arg(here) : qsTr("Search %1 and below").arg(here)
                color: theme.secondaryForeground
                size: 12
            }
            // Narrowing needs nothing read, so it follows every key at once.
            onTextEdited: {
                if (bar.narrowing)
                    backend.folder.narrow = text
                else
                    searchDelay.restart()
            }
            onActiveFocusChanged: if (!activeFocus && backend.folder.narrow === "") bar.narrowing = false
            // No name holds a /, so typing one while narrowing searches
            // every folder below for what's typed, as / does over the folder.
            Keys.onPressed: (event) => {
                if (bar.narrowing && event.text === "/") {
                    if (backend.path !== "recent:")
                        bar.search()
                    event.accepted = true
                }
            }
            // Narrowing, Enter opens the first match, as it would from the
            // folder: into a folder (which ends the narrowing), or a file in
            // its app. ↓ goes to the matches instead, to pick another.
            function openFirst() {
                if (backend.folder.narrow.trim().length === 0) {
                    bar.endSearch()
                    return
                }
                const first = backend.folder.count > 0 ? backend.folder.get(0).path : ""
                if (!first)
                    return
                bar.editDone()
                backend.open(first)
            }
            // Enter or ↓ goes to the results, leaving the search up.
            function toResults() {
                searchDelay.stop()
                if (bar.narrowing) {
                    if (backend.folder.narrow.trim().length === 0)
                        bar.endSearch()
                    else
                        bar.editDone()
                    return
                }
                backend.folder.query = text.trim()
                if (backend.folder.query === "")
                    bar.endSearch()
                else
                    bar.editDone()
            }
            onAccepted: bar.narrowing ? openFirst() : toResults()
            Keys.onDownPressed: toResults()
            Keys.onEscapePressed: bar.endSearch()
        }

        Flickable {
            visible: !bar.editing && !bar.searching
            Layout.fillWidth: true
            Layout.fillHeight: true
            // 4 px of bleed on each side keeps the first and last crumbs'
            // drop highlight inside the clip without shifting resting text.
            Layout.leftMargin: -4
            Layout.rightMargin: -4
            contentWidth: Math.max(width, crumbs.implicitWidth + 8)
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            // Long paths keep their end in view; that's where you are.
            // Mirrored, the end is on the left.
            function revealEnd() { contentX = LayoutMirroring.enabled ? 0 : Math.max(0, contentWidth - width) }
            onContentWidthChanged: revealEnd()
            onWidthChanged: revealEnd()
            LayoutMirroring.onEnabledChanged: revealEnd()

            Row {
                id: crumbs
                // A Row isn't placed by its Flickable, so it's moved to the
                // right edge by hand when mirrored.
                x: LayoutMirroring.enabled ? parent.width - width - 4 : 4
                anchors.verticalCenter: parent.verticalCenter
                spacing: 10

                Repeater {
                    // Recents, Trash and plugins' views are named in C++, which
                    // retranslating QML doesn't redo.
                    model: { translator.language; return backend.crumbs }
                    Row {
                        id: crumb
                        required property var modelData
                        required property int index
                        readonly property bool last: index === backend.crumbs.length - 1
                        spacing: 10
                        FolioText {
                            // No separator after / itself: "/ run", not "/ / run".
                            visible: crumb.index > 0 && !(crumb.index === 1 && backend.crumbs[0].name === "/")
                            text: "/"
                            color: Qt.alpha(theme.foreground, 0.35)
                            size: 14
                        }
                        FolioText {
                            text: crumb.modelData.name
                            color: crumb.last || crumbDrop.lit ? theme.brightForeground : crumbMouse.containsMouse ? theme.foreground : theme.secondaryForeground
                            size: 14
                            font.weight: crumb.last ? Font.DemiBold : Font.Normal
                            // Files dropped on a folder up the path land in
                            // it, the way to take something out of the
                            // folder it's in; it lights up to say it would
                            // take them. Not the folder shown, which the
                            // view below drops into.
                            Rectangle {
                                anchors.fill: parent
                                anchors.margins: -4
                                z: -1
                                visible: crumbDrop.lit
                                radius: Math.min(4, theme.radius)
                                color: Qt.alpha(theme.accent, 0.16)
                                border.width: 1
                                border.color: theme.accent
                            }
                            ItemDrop {
                                id: crumbDrop
                                objectName: "crumbDrop"
                                anchors.margins: -4
                                folder: crumb.last ? "" : crumb.modelData.path
                                springs: false
                            }
                            MouseArea {
                                id: crumbMouse
                                anchors.fill: parent
                                anchors.margins: -4
                                hoverEnabled: true
                                // The folder you're in opens the path for typing, as Ctrl+L does.
                                cursorShape: crumb.last ? Qt.IBeamCursor : Qt.PointingHandCursor
                                onClicked: crumb.last ? bar.editPath() : backend.navigate(crumb.modelData.path)
                            }
                        }
                    }
                }
            }
        }

        Item {
            visible: bar.showNav
            implicitWidth: 6
        }
        // Mirrored, back points right.
        Row {
            visible: bar.showNav
            spacing: 0
            IconButton {
                objectName: "backButton"
                implicitWidth: Math.round(28 * theme.textScale)
                glyph: LayoutMirroring.enabled ? "forward" : "back"
                text: qsTr("Back")
                enabled: backend.canBack
                onClicked: {
                    bar.stopEditing()
                    backend.back()
                }
            }
            IconButton {
                objectName: "forwardButton"
                implicitWidth: Math.round(28 * theme.textScale)
                glyph: LayoutMirroring.enabled ? "back" : "forward"
                text: qsTr("Forward")
                enabled: backend.canForward
                onClicked: {
                    bar.stopEditing()
                    backend.forward()
                }
            }
        }

        Item {
            visible: bar.closable
            implicitWidth: 14
        }
        IconButton {
            visible: bar.closable
            glyph: "close"
            text: qsTr("Close this pane")
            onClicked: bar.closeRequested()
        }
    }

    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }

    // The suggestions, under the path being typed. The keyboard stays in
    // the field: ↑ and ↓ move through them, ⏎ goes, and a click goes too.
    Popup {
        id: suggestionList
        objectName: "suggestionList"
        x: pathField.parent.x + pathField.x
        y: pathField.parent.y + pathField.y + pathField.height + 4
        width: pathField.width
        // As tall as its rows, up to the window's bottom edge; past that,
        // they scroll. The window's height is read so it follows a resize.
        readonly property real room: {
            const windowHeight = bar.Window.height
            return windowHeight - bar.mapToItem(null, 0, y).y - 12
        }
        height: Math.min(implicitHeight, Math.max(room, Math.round(60 * theme.textScale)))
        visible: bar.suggesting
        focus: false
        closePolicy: Popup.NoAutoClose
        enter: null
        exit: null
        padding: 4
        background: Rectangle {
            color: theme.background
            border.width: 1
            border.color: Qt.alpha(theme.foreground, 0.16)
            radius: Math.min(6, theme.radius)
        }
        contentItem: ListView {
            id: suggestionView
            objectName: "suggestionView"
            implicitHeight: contentHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: bar.suggestions
            currentIndex: bar.suggestion
            // ↑ and ↓ keep the row picked in view.
            onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)
            onCountChanged: positionViewAtIndex(currentIndex, ListView.Contain)
            ScrollIndicator.vertical: ScrollIndicator { }
            delegate: Rectangle {
                id: row
                required property var modelData
                required property int index
                readonly property bool picked: index === bar.suggestion
                objectName: "suggestion"
                width: suggestionView.width
                height: Math.round(44 * theme.textScale)
                radius: Math.min(4, theme.radius)
                color: picked ? Qt.alpha(theme.accent, 0.18) : "transparent"
                Column {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 2
                    FolioText {
                        width: parent.width
                        text: row.modelData.name
                        color: row.picked ? theme.brightForeground : theme.foreground
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }
                    FolioText {
                        width: parent.width
                        text: row.modelData.typed
                        color: theme.secondaryForeground
                        size: 12
                        elide: Text.ElideMiddle
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onEntered: bar.suggestion = row.index
                    onClicked: bar.takeSuggestion(row.index)
                }
            }
        }
    }
}
