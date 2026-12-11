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
    property bool editing: false
    // The right pane of a split has a close button (Ctrl+W).
    property bool closable: false
    // Hide back/forward when a narrow pane at large text scale needs the room
    // for the path and close button; Alt+← / Alt+→ still work.
    readonly property bool showNav: width >= Math.round((closable ? 180 : 120) * theme.textScale)
    // Hide the inline search bar only when the pane is too narrow to hold it
    // alongside breadcrumbs unless a search is already active.
    readonly property bool showSearchBar: searching || width >= Math.round((closable ? 330 : 270) * theme.textScale)
    // When true, searches globally from home instead of only the current folder.
    property bool globalSearch: false
    signal closeRequested()
    signal editDone()

    function setGlobalSearch(global) {
        if (bar.globalSearch === global)
            return
        bar.globalSearch = global
        backend.folder.searchRoot = global ? backend.home : ""
        const q = searchField.text.trim()
        if (global && bar.narrowing) {
            bar.narrowing = false
            backend.folder.narrow = ""
            if (q.length > 0) {
                searchDelay.stop()
                backend.folder.query = q
            }
            return
        }
        if (q.length > 0 && !bar.narrowing) {
            searchDelay.stop()
            backend.folder.query = q
        }
    }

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
    readonly property bool searching: backend.folder.query.length > 0 || backend.folder.narrow.length > 0 || searchFocused
    readonly property bool searchFocused: searchField.activeFocus
    // Whether the field narrows this folder to what's typed, rather than
    // searching every folder below it.
    property bool narrowing: false
    function search() {
        // What narrowed this folder becomes the search, looking deeper.
        const narrowed = backend.folder.narrow
        narrowing = false
        backend.folder.searchRoot = bar.globalSearch ? backend.home : ""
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
        onTriggered: {
            backend.folder.searchRoot = bar.globalSearch ? backend.home : ""
            backend.folder.query = searchField.text.trim()
        }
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

        Flickable {
            visible: !bar.editing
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
            id: searchField
            objectName: "searchField"
            visible: !bar.editing && bar.showSearchBar
            Layout.preferredWidth: Math.round((bar.searching ? 280 : 230) * theme.textScale)
            Layout.minimumWidth: Math.round(190 * theme.textScale)
            Layout.maximumWidth: Math.max(Layout.minimumWidth, Math.floor(bar.width * 0.5))
            font.pixelSize: Math.round(13 * theme.textScale)
            readonly property string here: {
                translator.language
                return backend.crumbs.length > 0 ? backend.crumbs[backend.crumbs.length - 1].name : ""
            }
            placeholderText: bar.globalSearch ? qsTr("Search everywhere") : qsTr("Search %1").arg(here)
            readonly property int leadingRoom: searchIcon.visible ? Math.ceil(searchIcon.width) + 18 : 10
            readonly property int trailingRoom: Math.ceil(scopeControls.width) + 14 + searchingSpinner.room
            leftPadding: LayoutMirroring.enabled ? trailingRoom : leadingRoom
            rightPadding: LayoutMirroring.enabled ? leadingRoom : trailingRoom

            Glyph {
                id: searchIcon
                visible: bar.width >= Math.round(460 * theme.textScale)
                name: "search"
                size: 15
                color: searchField.activeFocus ? theme.foreground : theme.secondaryForeground
                anchors.left: parent.left
                anchors.leftMargin: 10
                anchors.verticalCenter: parent.verticalCenter
            }

            Spinner {
                id: searchingSpinner
                readonly property int room: visible ? width + 6 : 0
                visible: backend.folder.loading && backend.folder.query.length > 0
                anchors.right: scopeControls.left
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
            }

            Row {
                id: scopeControls
                anchors.right: parent.right
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                spacing: 2

                AbstractButton {
                    id: clearSearchButton
                    objectName: "clearSearchButton"
                    visible: searchField.text.length > 0
                    implicitWidth: Math.round(24 * theme.textScale)
                    implicitHeight: Math.round(24 * theme.textScale)
                    focusPolicy: Qt.NoFocus
                    hoverEnabled: true
                    text: qsTr("Clear search")
                    Accessible.name: text
                    FolioToolTip {
                        visible: clearSearchButton.hovered && clearSearchButton.text.length > 0
                        text: clearSearchButton.text
                    }
                    background: Rectangle {
                        radius: Math.min(4, theme.radius)
                        color: clearSearchButton.hovered ? Qt.alpha(theme.foreground, 0.08) : "transparent"
                    }
                    contentItem: Item {
                        Glyph {
                            anchors.centerIn: parent
                            name: "close"
                            size: 13
                            color: clearSearchButton.hovered ? theme.foreground : Qt.alpha(theme.secondaryForeground, 0.6)
                        }
                    }
                    onClicked: bar.endSearch()
                }
                IconButton {
                    objectName: "localSearchButton"
                    implicitWidth: Math.round(26 * theme.textScale)
                    implicitHeight: Math.round(26 * theme.textScale)
                    glyph: "folder"
                    glyphSize: 15
                    active: !bar.globalSearch
                    quiet: bar.globalSearch
                    text: qsTr("Search this folder")
                    onClicked: bar.setGlobalSearch(false)
                }
                IconButton {
                    objectName: "globalSearchButton"
                    implicitWidth: Math.round(26 * theme.textScale)
                    implicitHeight: Math.round(26 * theme.textScale)
                    glyph: "globe"
                    glyphSize: 15
                    active: bar.globalSearch
                    quiet: !bar.globalSearch
                    text: qsTr("Global search")
                    onClicked: bar.setGlobalSearch(true)
                }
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
                backend.folder.searchRoot = bar.globalSearch ? backend.home : ""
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
