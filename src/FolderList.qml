import QtQuick
import QtQuick.Controls

// The folder as a list, and a tree, as in the Finder: name, size and date
// (the date, then the size, step aside in a narrow window), and an arrow on
// each folder that opens it in place, its items listed under it a level
// in. No headings: the sort menu and S sort it.
FileListView {
    id: list

    function select(row, keep) { selecting.select(row, keep) }
    // A click on empty space lets go of the cursor; the pane then keeps it
    // let go of through a re-read or a switch of view.
    signal cursorLetGo()
    function letGo() { selecting.letGo(); cursorLetGo() }
    function focusView() { forceActiveFocus() }
    // The preview's ↑ and ↓: the row above or below.
    function stepRow(direction) { direction < 0 ? decrementCurrentIndex() : incrementCurrentIndex() }
    // Where the keyboard's menu (Alt+Return) opens: beside the cursor's item.
    function menuAnchor() { return currentItem }

    // Rows grow with the pane's size step, as the grid's tiles do: their
    // height and picture, not the name and details.
    property real zoom: 1
    readonly property int rowHeight: Math.round(32 * zoom * theme.textScale)
    // The rows reflow, so bring the cursor's row back into view.
    onRowHeightChanged: Qt.callLater(() => { if (currentIndex >= 0) { forceLayout(); positionViewAtIndex(currentIndex, ListView.Contain) } })

    Selecting { id: selecting; view: list; pageStep: Math.max(1, Math.floor(list.height / list.rowHeight) - 1) }
    Keys.onPressed: (event) => selecting.handleKey(event)

    Band { view: list; rowHeight: list.rowHeight }

    // → opens the selected folder in place, and on one open already steps
    // to its first item; ← closes it, or steps out to the folder the item
    // is in, and from the top goes up a folder. Where nothing opens in
    // place (a search, Recents, the trash), or when swapListRightAndReturn is
    // enabled in folio.conf, → goes into the folder. Mirrored, the other way
    // round, with the reading direction. ⏎ or a double click goes into a folder
    // anywhere (or toggles expansion in place when swapListRightAndReturn is
    // enabled).
    function toggleCurrentFolder() {
        if (currentIndex < 0)
            return false
        const item = backend.folder.get(currentIndex)
        if (!item.isDir || !backend.folder.expandable)
            return false
        backend.folder.setExpanded(currentIndex, !item.expanded)
        return true
    }
    function deeper() {
        const item = backend.folder.get(currentIndex)
        if (!item.isDir)
            return
        if (backend.swapListRightAndReturn() || !backend.folder.expandable)
            backend.navigate(item.path)
        else if (!item.expanded)
            backend.folder.setExpanded(currentIndex, true)
        else if (currentIndex + 1 < count && backend.folder.get(currentIndex + 1).depth > item.depth)
            currentIndex = currentIndex + 1
    }
    function shallower() {
        const item = backend.folder.get(currentIndex)
        if (item.expanded)
            backend.folder.setExpanded(currentIndex, false)
        else if (item.depth > 0)
            currentIndex = backend.folder.parentRow(currentIndex)
        else
            backend.goUp()
    }
    Keys.onRightPressed: (event) => {
        if (!selecting.plain(event)) { event.accepted = false; return }
        LayoutMirroring.enabled ? shallower() : deeper()
    }
    Keys.onLeftPressed: (event) => {
        if (!selecting.plain(event)) { event.accepted = false; return }
        LayoutMirroring.enabled ? deeper() : shallower()
    }
    // A folder that couldn't be opened in place says why.
    Connections {
        target: backend.folder
        function onExpandFailed(message) { backend.showMessage(message) }
    }
    // Open folders close on going to another view; coming back, the list
    // starts closed.
    Component.onDestruction: backend.folder.collapseAll()

    // Right-click on an item (selecting it) or on empty space.
    signal contextMenu(var item, string folder, point at)
    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: (point) => list.contextMenu(selecting.menuAt(point), backend.path, point.scenePosition)
    }

    focus: true
    // Arrow keys go through Selecting so Ctrl/Alt/Meta combos aren't taken by ListView.
    keyNavigationEnabled: false
    // No cursor of its own to start with: the pane puts it back where the
    // last view had it, and one on the first item would select that instead.
    currentIndex: -1
    highlightFollowsCurrentItem: false
    model: backend.folder

    delegate: FileRow {
        width: list.width
        zoom: list.zoom
        detailed: true
        tree: backend.folder.expandable
        current: selected
        cursor: ListView.isCurrentItem && !selected
        onToggled: { list.forceActiveFocus(); backend.folder.setExpanded(index, !expanded) }
        onClicked: (modifiers) => { selecting.click(index, modifiers); list.forceActiveFocus() }
        onActivated: backend.open(path)
    }
}
