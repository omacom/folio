import QtQuick
import QtQuick.Layouts

// The breadcrumb path from the left edge; its folders take dropped
// files. Back and forward sit at the right end (and remain available on
// Alt+← / Alt+→ and the mouse's thumb buttons). The buttons for how a folder
// is shown are at the foot of the sidebar, clear of a titlebar's own.
Rectangle {
    id: bar

    // Ctrl+L: the path as text to edit. Enter goes there (or connects to a
    // server's address), Escape cancels, Tab completes a folder name.
    property bool editing: false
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
        if (!editing) {
            pathField.text = backend.typedPath()
            editing = true
        }
        pathField.forceActiveFocus()
        pathField.selectAll()
    }
    function stopEditing() {
        editing = false
        editDone()
    }
    // /: search this folder and every folder below it, as you type. The
    // results replace the folder until Escape, or until going elsewhere.
    readonly property bool searching: (backend.folder.query.length > 0 && !backend.folder.everywhere) || backend.folder.narrow.length > 0 || searchField.activeFocus
    readonly property bool searchFocused: searchField.activeFocus || everywhereField.activeFocus
    // The field beside the path searches the whole computer. In a pane too
    // narrow for both it stands aside until Ctrl+Shift+F asks for it.
    property bool everywhereAsked: false
    readonly property bool showEverywhere: width >= Math.round(620 * theme.textScale) || everywhereAsked
                                           || everywhereField.activeFocus || backend.folder.everywhere
    function searchEverywhere() {
        everywhereAsked = true
        everywhereField.forceActiveFocus()
        everywhereField.selectAll()
        everywhereAsked = false
    }
    // Set while a search itself goes home, so the typing goes on in the field.
    property bool goingHome: false
    function lookEverywhere() {
        everywhereDelay.stop()
        const q = everywhereField.text.trim()
        if (q.length > 0 && (!backend.path.startsWith("/") || fileOps.inTrash(backend.path))) {
            // What's found are ordinary files, but the trash and plugins'
            // views offer other actions (Restore, Delete…) for what they
            // list, so the search is shown over the home folder instead.
            goingHome = true
            backend.navigate(places.home)
            goingHome = false
        }
        searchDelay.stop()
        searchField.text = ""
        narrowing = false
        backend.folder.searchEverywhere(q)
    }
    // Whether the field narrows this folder to what's typed, rather than
    // searching every folder below it.
    property bool narrowing: false
    function search() {
        if (backend.folder.everywhere || everywhereField.text.length > 0) {
            everywhereDelay.stop()
            everywhereField.text = ""
            if (backend.folder.everywhere)
                backend.folder.query = ""
        }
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
        if (backend.folder.everywhere) {
            everywhereField.text += text
            everywhereDelay.restart()
            everywhereField.forceActiveFocus()
            everywhereField.cursorPosition = everywhereField.text.length
            return
        }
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
        everywhereDelay.stop()
        searchField.text = ""
        everywhereField.text = ""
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
    Timer {
        id: everywhereDelay
        interval: 200
        onTriggered: bar.lookEverywhere()
    }
    // Going to another folder ends the search there.
    Connections {
        target: backend.folder
        function onQueryChanged() {
            if (!backend.folder.everywhere && !everywhereField.activeFocus)
                everywhereField.text = ""
            if (backend.folder.query === "" && backend.folder.narrow === "" && !searchField.activeFocus)
                searchField.text = ""
        }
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
            if (bar.goingHome)
                return
            everywhereDelay.stop()
            everywhereField.text = ""
            if (everywhereField.activeFocus)
                bar.editDone()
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
            placeholderText: qsTr("A folder, or a server's address like sftp://host/")
            onAccepted: {
                if (backend.goTyped(text))
                    bar.stopEditing()
            }
            Keys.onEscapePressed: bar.stopEditing()
            Keys.onTabPressed: {
                text = backend.completePath(text)
                cursorPosition = text.length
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

        PlainField {
            id: everywhereField
            objectName: "everywhereField"
            visible: bar.showEverywhere
            Layout.leftMargin: 10
            Layout.preferredWidth: Math.round(Math.max(170 * theme.textScale, Math.min(340 * theme.textScale, bar.width * 0.3)))
            font.pixelSize: Math.round(13 * theme.textScale)
            placeholderText: qsTr("Search everywhere")
            readonly property int spinnerRoom: everywhereSpinner.visible ? everywhereSpinner.width + 22 : 12
            leftPadding: LayoutMirroring.enabled ? spinnerRoom : 12
            rightPadding: LayoutMirroring.enabled ? 12 : spinnerRoom
            Spinner {
                id: everywhereSpinner
                visible: backend.folder.loading && backend.folder.everywhere
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
            }
            onTextEdited: everywhereDelay.restart()
            // Enter or ↓ goes to the results, leaving the search up.
            function toResults() {
                if (text.trim().length === 0) {
                    bar.endSearch()
                    return
                }
                if (everywhereDelay.running)
                    bar.lookEverywhere()
                bar.editDone()
            }
            onAccepted: toResults()
            Keys.onDownPressed: toResults()
            Keys.onEscapePressed: bar.endSearch()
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
}
