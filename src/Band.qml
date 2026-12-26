import QtQuick

// Rubber-band selection: press on empty space and drag a rectangle over
// items to select them (with Ctrl or Alt, add them to what's selected). A click
// on empty space without dragging clears the selection.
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

    // The mouse stays in the viewport. Measure the band from the first row
    // so its start stays with the files as they scroll out of sight.
    readonly property real scrollY: view.contentY - view.originY
    readonly property real pointerY: Math.max(0, Math.min(height, mouseY))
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

    parent: view
    anchors.fill: parent
    z: -1
    acceptedButtons: Qt.LeftButton

    function hit(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height
    }

    onPressed: (mouse) => {
        // Presses on an item belong to the item (select, drag it away);
        // the padding around a tile is empty space.
        const i = view.indexAt(mouse.x + view.contentX, mouse.y + view.contentY)
        if (i >= 0 && hit(rectOf(i), Qt.rect(mouse.x, mouse.y + scrollY, 0, 0))) {
            mouse.accepted = false
            return
        }
        if (ownsSelection)
            view.forceActiveFocus()
        active = true
        start = Qt.point(mouse.x, mouse.y + scrollY)
        end = start
        dragging = false
        adding = (mouse.modifiers & (Qt.AltModifier | Qt.ControlModifier)) !== 0
        before = []
        if (adding && folder.selectedCount > 0)
            for (let i = 0; i < view.count; ++i)
                if (folder.isSelected(i))
                    before.push(i)
    }
    onPositionChanged: updateSelection()
    onScrollYChanged: if (dragging) updateSelection()

    function updateSelection() {
        if (!active)
            return
        if (!dragging && Math.abs(mouseX - start.x) + Math.abs(mouseY + scrollY - start.y) < 6)
            return
        dragging = true
        end = Qt.point(mouseX, pointerY + scrollY)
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
    }

    // Keep scrolling even when the mouse rests at the edge. Move faster
    // closer to the edge, at most 12 pixels per tick even outside the view.
    Timer {
        interval: 16
        repeat: true
        readonly property real step: {
            if (!band.dragging)
                return 0
            const edge = Math.min(24, band.height / 2)
            if (band.pointerY < edge && !band.view.atYBeginning)
                return (band.pointerY - edge) / 2
            if (band.pointerY > band.height - edge && !band.view.atYEnd)
                return (band.pointerY - band.height + edge) / 2
            return 0
        }
        running: step !== 0
        onTriggered: {
            const view = band.view
            const top = view.originY - view.topMargin
            const bottom = view.originY + view.contentHeight + view.bottomMargin - view.height
            view.contentY = Math.max(top, Math.min(bottom, view.contentY + step))
        }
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
        y: Math.min(band.start.y, band.end.y) - band.scrollY
        width: Math.abs(band.end.x - band.start.x)
        height: Math.abs(band.end.y - band.start.y)
        color: Qt.alpha(theme.accent, 0.12)
        border.width: 1
        border.color: theme.accent
    }
}
