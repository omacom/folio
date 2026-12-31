import QtQuick
import QtQuick.Controls
import Folio 1.0

// The folder as a grid of tiles with real previews.
GridView {
    id: grid

    function select(row, keep) { selecting.select(row, keep) }
    // A click on empty space lets go of the cursor; the pane then keeps it
    // let go of through a re-read or a switch of view.
    signal cursorLetGo()
    function letGo() { selecting.letGo(); cursorLetGo() }
    function focusView() { forceActiveFocus() }
    // The preview's ↑ and ↓: the tile above or below, as the arrow keys move here.
    function stepRow(direction) { direction < 0 ? moveCurrentIndexUp() : moveCurrentIndexDown() }
    // Where the keyboard's menu (Alt+Return) opens: beside the cursor's item.
    function menuAnchor() { return currentItem }
    // Vim motions, when the pane has them on.
    property bool vimMotions: false
    readonly property alias visualMode: selecting.visualMode
    function toggleVisual() { selecting.toggleVisual() }
    function exitVisual(narrow) { selecting.exitVisual(narrow) }
    function jumpFirst() { selecting.jumpFirst() }
    function jumpLast() { selecting.jumpLast() }
    function halfPage(direction) { selecting.halfPage(direction) }

    // A page is the rows in sight, less one, a whole row at a time.
    Selecting { id: selecting; view: grid; pageStep: Math.max(1, Math.floor(grid.height / grid.cellHeight) - 1) * Math.max(1, grid.columns) }
    Keys.onPressed: (event) => {
        if (selecting.page(event))
            return
        if (selecting.toggleAtCursor(event))
            return
        if (grid.vimMotions && !(event.modifiers & selecting.commandModifiers)) {
            // Mirrored, the next item is to the left.
            const ahead = grid.effectiveLayoutDirection === Qt.RightToLeft ? -1 : 1
            const shift = (event.modifiers & Qt.ShiftModifier) !== 0
            const vimStep = event.key === Qt.Key_H ? -ahead
                          : event.key === Qt.Key_L ? ahead
                          : event.key === Qt.Key_K ? -grid.columns
                          : event.key === Qt.Key_J ? grid.columns
                          : 0
            if (vimStep !== 0) {
                selecting.step(vimStep, shift)
                event.accepted = true
                return
            }
        }
        selecting.stepGrid(event)
    }

    Band {
        view: grid
        // Mirrored, the first column is on the right, flush with the edge
        // (the columns may not fill the width exactly).
        rectOf: (i) => {
            const c = i % grid.columns
            const x = grid.effectiveLayoutDirection === Qt.RightToLeft ? grid.width - (c + 1) * grid.cellWidth : c * grid.cellWidth
            return Qt.rect(x + 14, Math.floor(i / grid.columns) * grid.cellHeight + 12,
                           grid.cellWidth - 28, grid.cellHeight - 24)
        }
        rangeFor: (area) => {
            const firstRow = Math.max(0, Math.floor(area.y / grid.cellHeight))
            const lastRow = Math.floor((area.y + area.height) / grid.cellHeight)
            return [firstRow * grid.columns, Math.min(grid.count - 1, (lastRow + 1) * grid.columns - 1)]
        }
    }

    // Right-click on an item (selecting it) or on empty space.
    signal contextMenu(var item, string folder, point at)
    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: (point) => grid.contextMenu(selecting.menuAt(point), backend.path, point.scenePosition)
    }

    clip: true
    focus: true
    // Arrow keys go through Selecting so Ctrl/Alt/Meta combos aren't taken by GridView.
    keyNavigationEnabled: false
    // No cursor of its own to start with: the pane puts it back where the
    // last view had it, and one on the first item would select that instead.
    currentIndex: -1
    // Pressing and dragging picks up a file (to pin it, or drop it in another
    // app) or draws a band, rather than flicking; the wheel and touchpad
    // still scroll, which turning the view's interactive off would stop too.
    acceptedButtons: Qt.NoButton
    boundsBehavior: Flickable.StopAtBounds
    flickDeceleration: 1800
    maximumFlickVelocity: 5000
    KineticScroll { target: grid }
    // No cache buffer, as in FileListView.
    cacheBuffer: 0
    // Tiles scrolled out are reused for incoming items when scrolling large grids.
    reuseItems: true
    model: backend.folder
    // Tiles grow with the zoom; the name and details under them don't. A
    // narrow pane (one side of a split) caps it at a tile its width holds.
    property real zoom: 1
    readonly property real tileZoom: Math.max(0.5, Math.min(zoom * theme.textScale, (width - 40) / 128))
    // The rows reflow, so bring the cursor's tile back into view.
    onTileZoomChanged: Qt.callLater(() => {
        if (!grid || grid.currentIndex < 0)
            return
        grid.forceLayout()
        grid.positionViewAtIndex(grid.currentIndex, GridView.Contain)
    })
    readonly property int columns: Math.max(1, Math.floor(width / (40 + 128 * tileZoom)))
    cellWidth: Math.floor(width / columns)
    cellHeight: Math.round(48 + 52 * theme.textScale) + Math.round(92 * tileZoom)
    highlightFollowsCurrentItem: false
    ScrollBar.vertical: FolioScrollBar { }

    delegate: FileTile {
        width: grid.cellWidth
        height: grid.cellHeight
        zoom: grid.tileZoom
        current: selected
        cursor: GridView.isCurrentItem && !selected
        onClicked: (modifiers) => { selecting.click(index, modifiers); grid.forceActiveFocus() }
        onActivated: backend.open(path)
    }
}
