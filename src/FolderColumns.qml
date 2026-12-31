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
    readonly property int dividerWidth: 7
    readonly property int minimumFolderWidth: Math.round(120 * theme.textScale)
    property var folderWidths: ({})
    property int previewWidth: 0
    property bool resizing: false

    function widthFor(path) { return folderWidths[path] ?? columnWidth }
    function setWidth(path, width) {
        const widths = Object.assign({}, folderWidths)
        widths[path] = width
        folderWidths = widths
    }

    property real zoom: 1
    // Keep both the current folder and the selected folder's contents legible
    // in the narrower file chooser when enlarged text would otherwise push a
    // column out of view (#243), as long as two columns still fit a readable row.
    readonly property int columnWidth: {
        const preferred = Math.round(260 * theme.textScale)
        if (typeof chooser === "undefined" || !chooser || flick.width <= 1)
            return preferred
        const minReadable = 172 + Math.round(20 * zoom * theme.textScale) + Math.round(14 * theme.textScale)
        const half = Math.floor(flick.width / 2) - dividerWidth
        if (half >= minReadable)
            return Math.min(preferred, half)
        return Math.min(preferred, Math.max(minReadable, Math.floor(flick.width)))
    }
    onColumnWidthChanged: Qt.callLater(view.revealEnd, true)
    readonly property int rowHeight: Math.round(32 * zoom * theme.textScale)
    function keepCurrentInView() {
        if (here.currentIndex >= 0) {
            here.forceLayout()
            here.positionViewAtIndex(here.currentIndex, ListView.Contain)
        }
    }
    // The rows reflow, so bring the cursor's row back into view, as the list does.
    onRowHeightChanged: Qt.callLater(keepCurrentInView)
    // PreviewPane's minimum readable width, scaled with the font so scaled
    // labels and controls stay legible.
    readonly property int minDetailsWidth: Math.round(300 * theme.textScale)
    // Only show the details column when the active column and a readable
    // preview both fit in the viewport.
    readonly property int hereStep: here.width + dividerWidth
    readonly property bool detailsFit: flick.width >= hereStep + minDetailsWidth
    readonly property bool hasDetails: detailsFit && !!detailsPane
    // When showing a file's details, let the flexible details column absorb
    // the room right of the visible whole columns (ancestors + here) that fit
    // beside minDetailsWidth, aligning the viewport to whole column boundaries
    // without clipping an ancestor or leaving blank space.
    readonly property int detailsWidth: {
        if (previewWidth > 0)
            return Math.max(minDetailsWidth, previewWidth)
        const start = firstColumnBesideDetails(scrollFloor)
        return Math.max(minDetailsWidth, flick.width - (hereStart + hereStep - start))
    }
    // The pane whose selected file the details column describes.
    property var detailsPane: null
    readonly property var details: detailsColumn.item

    property bool selectingPicked: false
    property var pendingBand: null
    function select(row, keep) {
        if (pendingBand) {
            const band = pendingBand
            pendingBand = null
            if (backend.path === band.folder) {
                const rows = band.paths.map(p => backend.folder.indexOfPath(p)).filter(r => r >= 0)
                if (rows.length > 0) {
                    lastPickedPath = ""
                    selecting.select(rows[0], false)
                    backend.folder.selectRows(rows)
                    return
                }
            }
        }
        const picked = row >= 0 && lastPickedPath.length > 0 && backend.folder.get(row).path === lastPickedPath
        if (!picked)
            lastPickedPath = ""
        selectingPicked = picked
        selecting.select(row, keep)
        selectingPicked = false
    }
    signal cursorLetGo()
    function letGo() { lastPickedPath = ""; pendingBand = null; selecting.letGo(); cursorLetGo() }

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
    // 0 = none, 1 = reveal if needed, 2 = snap to canonical offset.
    property int pendingReveal: 0
    // Minimum logical scroll offset kept so clearing selection or shrinking
    // the preview column never forces Flickable to yank `here` rightward and
    // slide ancestor columns back under the pointer.
    property int scrollFloor: 0
    property real lastFrom: 0
    function startAt(path) {
        startingAt = path
        if (backend.path === path)
            started()
    }
    function started() {
        startingAt = ""
        hidden = trail.count
        reveal(true, true)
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
        if (same === 0) {
            hidden = 0
            scrollFloor = 0
        }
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
        const snap = startedNow || (navigated && same === 0)
        if (startedNow || navigated) {
            if (backend.navigating)
                pendingReveal = Math.max(pendingReveal, snap ? 2 : 1)
            else
                reveal(snap, true)
        }
    }
    onCrumbsChanged: syncTrail()
    Component.onCompleted: syncTrail()
    // Held steady while Backend::go() updates folder and breadcrumbs so
    // insideFolder and PreviewPane never flash on a transient row 0.
    property var selected: ({})
    // Value-compared key so background folder-count reloads on the same item
    // don't re-trigger reveal, and clearing selection leaves columns still.
    readonly property string selectedKey: (selected.path ?? "") + (selected.isDir === true ? "/" : "")
    onSelectedKeyChanged: if (selected.path && !pendingReveal) reveal(false, true)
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
            if (!backend.navigating && view.pendingReveal > 0) {
                const snap = view.pendingReveal === 2
                view.pendingReveal = 0
                view.reveal(snap, true)
            }
        }
    }

    // A hidden ancestor needs no listing until it is near the viewport.
    // Once shown, keep its model and scroll position just as before.
    function loadColumns() {
        if (syncingTrail || backend.navigating || flick.width <= 0)
            return
        const from = logicalFrom()
        for (let i = 0; i < ancestors.count; ++i) {
            const column = ancestors.itemAt(i)
            if (!column || column.shown) continue
            const start = trailStarts[i]
            if (trailStarts[i + 1] > from - columnWidth && start < from + flick.width + columnWidth)
                column.shown = true
        }
    }

    // Logical start of each folder in the trail, including the current one.
    readonly property var trailStarts: {
        const starts = [0]
        for (let i = 0; i + 1 < crumbs.length; ++i)
            starts.push(starts[i] + widthFor(crumbs[i].path) + dividerWidth)
        return starts
    }
    readonly property int hiddenWidth: trailStarts[Math.min(hidden, trailStarts.length - 1)]
    readonly property int hereStart: trailStarts[trailStarts.length - 1]
    // Walk back through the ancestors that still fit beside the details pane.
    function firstColumnBesideDetails(from) {
        let start = hereStart
        const earliest = hereStart + hereStep + Math.max(minDetailsWidth, previewWidth) - flick.width
        for (let i = trailStarts.length - 2; i >= hidden; --i) {
            if (start <= from || trailStarts[i] < earliest)
                break
            start = trailStarts[i]
        }
        return start
    }
    function currentFrom() {
        const most = Math.max(0, flick.contentWidth - flick.width)
        return view.LayoutMirroring.enabled ? Math.max(0, most - flick.contentX) : Math.max(0, flick.contentX)
    }
    function logicalFrom() {
        return view.LayoutMirroring.enabled ? view.lastFrom : currentFrom()
    }
    function syncMirroredX(from) {
        revealing = true
        const most = Math.max(0, flick.contentWidth - flick.width)
        flick.contentX = Math.max(0, Math.min(most, most - from))
        revealing = false
    }
    function rightSlot() {
        return view.selected.isDir === true ? inside.width + dividerWidth
             : (view.hasDetails && view.selected.path !== undefined) ? view.detailsWidth : 0
    }
    // Logical offset from the leading edge that shows `here` and its
    // right-hand slot. When a preview pane can appear beside `here`, align
    // to whole column boundaries with room for `minDetailsWidth` so alternating
    // between a folder, a file, and empty space keeps `here` stationary.
    function targetFrom() {
        if (view.hasDetails)
            return firstColumnBesideDetails(hiddenWidth)
        return Math.min(hereStart, Math.max(hiddenWidth, hereStart + hereStep + rightSlot() - flick.width))
    }
    function setFrom(from) {
        revealing = true
        const clamped = Math.max(view.hiddenWidth, Math.min(view.hereStart, Math.round(from)))
        view.scrollFloor = clamped
        const contentWidth = Math.max(flick.width, row.width, clamped + flick.width)
        const most = Math.max(0, contentWidth - flick.width)
        flick.contentX = view.LayoutMirroring.enabled ? most - clamped : clamped
        view.lastFrom = clamped
        revealing = false
        loadColumns()
    }
    function restoreResizeOffset(scrollOffset) {
        scrollFloor = Math.min(scrollFloor, hereStart)
        const most = Math.max(0, flick.contentWidth - flick.width)
        lastFrom = Math.min(scrollOffset, most)
        flick.contentX = view.LayoutMirroring.enabled ? most - lastFrom : lastFrom
        loadColumns()
    }
    // Keeps the newest columns in view (`snap = true`), or only scrolls when
    // `here` or its active right-hand column doesn't fit in the viewport
    // (`snap = false`), leaving `here` stationary when already on screen.
    function reveal(snap, forceLayout) {
        if (syncingTrail || revealing || backend.navigating || resizing || flick.width <= 0)
            return
        if (forceLayout)
            row.forceLayout()
        if (snap) {
            setFrom(targetFrom())
            return
        }
        const cur = logicalFrom()
        if (hereStart < cur - 1 || hereStart + hereStep + rightSlot() > cur + flick.width + 1) {
            setFrom(targetFrom())
            return
        }
        // Already on screen: keep the column stationary and sync scrollFloor
        // so shrinking the trail doesn't hold dead trailing space past `here`.
        revealing = true
        view.scrollFloor = Math.max(view.hiddenWidth, Math.min(view.hereStart, Math.round(cur)))
        if (view.LayoutMirroring.enabled)
            syncMirroredX(cur)
        else
            revealing = false
        loadColumns()
    }
    function revealEnd(forceLayout) { reveal(true, forceLayout) }
    function revealIfNeeded() { reveal(false, true) }
    function raiseScrollFloor() {
        scrollFloor = Math.max(scrollFloor, Math.min(hereStart, Math.floor(lastFrom)))
    }
    LayoutMirroring.onEnabledChanged: Qt.callLater(view.revealEnd, true)
    function enter() {
        if (view.selected.isDir && (insideFolder.loading || insideFolder.count > 0 || insideFolder.error.length > 0))
            backend.navigate(view.selected.path)
    }
    // Remembers an item just clicked in an ancestor or preview column so a
    // second tap at the same spot within the double-click interval still opens
    // it — even after that column becomes `here` (replacing the delegate) or
    // scrolls horizontally to make room for its preview column.
    property string lastPickedPath: ""
    property double lastPickedAt: 0
    property point lastPickedPos: Qt.point(0, 0)
    function nearLastPick(scenePos) {
        return Math.hypot(scenePos.x - lastPickedPos.x, scenePos.y - lastPickedPos.y)
            <= Math.max(Qt.styleHints.mouseDoubleClickDistance, 1)
    }
    function resumeDoubleClick(modifiers, scenePos) {
        if (modifiers !== Qt.NoModifier || !lastPickedPath || !scenePos)
            return false
        const withinTime = Date.now() - lastPickedAt <= Qt.styleHints.mouseDoubleClickInterval
        if (!withinTime || !nearLastPick(scenePos))
            return false
        const target = lastPickedPath
        lastPickedPath = ""
        here.forceActiveFocus()
        backend.open(target)
        return true
    }
    function pickItem(path, modifiers, scenePos) {
        if (resumeDoubleClick(modifiers, scenePos))
            return
        pendingBand = null
        here.forceActiveFocus()
        backend.showItem(path)
        if (!scenePos) {
            lastPickedPath = ""
            return
        }
        lastPickedPath = path
        lastPickedAt = Date.now()
        lastPickedPos = scenePos
    }
    function pickItems(folder, paths) {
        if (!folder || paths.length === 0)
            return
        // Guard against stale rows left on screen while a slow uncached preview loads.
        const prefix = folder.endsWith("/") ? folder : folder + "/"
        const inFolder = paths.filter(p => p.startsWith(prefix) && p.indexOf("/", prefix.length) < 0)
        if (inFolder.length === 0)
            return
        lastPickedPath = ""
        pendingBand = inFolder.length > 1 ? { folder: folder, paths: inFolder } : null
        here.forceActiveFocus()
        backend.showItem(inFolder[0])
        if (backend.path !== folder)
            pendingBand = null
    }
    function focusFolder(folder, modifiers, scenePos) {
        if (resumeDoubleClick(modifiers, scenePos))
            return
        if (!folder)
            return
        lastPickedPath = ""
        pendingBand = null
        here.forceActiveFocus()
        backend.navigate(folder, false)
        // Clear stale selection immediately only if navigation actually moved
        // to `folder` (prevents flashing while an uncached folder loads without
        // wiping the current selection if `folder` is no longer accessible).
        if (backend.path === folder && (here.currentIndex >= 0 || backend.folder.selectedCount > 0)) {
            backend.folder.clearSelection()
            view.letGo()
        }
    }

    component Divider: Item {
        id: divider
        required property Item column
        property int minimumWidth: view.minimumFolderWidth
        signal resized(int width)

        // Folder dividers have their own gutter, outside either list's scrollbar.
        width: view.dividerWidth
        height: column.height

        Rectangle {
            anchors.horizontalCenter: parent.horizontalCenter
            width: 1
            height: parent.height
            color: grip.containsMouse || grip.pressed ? theme.foreground : Qt.alpha(theme.foreground, 0.1)
        }

        MouseArea {
            id: grip
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.SplitHCursor
            preventStealing: true
            property real pressX: 0
            property real pressWidth: 0
            property real scrollOffset: 0

            onPressed: mouse => {
                flick.cancelFlick()
                scrollOffset = view.currentFrom()
                pressX = mapToItem(flick, mouse.x, mouse.y).x
                pressWidth = divider.column.width
                view.lastPickedPath = ""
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
                view.restoreResizeOffset(scrollOffset)
            }
            onReleased: view.resizing = false
            onCanceled: view.resizing = false
        }
    }
    // Files dropped in a column land in the folder it shows. It lies over
    // the whole column, under its items, rather than in the list's content,
    // which ends at its last item.
    component ColumnDrop: FolderDrop { parent: items; anchors.fill: parent; z: -1 }
    // Clicking empty space below the items in an ancestor column focuses that
    // folder with no selection. Placed on the column under its items so empty
    // folders and space past the last row are covered.
    component ColumnEmptyClick: MouseArea {
        required property ListView items
        required property string folder
        property point pressPos
        property bool dragged: false
        parent: items
        anchors.fill: parent
        z: -1
        acceptedButtons: Qt.LeftButton
        onPressed: (mouse) => {
            if (items.indexAt(mouse.x + items.contentX, mouse.y + items.contentY) >= 0) {
                mouse.accepted = false
                return
            }
            pressPos = Qt.point(mouse.x, mouse.y)
            dragged = false
        }
        onPositionChanged: (mouse) => {
            if (Math.hypot(mouse.x - pressPos.x, mouse.y - pressPos.y) >= Qt.styleHints.startDragDistance)
                dragged = true
        }
        onClicked: (mouse) => {
            if (!dragged)
                view.focusFolder(folder, mouse.modifiers, mapToItem(null, mouse.x, mouse.y))
        }
    }
    // Where the first item would be, lined up with the names.
    component ColumnEmpty: FolioText {
        required property Item column
        readonly property int nameInset: 14 + Math.round(20 * view.zoom * theme.textScale) + 12
        x: LayoutMirroring.enabled ? column.width - width - nameInset : nameInset
        y: 8
        width: Math.max(0, column.width - nameInset - 14)
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.Wrap
        color: theme.secondaryForeground
    }

    // Catches the second tap of a cross-column double-click if Tap 1
    // scrolled the promoted column far enough to expose blank viewport
    // space outside `row` under the pointer. Uses a MouseArea behind `flick`
    // that declines presses over `row`, so Tap 1's release on a row can never
    // trigger it.
    MouseArea {
        property point pressPos
        property bool dragged: false
        anchors.fill: parent
        z: -1
        enabled: view.lastPickedPath.length > 0
        acceptedButtons: Qt.LeftButton
        onPressed: (mouse) => {
            const x = mouse.x + flick.contentX
            if ((x >= row.x && x < row.x + row.width) || !view.nearLastPick(mapToItem(null, mouse.x, mouse.y))) {
                mouse.accepted = false
                return
            }
            pressPos = Qt.point(mouse.x, mouse.y)
            dragged = false
        }
        onPositionChanged: (mouse) => {
            if (Math.hypot(mouse.x - pressPos.x, mouse.y - pressPos.y) >= Qt.styleHints.startDragDistance)
                dragged = true
        }
        onClicked: (mouse) => {
            if (!dragged)
                view.resumeDoubleClick(mouse.modifiers, mapToItem(null, mouse.x, mouse.y))
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
        clip: true
        acceptedButtons: Qt.NoButton
        // Room to scroll the hidden columns out of sight and keep `here`
        // stationary when clearing selection or shrinking the preview column.
        contentWidth: Math.max(width, row.width, Math.max(view.hiddenWidth, view.scrollFloor) + width)
        contentHeight: height
        boundsBehavior: Flickable.StopAtBounds
        flickDeceleration: 1800
        maximumFlickVelocity: 5000
        KineticScroll { target: flick; horizontal: true }
        onContentXChanged: {
            if (view.revealing || view.syncingTrail || backend.navigating || view.resizing)
                return
            view.lastPickedPath = ""
            const from = view.currentFrom()
            view.lastFrom = from
            // Raise scrollFloor when scrolling right so a later deselection keeps
            // `here` in place, without shrinking contentWidth mid-scroll (which
            // would interrupt RTL KineticScroll wheel animations).
            // contentX can also change while Qt is applying the contentWidth
            // binding. Raise the floor after that update has finished.
            if (Math.min(view.hereStart, Math.floor(from)) > view.scrollFloor)
                Qt.callLater(view.raiseScrollFloor)
            view.loadColumns()
        }
        onContentWidthChanged: {
            // In RTL, growing or shrinking contentWidth shifts contentX = most - from;
            // keep the logical scroll offset steady instead of drifting.
            if (view.LayoutMirroring.enabled && !view.revealing && !view.syncingTrail && !backend.navigating && !view.resizing)
                view.syncMirroredX(view.lastFrom)
        }
        onWidthChanged: view.revealEnd(false)
        ScrollBar.horizontal: FolioScrollBar { }

        Row {
            id: row
            // A Row isn't placed by its Flickable, so it's moved to the right
            // edge by hand when mirrored.
            x: LayoutMirroring.enabled ? parent.width - width : 0
            height: flick.height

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
                                foldersFirst: backend.folder.foldersFirst
                                filter: backend.folder.filter
                                onLoaded: column.revealNext()
                            }
                        }
                        // Names sort by the language's alphabet.
                        Connections {
                            target: translator
                            function onChanged() { if (column.model) column.model.reload() }
                        }
                        Connections {
                            target: view
                            function onRowHeightChanged() { Qt.callLater(column.revealNext) }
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
                        ColumnEmptyClick { items: column; folder: ancestor.path }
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
                            zoom: view.zoom
                            chevron: true
                            trail: name === ancestor.next
                            onClicked: (modifiers) => view.pickItem(path, modifiers, tapScenePosition)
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
                onContentYChanged: if (!backend.navigating && !view.selectingPicked) view.lastPickedPath = ""

                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => view.contextMenu(selecting.menuAt(point), backend.path, point.scenePosition)
                }
                Band { view: here; rowHeight: view.rowHeight }
                ColumnDrop { items: here; folder: backend.path }

                Keys.onPressed: (event) => selecting.handleKey(event)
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
                    zoom: view.zoom
                    chevron: true
                    current: selected
                    cursor: ListView.isCurrentItem && !selected
                    onClicked: (modifiers) => {
                        if (view.resumeDoubleClick(modifiers, tapScenePosition))
                            return
                        view.lastPickedPath = ""
                        view.pendingBand = null
                        selecting.click(index, modifiers)
                        here.forceActiveFocus()
                    }
                    onActivated: backend.open(path)
                }

                ColumnEmpty {
                    column: here
                    readonly property bool searching: backend.folder.loading && backend.folder.query.length > 0
                    visible: here.count === 0 && (!backend.folder.loading || searching) && backend.folder.error.length === 0
                    text: searching ? qsTr("Searching…")
                        : backend.folder.query || backend.folder.narrow ? qsTr("No matches")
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
                    foldersFirst: backend.folder.foldersFirst
                    filter: backend.folder.filter
                }
                Connections {
                    target: translator
                    function onChanged() { insideFolder.reload() }
                }
                Band {
                    view: inside
                    folder: insideFolder
                    rowHeight: view.rowHeight
                    onClickedEmpty: (modifiers, scenePos) => view.focusFolder(insideFolder.path, modifiers, scenePos)
                    onFinished: (paths) => view.pickItems(insideFolder.path, paths)
                }
                ColumnDrop { items: inside; folder: view.selected.path ?? "" }
                delegate: FileRow {
                    width: inside.width
                    zoom: view.zoom
                    chevron: true
                    current: selected
                    onClicked: (modifiers) => view.pickItem(path, modifiers, tapScenePosition)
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
                active: view.hasDetails && view.selected.path !== undefined && view.selected.isDir !== true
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
                    z: 1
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
