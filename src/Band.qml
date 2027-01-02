import QtQuick

// Rubber-band selection: press on empty space and drag a rectangle over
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

    // Optional (index, contentPoint) -> bool predicate returning whether a press
    // on item `index` starts an item drag rather than a rubber band. Defaults to
    // hitting `rectOf(i)`.
    property var dragHit: null
    // True in list and column views where pressing on a row's blank area should
    // select/activate the row on a plain click and start a rubber band on drag.
    property bool itemHandlesBlankClick: false
    // Extra horizontal reach outside the view into its pane margins so drags can
    // start from the margins while keeping `start`/`end`/`rectOf` in view coords.
    property int marginLeft: 0
    property int marginRight: 0

    property point start
    property point end
    property bool active: false
    property bool dragging: false
    property bool adding: false
    property int pressedItem: -1
    property string pressedItemPath: ""
    property real pressedBlankAt: 0
    property bool pressedBlankDouble: false
    property string lastBlankPath: ""
    property real lastBlankAt: 0
    property point lastBlankPos: Qt.point(0, 0)
    property bool handlingBlankTap: false
    property var before: []

    Connections {
        target: band.folder
        function onPathChanged() {
            band.active = false
            band.dragging = false
            band.pressedItem = -1
            band.pressedItemPath = ""
            band.pressedBlankAt = 0
            band.pressedBlankDouble = false
            band.lastBlankPath = ""
            band.lastBlankAt = 0
        }
        function onSelectionChanged() {
            // Invalidate prior blank-click target when another handler (row
            // TapHandler, keyboard navigation) changes selection in between.
            if (!band.handlingBlankTap) {
                band.pressedBlankDouble = false
                band.lastBlankPath = ""
                band.lastBlankAt = 0
            }
        }
    }

    z: -1
    x: -marginLeft
    width: view.width + marginLeft + marginRight
    height: Math.max(view.height, view.contentHeight)
    acceptedButtons: Qt.LeftButton

    function hit(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height
    }

    function isOnItem(i, vx, vy) {
        return i >= 0 && (dragHit
            ? dragHit(i, Qt.point(vx, vy))
            : hit(rectOf(i), Qt.rect(vx, vy, 0, 0)))
    }

    function handleBlankTap(item, modifiers, scenePos, isDouble, pressedAt) {
        const path = item.path !== undefined ? item.path : ""
        handlingBlankTap = true
        try {
            if (modifiers === Qt.NoModifier && isDouble && item.activateBlank) {
                lastBlankPath = ""
                lastBlankAt = 0
                item.activateBlank(scenePos)
            } else {
                lastBlankPath = modifiers === Qt.NoModifier ? path : ""
                lastBlankAt = lastBlankPath !== "" ? pressedAt : 0
                lastBlankPos = scenePos
                item.clickBlank(modifiers, scenePos)
            }
        } finally {
            handlingBlankTap = false
        }
    }

    function beginPress(mouse, fromDoubleClick) {
        const vx = mouse.x - marginLeft
        // Presses on an item's drag area belong to the item (select, drag it away);
        // blank space on a row, tile padding, and view margins start a band.
        const i = view.indexAt(vx, mouse.y)
        if (isOnItem(i, vx, mouse.y)) {
            mouse.accepted = false
            return
        }
        if (ownsSelection)
            view.forceActiveFocus()
        active = true
        const blankDelegate = itemHandlesBlankClick && i >= 0 ? view.itemAtIndex(i) : null
        pressedItem = blankDelegate ? i : -1
        pressedItemPath = blankDelegate && blankDelegate.path !== undefined ? blankDelegate.path : ""
        const pressScene = mapToItem(null, mouse.x, mouse.y)
        const now = Date.now()
        pressedBlankAt = pressedItemPath !== "" ? now : 0
        const sameBlankPress = pressedItemPath !== "" && pressedItemPath === lastBlankPath
            && mouse.modifiers === Qt.NoModifier
            && Math.hypot(pressScene.x - lastBlankPos.x, pressScene.y - lastBlankPos.y)
                <= Math.max(Qt.styleHints.mouseDoubleClickDistance, 1)
        pressedBlankDouble = sameBlankPress
            && (fromDoubleClick || (now - lastBlankAt) <= Qt.styleHints.mouseDoubleClickInterval)
        start = Qt.point(vx, mouse.y)
        end = start
        dragging = false
        adding = (mouse.modifiers & (Qt.AltModifier | Qt.ControlModifier)) !== 0
        before = []
        if (adding && folder.selectedCount > 0)
            for (let j = 0; j < view.count; ++j)
                if (folder.isSelected(j))
                    before.push(j)
    }

    onPressed: (mouse) => beginPress(mouse, false)
    // Qt delivers MouseButtonDblClick on the second press (sometimes without a
    // preceding MouseButtonPress on synthetic/X11 events). Initialize press state
    // if needed without activating on press, so dragging immediately after a
    // click draws a rubber band while releasing without dragging activates.
    onDoubleClicked: (mouse) => {
        if (!active) {
            beginPress(mouse, true)
            return
        }
        if (!dragging && pressedItem >= 0 && pressedItemPath !== ""
                && pressedItemPath === lastBlankPath && mouse.modifiers === Qt.NoModifier) {
            const pressScene = mapToItem(null, mouse.x, mouse.y)
            if (Math.hypot(pressScene.x - lastBlankPos.x, pressScene.y - lastBlankPos.y)
                    <= Math.max(Qt.styleHints.mouseDoubleClickDistance, 1))
                pressedBlankDouble = true
        }
    }
    onPositionChanged: (mouse) => {
        if (!active)
            return
        const vx = mouse.x - marginLeft
        end = Qt.point(vx, mouse.y)
        if (!dragging && Math.abs(end.x - start.x) + Math.abs(end.y - start.y) < 6)
            return
        dragging = true
        pressedBlankDouble = false
        lastBlankPath = ""
        lastBlankAt = 0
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
        const onScreen = mouse.y - view.contentY
        const maxScroll = Math.max(0, view.contentHeight - view.height)
        if (onScreen > view.height - 24)
            view.contentY = Math.min(maxScroll, view.contentY + 16)
        else if (onScreen < 24)
            view.contentY = Math.max(0, view.contentY - 16)
    }
    onReleased: (mouse) => {
        if (!active)
            return
        active = false
        const wasDragging = dragging
        const itemIndex = pressedItem
        const itemPath = pressedItemPath
        const pressedAt = pressedBlankAt
        const wasDouble = pressedBlankDouble
        dragging = false
        pressedItem = -1
        pressedItemPath = ""
        pressedBlankAt = 0
        pressedBlankDouble = false
        if (!wasDragging && itemIndex >= 0) {
            const item = view.itemAtIndex(itemIndex)
            if (item && item.clickBlank && (itemPath === "" || item.path === itemPath))
                handleBlankTap(item, mouse.modifiers, mapToItem(null, mouse.x, mouse.y), wasDouble, pressedAt)
            return
        }
        lastBlankPath = ""
        lastBlankAt = 0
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
        pressedItem = -1
        pressedItemPath = ""
        pressedBlankAt = 0
        pressedBlankDouble = false
        lastBlankPath = ""
        lastBlankAt = 0
        if (!ownsSelection && dragging)
            folder.clearSelection()
        dragging = false
    }

    Rectangle {
        visible: band.dragging
        x: Math.min(band.start.x, band.end.x) + band.marginLeft
        y: Math.min(band.start.y, band.end.y)
        width: Math.abs(band.end.x - band.start.x)
        height: Math.abs(band.end.y - band.start.y)
        color: Qt.alpha(theme.accent, 0.12)
        border.width: 1
        border.color: theme.accent
    }
}
