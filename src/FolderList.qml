import QtQuick
import QtQuick.Controls

// The folder as a list, and a tree, as in the Finder: name, size and date
// (the date, then the size, step aside in a narrow window), and an arrow on
// each folder that opens it in place, its items listed under it a level
// in. Sorted by date, it is headed in groups, as Windows does: Today,
// Yesterday, Earlier this week, Last week and on to A long time ago.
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
    onRowHeightChanged: {
        relayOut()
        Qt.callLater(() => { if (currentIndex >= 0) { forceLayout(); positionViewAtIndex(currentIndex, ListView.Contain) } })
    }

    Selecting { id: selecting; view: list; pageStep: Math.max(1, Math.floor(list.height / list.rowHeight) - 1) }
    Keys.onPressed: (event) => selecting.handleKey(event)

    // Sorted by date, the rows are headed by when they were changed. The
    // headings are ListView sections on the model's dateGroup.
    readonly property bool grouped: backend.folder.sortMode === "modified" || backend.folder.sortMode === "oldest"
    readonly property int headingHeight: Math.round(30 * theme.textScale)
    readonly property var headings: ({
        "folders": qsTr("Folders"),
        "later": qsTr("Later"),
        "today": qsTr("Today"),
        "yesterday": qsTr("Yesterday"),
        "week": qsTr("Earlier this week"),
        "lastWeek": qsTr("Last week"),
        "month": qsTr("Earlier this month"),
        "lastMonth": qsTr("Last month"),
        "year": qsTr("Earlier this year"),
        "older": qsTr("A long time ago")
    })
    section.property: grouped ? "dateGroup" : ""
    section.criteria: ViewSection.FullString
    section.delegate: Item {
        id: sectionItem
        // Qt hands headings it made before to other groups, updating
        // `section` but not a property declared here (Qt 6.12).
        readonly property string group: section
        width: list.width
        height: group ? list.headingHeight : 0
        visible: !!group
        FolioText {
            id: heading
            anchors.left: parent.left
            anchors.leftMargin: 14
            anchors.bottom: parent.bottom
            anchors.bottomMargin: Math.round(6 * theme.textScale)
            text: list.headings[sectionItem.group] || ""
            size: 12
            color: theme.accent
            font.bold: true
        }
        Rectangle {
            anchors.left: heading.right
            anchors.leftMargin: 10
            anchors.right: parent.right
            anchors.rightMargin: 14
            anchors.verticalCenter: heading.verticalCenter
            height: 1
            color: theme.secondaryForeground
            opacity: 0.3
        }
    }
    // Where each row starts once headings sit between them, for the band.
    property var rowTops: []
    function layOutRows() {
        if (!grouped) {
            rowTops = []
            return
        }
        const groups = backend.folder.dateGroups()
        const tops = new Array(groups.length)
        let y = 0
        for (let i = 0; i < groups.length; ++i) {
            if (groups[i] && (i === 0 || groups[i] !== groups[i - 1]))
                y += headingHeight
            tops[i] = y
            y += rowHeight
        }
        rowTops = tops
    }
    function relayOut() { Qt.callLater(layOutRows) }
    onGroupedChanged: relayOut()
    onHeadingHeightChanged: relayOut()
    Component.onCompleted: relayOut()
    Connections {
        target: backend.folder
        function onModelReset() { list.relayOut() }
        function onRowsInserted() { list.relayOut() }
        function onRowsRemoved() { list.relayOut() }
        function onRowsMoved() { list.relayOut() }
        function onLayoutChanged() { list.relayOut() }
        function onDataChanged() { list.relayOut() }
    }
    function rowTop(i) { return i < rowTops.length ? rowTops[i] : i * rowHeight }

    Band {
        view: list
        rowHeight: list.grouped ? 0 : list.rowHeight
        rectOf: list.grouped
            ? (i) => Qt.rect(0, list.rowTop(i), list.width, list.rowHeight)
            : (i) => Qt.rect(0, i * list.rowHeight, list.width, list.rowHeight)
        rangeFor: (area) => {
            // The first row ending below the band's top, to the last
            // starting above its bottom.
            const last = list.count - 1
            if (last < 0)
                return [0, -1]
            let lo = 0, hi = last
            while (lo < hi) {
                const mid = (lo + hi) >> 1
                if (list.rowTop(mid) + list.rowHeight <= area.y) lo = mid + 1; else hi = mid
            }
            let end = lo
            while (end < last && list.rowTop(end + 1) < area.y + area.height)
                ++end
            return [lo, end]
        }
    }

    // → opens the selected folder in place, and on one open already steps
    // to its first item; ← closes it, or steps out to the folder the item
    // is in, and from the top goes up a folder. Where nothing opens in
    // place (a search, Recents, the trash), → goes into the folder. Mirrored,
    // the other way round, with the reading direction. ⏎ or a double click
    // goes into a folder anywhere.
    function deeper() {
        const item = backend.folder.get(currentIndex)
        if (!item.isDir)
            return
        if (!backend.folder.expandable)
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
