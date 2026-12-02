import QtQuick
import QtQuick.Controls
import Folio

// Columns, as in the macOS Finder: the folders on the way here from the
// root (~, another machine, or /), the current folder, and what's inside
// the selected subfolder. → goes into the selected folder, ← back out;
// clicking anywhere to the left jumps there.
// FocusScope keeps view.activeFocus while focus is in detailsColumn, so
// unloading detailsColumn on resize can restore focus to `here`.
FocusScope {
    id: view

    property alias currentIndex: here.currentIndex
    readonly property int columnWidth: Math.round(260 * theme.textScale)
    readonly property int minimumFolderWidth: Math.round(120 * theme.textScale)
    readonly property int rowHeight: Math.round(32 * theme.textScale)
    property var folderWidths: ({})
    property int previewWidth: 0
    property bool resizing: false

    function widthFor(path) { return folderWidths[path] ?? columnWidth }
    function setWidth(path, width) {
        const widths = Object.assign({}, folderWidths)
        widths[path] = width
        folderWidths = widths
    }

    // PreviewPane's minimum readable width, scaled with the font so scaled
    // labels and controls stay legible.
    readonly property int minDetailsWidth: Math.round(300 * theme.textScale)
    // Only show the details column when the active column and a readable
    // preview both fit in the viewport.
    readonly property bool detailsFit: flick.width >= here.width + 1 + minDetailsWidth
    // When showing a file's details, let the flexible details column absorb
    // the room right of as many whole visible columns (ancestors + here) as
    // fit beside minDetailsWidth, aligning the viewport to whole column
    // boundaries without clipping an ancestor or leaving blank space.
    readonly property int detailsWidth: {
        if (previewWidth > 0)
            return Math.max(minDetailsWidth, previewWidth)
        let available = flick.width - here.width - 1
        for (let i = crumbs.length - 2; i >= hidden; --i) {
            const step = widthFor(crumbs[i].path) + 1
            if (available - step < minDetailsWidth)
                break
            available -= step
        }
        return Math.max(minDetailsWidth, available)
    }
    // The pane whose selected file the details column describes.
    property var detailsPane: null
    readonly property var details: detailsColumn.item

    function select(row, keep) { selecting.select(row, keep) }
    signal cursorLetGo()
    function letGo() { selecting.letGo(); cursorLetGo() }

    Selecting { id: selecting; view: here; pageStep: Math.max(1, Math.floor(here.height / view.rowHeight) - 1) }
    function focusView() { here.forceActiveFocus() }
    // The preview's ↑ and ↓: the row above or below in the current column.
    function stepRow(direction) { direction < 0 ? here.decrementCurrentIndex() : here.incrementCurrentIndex() }
    function menuAnchor() { return here.currentItem }

    // Every column has a menu: on an item there, or on the column's folder.
    signal contextMenu(var item, string folder, point at)

    readonly property var crumbs: backend.crumbs

    // The folders on the way here, kept as a list model that is only trimmed
    // and extended: moving one folder deeper or back out adds or drops one
    // column, and the rest stay as they are instead of reloading (which
    // flashed).
    ListModel { id: trail }
    // How many of the folders on the way here are scrolled out of sight to
    // the left: a place picked in the sidebar is the first column shown,
    // with the folders above it there to scroll back to. Going up past it
    // shows what's above again.
    property int hidden: 0
    property string startingAt: ""
    property string lastPath: ""
    property bool syncingTrail: false
    property bool revealing: false
    property bool pendingReveal: false
    function startAt(path) {
        startingAt = path
        if (backend.path === path)
            started()
    }
    function started() {
        startingAt = ""
        hidden = trail.count
        revealEnd(true)
    }
    function syncTrail() {
        syncingTrail = true
        const want = []
        for (let i = 0; i + 1 < crumbs.length; ++i)
            want.push({ path: crumbs[i].path, next: crumbs[i + 1].name })
        let same = 0
        while (same < trail.count && same < want.length && trail.get(same).path === want[same].path)
            ++same
        const navigated = same !== trail.count || same !== want.length || lastPath !== backend.path
        lastPath = backend.path
        // Somewhere else altogether (another drive, /) starts from its top.
        if (same === 0)
            hidden = 0
        // Columns that stay may now point at a different next folder.
        for (let i = 0; i < same; ++i)
            if (trail.get(i).next !== want[i].next)
                trail.setProperty(i, "next", want[i].next)
        if (trail.count > same)
            trail.remove(same, trail.count - same)
        for (let i = same; i < want.length; ++i)
            trail.append(want[i])
        hidden = Math.min(hidden, trail.count)
        const startedNow = startingAt.length > 0 && backend.path === startingAt
        if (startedNow) {
            startingAt = ""
            hidden = trail.count
        }
        syncingTrail = false
        if (startedNow || navigated) {
            if (backend.navigating)
                pendingReveal = true
            else
                revealEnd(true)
        }
    }
    onCrumbsChanged: syncTrail()
    Component.onCompleted: syncTrail()
    // Held steady while Backend::go() updates folder and breadcrumbs so
    // insideFolder and PreviewPane never flash on a transient row 0.
    property var selected: ({})
    Binding {
        target: view
        property: "selected"
        when: !backend.navigating
        restoreMode: Binding.RestoreNone
        value: {
            backend.folder.count
            return here.currentIndex >= 0 ? backend.folder.get(here.currentIndex) : ({})
        }
    }
    Connections {
        target: backend
        function onNavigatingChanged() {
            if (!backend.navigating && view.pendingReveal) {
                view.pendingReveal = false
                view.revealEnd(true)
            }
        }
    }

    // A hidden ancestor needs no listing until it is near the viewport.
    // Once shown, keep its model and scroll position just as before.
    function loadColumns() {
        if (syncingTrail || backend.navigating || flick.width <= 0)
            return
        for (let i = 0; i < ancestors.count; ++i) {
            const column = ancestors.itemAt(i)
            if (!column || column.shown) continue
            const x = column.mapToItem(flick, 0, 0).x
            if (x + column.width > -columnWidth && x < flick.width + columnWidth)
                column.shown = true
        }
    }

    function trailWidth(end) {
        let width = 0
        for (let i = 0; i < end && i + 1 < crumbs.length; ++i)
            width += widthFor(crumbs[i].path) + 1
        return width
    }
    readonly property int hiddenWidth: trailWidth(hidden)
    readonly property int hereStart: trailWidth(trail.count)
    // Keeps the newest columns in view as the trail grows, and the hidden
    // ones out of it: on the left, when mirrored. Never pushes the active
    // column past the leading edge in a narrow viewport.
    function revealEnd(forceLayout) {
        if (syncingTrail || revealing || backend.navigating || resizing)
            return
        revealing = true
        pendingReveal = false
        if (forceLayout)
            row.forceLayout()
        const from = Math.min(hereStart, Math.max(view.hiddenWidth, row.width - flick.width))
        const contentWidth = Math.max(flick.width, row.width, view.hiddenWidth + flick.width)
        const most = Math.max(0, contentWidth - flick.width)
        flick.contentX = view.LayoutMirroring.enabled ? most - from : from
        revealing = false
        loadColumns()
    }
    function restoreResizeOffset(scrollOffset) {
        const most = Math.max(0, flick.contentWidth - flick.width)
        const offset = Math.min(scrollOffset, most)
        flick.contentX = view.LayoutMirroring.enabled ? most - offset : offset
        loadColumns()
    }
    LayoutMirroring.onEnabledChanged: Qt.callLater(view.revealEnd, true)
    function enter() {
        if (view.selected.isDir && (insideFolder.loading || insideFolder.count > 0 || insideFolder.error.length > 0))
            backend.navigate(view.selected.path)
    }

    component Divider: Rectangle {
        id: divider
        required property Item column
        property int minimumWidth: view.minimumFolderWidth
        signal resized(int width)

        width: 1
        height: column.height
        z: 1
        color: grip.containsMouse || grip.pressed ? theme.foreground : Qt.alpha(theme.foreground, 0.1)

        MouseArea {
            id: grip
            // Extend the hit target into the column this divider resizes.
            x: view.LayoutMirroring.enabled ? 0 : divider.width - width
            width: 7
            height: divider.height
            hoverEnabled: true
            cursorShape: Qt.SplitHCursor
            preventStealing: true
            property real pressX: 0
            property real pressWidth: 0
            property real scrollOffset: 0

            onPressed: mouse => {
                flick.cancelFlick()
                const most = flick.contentWidth - flick.width
                scrollOffset = view.LayoutMirroring.enabled ? most - flick.contentX : flick.contentX
                pressX = mapToItem(flick, mouse.x, mouse.y).x
                pressWidth = divider.column.width
                view.resizing = true
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return
                const delta = mapToItem(flick, mouse.x, mouse.y).x - pressX
                const width = Math.max(divider.minimumWidth,
                                       Math.round(pressWidth + (view.LayoutMirroring.enabled ? -delta : delta)))
                if (width === divider.column.width)
                    return
                divider.resized(width)
                // Keep the divider under the pointer after the row relayouts.
                row.forceLayout()
                Qt.callLater(view.restoreResizeOffset, scrollOffset)
            }
            onReleased: view.resizing = false
            onCanceled: view.resizing = false
        }
    }
    // Files dropped in a column land in the folder it shows. It lies over
    // the whole column, under its items, rather than in the list's content,
    // which ends at its last item.
    component ColumnDrop: FolderDrop { parent: items; anchors.fill: parent; z: -1 }
    // Where the first item would be, lined up with the names.
    component ColumnEmpty: FolioText {
        required property Item column
        readonly property int nameInset: 14 + Math.round(20 * theme.textScale) + 12
        x: LayoutMirroring.enabled ? column.width - width - nameInset : nameInset
        y: 8
        width: Math.max(0, column.width - nameInset - 14)
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.Wrap
        color: theme.secondaryForeground
    }

    Flickable {
        id: flick
        anchors.fill: parent
        clip: true
        acceptedButtons: Qt.NoButton
        // Room to scroll the hidden columns out of sight even when the rest
        // would fit.
        contentWidth: Math.max(width, row.width, view.hiddenWidth + width)
        contentHeight: height
        boundsBehavior: Flickable.StopAtBounds
        flickDeceleration: 1800
        maximumFlickVelocity: 5000
        KineticScroll { target: flick; horizontal: true }
        onContentXChanged: if (!view.revealing) view.loadColumns()
        onContentWidthChanged: view.revealEnd(false)
        onWidthChanged: view.revealEnd(false)
        ScrollBar.horizontal: FolioScrollBar { }

        Row {
            id: row
            // A Row isn't placed by its Flickable, so it's moved to the right
            // edge by hand when mirrored.
            x: LayoutMirroring.enabled ? parent.width - width : 0
            height: flick.height
            // Keep revealing the newest column even when flick.contentWidth is
            // clamped to width or hiddenWidth + width and doesn't change.
            onWidthChanged: view.revealEnd(false)

            // The folders on the way here, each showing which way the trail goes.
            Repeater {
                id: ancestors
                model: trail
                Row {
                    id: ancestor
                    required property string path
                    required property string next
                    property bool shown: false
                    width: column.width + ancestorDivider.width
                    height: row.height

                    FileListView {
                        id: column
                        width: view.widthFor(ancestor.path)
                        height: parent.height
                        model: folderLoader.item
                        property bool revealed: false
                        Loader {
                            id: folderLoader
                            visible: false
                            active: ancestor.shown
                            onLoaded: column.revealNext()
                            sourceComponent: FolderModel {
                                path: ancestor.path
                                showHidden: backend.folder.showHidden
                                sortMode: { backend.sortsRevision; return backend.sortOf(ancestor.path) }
                                filter: backend.folder.filter
                                onLoaded: column.revealNext()
                            }
                        }
                        // Names sort by the language's alphabet.
                        Connections {
                            target: translator
                            function onChanged() { if (column.model) column.model.reload() }
                        }
                        function revealNext() {
                            if (!model || model.count === 0 || height <= 0)
                                return
                            forceLayout()
                            positionViewAtIndex(Math.max(0, model.indexOf(ancestor.next)), ListView.Contain)
                            revealed = true
                        }
                        onHeightChanged: if (!revealed) revealNext()
                        ColumnDrop { items: column; folder: ancestor.path }
                        TapHandler {
                            acceptedButtons: Qt.RightButton
                            onTapped: (point) => {
                                const index = column.indexAt(point.position.x, point.position.y)
                                view.contextMenu(index >= 0 ? column.model.get(index) : null, ancestor.path, point.scenePosition)
                            }
                        }
                        Connections {
                            target: ancestor
                            function onNextChanged() { column.revealNext() }
                        }
                        delegate: FileRow {
                            width: column.width
                            chevron: true
                            trail: name === ancestor.next
                            onClicked: { here.forceActiveFocus(); isDir ? backend.navigate(path) : backend.showItem(path) }
                            onActivated: backend.open(path)
                        }
                    }
                    Divider {
                        id: ancestorDivider
                        column: column
                        onResized: width => view.setWidth(ancestor.path, width)
                    }
                }
            }

            // The folder being shown: its selection is the window's.
            FileListView {
                id: here
                function letGo() { view.letGo() }
                width: view.widthFor(backend.path)
                height: row.height
                focus: true
                // Arrow keys go through Selecting so Ctrl/Alt/Meta combos aren't taken by ListView.
                keyNavigationEnabled: false
                // No cursor of its own to start with: the pane puts it back
                // where the last view had it, and one on the first item would
                // select that instead.
                currentIndex: -1
                highlightFollowsCurrentItem: false
                model: backend.folder

                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => view.contextMenu(selecting.menuAt(point), backend.path, point.scenePosition)
                }
                Band { view: here; rowHeight: view.rowHeight }
                ColumnDrop { items: here; folder: backend.path }

                Keys.onPressed: (event) => selecting.page(event) || selecting.stepList(event)
                // Into a folder is the way the columns grow: leftward, when
                // mirrored.
                Keys.onRightPressed: (event) => {
                    if (!selecting.plain(event)) { event.accepted = false; return }
                    view.LayoutMirroring.enabled ? backend.goUp() : view.enter()
                }
                Keys.onLeftPressed: (event) => {
                    if (!selecting.plain(event)) { event.accepted = false; return }
                    view.LayoutMirroring.enabled ? view.enter() : backend.goUp()
                }

                delegate: FileRow {
                    width: here.width
                    chevron: true
                    current: selected
                    onClicked: (modifiers) => { selecting.click(index, modifiers); here.forceActiveFocus() }
                    onActivated: backend.open(path)
                }

                ColumnEmpty {
                    column: here
                    readonly property bool searching: backend.folder.loading && backend.folder.query.length > 0
                    visible: here.count === 0 && (!backend.folder.loading || searching) && backend.folder.error.length === 0
                    text: searching ? qsTr("Searching…")
                        : backend.folder.query ? qsTr("No matches")
                        : plugins.views[backend.path] && plugins.views[backend.path].empty ? plugins.views[backend.path].empty : qsTr("Empty")
                }
            }
            Divider {
                column: here
                onResized: width => view.setWidth(backend.path, width)
            }

            // A look inside the selected folder; clicking in it goes there.
            FileListView {
                id: inside
                width: view.widthFor(view.selected.path ?? "")
                height: row.height
                visible: view.selected.isDir === true
                onVisibleChanged: Qt.callLater(row.forceLayout)
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => {
                        const index = inside.indexAt(point.position.x, point.position.y)
                        view.contextMenu(index >= 0 ? inside.model.get(index) : null, view.selected.path, point.scenePosition)
                    }
                }
                model: FolderModel {
                    id: insideFolder
                    path: view.selected.isDir === true ? view.selected.path : ""
                    showHidden: backend.folder.showHidden
                    sortMode: { backend.sortsRevision; return backend.sortOf(insideFolder.path) }
                    filter: backend.folder.filter
                }
                Connections {
                    target: translator
                    function onChanged() { insideFolder.reload() }
                }
                ColumnDrop { items: inside; folder: view.selected.path ?? "" }
                delegate: FileRow {
                    width: inside.width
                    chevron: true
                    onClicked: { here.forceActiveFocus(); backend.showItem(path) }
                    onActivated: backend.open(path)
                }

                ColumnEmpty {
                    column: inside
                    visible: inside.count === 0 && !inside.model.loading
                    text: inside.model.error.length > 0 ? inside.model.error : qsTr("Empty")
                }
            }
            Divider {
                column: inside
                visible: inside.visible
                onResized: width => view.setWidth(view.selected.path, width)
            }

            // The selected file's details, where a folder would show what's
            // inside, filling the rest of the width. Loaded by URL so
            // PreviewPane isn't compiled until a file is selected, and
            // omitted when the viewport can't fit both the active column and
            // a readable preview.
            Loader {
                id: detailsColumn
                active: view.detailsFit && !!view.detailsPane && view.selected.path !== undefined && view.selected.isDir !== true
                visible: active
                onVisibleChanged: Qt.callLater(row.forceLayout)
                width: view.detailsWidth
                height: row.height
                source: "PreviewPane.qml"
                onLoaded: item.folderPane = Qt.binding(() => view.detailsPane)
                // Unloading while `opensWith` has focus leaves activeFocus on
                // this FocusScope; hand it back to the active column.
                onActiveChanged: if (!active && view.activeFocus && !here.activeFocus) view.focusView()

                Divider {
                    column: detailsColumn
                    x: view.LayoutMirroring.enabled ? 0 : detailsColumn.width - width
                    minimumWidth: view.minDetailsWidth
                    onResized: width => view.previewWidth = width
                }
            }
            Connections {
                target: detailsColumn.item
                function onFinished() { view.focusView() }
            }
        }
    }
}
