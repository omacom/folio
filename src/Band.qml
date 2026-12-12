import QtQuick

// Rubber-band selection: press on empty space (or, in a list, a row's open
// ground past its name: see FileRow) and drag a rectangle over
// items to select them (with Ctrl or Alt, add them to what's selected). A click
// on empty space without dragging clears the selection. Lives inside a view's
// content, so the rectangle scrolls with it.
MouseArea {
    id: band

    // The GridView or ListView, and the area each item takes in it.
    required property var view
    // The FolderModel to select in; defaults to the pane's active folder.
    // Non-active folders (e.g. the column view's preview column) emit finished
    // or clickedEmpty on release instead of managing focus and deselection here.
    property var folder: backend.folder
    readonly property bool ownsSelection: folder === backend.folder
    signal clickedEmpty(int modifiers, point scenePos)
    signal finished(var paths)
    // Uniform row height for a single-column ListView; when set, `rectOf` and
    // `rangeFor` are computed automatically.
    property int rowHeight: 0
    property var rectOf: rowHeight > 0
        ? (i) => Qt.rect(0, i * band.rowHeight, band.view.width, band.rowHeight)
        : null
    // Optional [first, last] index bounds overlapping `area`, so rubber-band
    // selection in large folders only checks items near the band.
    property var rangeFor: rowHeight > 0
        ? (area) => [
            Math.max(0, Math.floor(area.y / band.rowHeight)),
            Math.min(band.view.count - 1, Math.floor((area.y + area.height) / band.rowHeight))
        ]
        : null

    property point start
    property point end
    property bool active: false
    property bool dragging: false
    property bool adding: false
    property var before: []

    Connections {
        target: band.folder
        function onPathChanged() {
            band.active = false
            band.dragging = false
        }
    }

    Component.onCompleted: if (view.band !== undefined) view.band = band

    // A drag from a row's open ground, carried by the row (which the press
    // never gets past): `at` in the band's own coordinates.
    function begin(at, modifiers) {
        if (ownsSelection)
            view.forceActiveFocus()
        active = true
        start = at
        end = at
        dragging = false
        adding = (modifiers & (Qt.AltModifier | Qt.ControlModifier)) !== 0
        before = []
        if (adding && folder.selectedCount > 0)
            for (let i = 0; i < view.count; ++i)
                if (folder.isSelected(i))
                    before.push(i)
    }
    function drawTo(at, onScreen) {
        if (!active)
            return
        end = at
        if (!dragging && Math.abs(end.x - start.x) + Math.abs(end.y - start.y) < 6)
            return
        dragging = true
        const area = Qt.rect(Math.min(start.x, end.x), Math.min(start.y, end.y),
                             Math.abs(end.x - start.x), Math.abs(end.y - start.y))
        const rows = before.slice()
        const bounds = rangeFor ? rangeFor(area) : [0, view.count - 1]
        const first = Math.max(0, bounds[0])
        const last = Math.min(view.count - 1, bounds[1])
        // An item already in `before` may go in twice; selectRows takes
        // each once.
        for (let i = first; i <= last; ++i)
            if (hit(rectOf(i), area))
                rows.push(i)
        folder.selectRows(rows)
        // Dragging past the top or bottom edge scrolls.
        const maxScroll = Math.max(0, view.contentHeight - view.height)
        if (onScreen > view.height - 24)
            view.contentY = Math.min(maxScroll, view.contentY + 16)
        else if (onScreen < 24)
            view.contentY = Math.max(0, view.contentY - 16)
    }
    // Ends a band begun on a row: what it went over stays selected.
    function finishFromRow() {
        if (!active)
            return
        active = false
        dragging = false
        if (!ownsSelection) {
            const paths = folder.selectedPaths()
            folder.clearSelection()
            finished(paths)
        }
    }

    z: -1
    width: view.width
    height: Math.max(view.height, view.contentHeight)
    acceptedButtons: Qt.LeftButton

    function hit(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height
    }

    onPressed: (mouse) => {
        // Presses on an item belong to the item (select, drag it away);
        // the padding around a tile is empty space.
        const i = view.indexAt(mouse.x, mouse.y)
        if (i >= 0 && hit(rectOf(i), Qt.rect(mouse.x, mouse.y, 0, 0))) {
            mouse.accepted = false
            return
        }
        begin(Qt.point(mouse.x, mouse.y), mouse.modifiers)
    }
    onPositionChanged: (mouse) => {
        drawTo(Qt.point(mouse.x, mouse.y), mouse.y - view.contentY)
    }
    onReleased: (mouse) => {
        if (!active)
            return
        active = false
        const wasDragging = dragging
        dragging = false
        // A plain click on empty space lets go of the cursor too, so keys that
        // act on the cursor's item (Delete, F2, Return) have nothing to act on.
        // Holding Ctrl or Alt preserves the current selection.
        if (ownsSelection) {
            if (!wasDragging && !adding) {
                folder.clearSelection()
                view.letGo()
            }
        } else if (wasDragging) {
            const paths = folder.selectedPaths()
            folder.clearSelection()
            finished(paths)
        } else {
            clickedEmpty(mouse.modifiers, mapToItem(null, mouse.x, mouse.y))
        }
    }
    onCanceled: {
        active = false
        if (!ownsSelection && dragging)
            folder.clearSelection()
        dragging = false
    }

    Rectangle {
        visible: band.dragging
        x: Math.min(band.start.x, band.end.x)
        y: Math.min(band.start.y, band.end.y)
        width: Math.abs(band.end.x - band.start.x)
        height: Math.abs(band.end.y - band.start.y)
        color: Qt.alpha(theme.accent, 0.12)
        border.width: 1
        border.color: theme.accent
    }
}
