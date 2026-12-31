import QtQuick

// Files dropped between two items of a view in the "custom" order go right
// there, and in the empty space after the last one, last. It lies over the
// view but takes only the edges of its items: the middle of a folder still
// opens it to the drop, as ItemDrop does.
DropArea {
    id: area

    property string folder
    property Item view
    property bool grid: false
    readonly property var listing: view ? view.model : null
    property var slot: null

    parent: view
    anchors.fill: parent
    z: 5
    enabled: !!listing && listing.sortMode === "custom" && listing.placeable === true && listing.path === folder
    keys: ["text/uri-list"]

    // The last item, when (x, y) is in the empty space after it.
    function lastBefore(x, y) {
        const last = view.itemAtIndex(view.count - 1)
        if (!last || y < last.y)
            return null
        const past = view.effectiveLayoutDirection === Qt.RightToLeft ? x < last.x : x >= last.x + last.width
        return y >= last.y + last.height || (grid && past) ? last : null
    }

    // What's held over the view, once taken: the places it can't stay in are
    // left to what's under them.
    property var held: []

    // Which item (x, y) is at the edge of, and which side of it, when `urls`
    // can go there.
    function slotAt(x, y, urls) {
        if (!view || !view.contentItem)
            return null
        const at = area.mapToItem(view.contentItem, x, y)
        const under = view.itemAt(at.x, at.y)
        const item = under || lastBefore(at.x, at.y)
        if (!item || !item.path || item.depth > 0)
            return null
        let along = grid ? (at.x - item.x) / item.width : (at.y - item.y) / item.height
        const mirrored = grid && view.effectiveLayoutDirection === Qt.RightToLeft
        if (mirrored)
            along = 1 - along
        const edge = item.isDir ? 0.28 : 0.5
        const after = !under || along >= 1 - edge
        if (along > edge && !after)
            return null
        // After an open folder come its own items, not this folder's.
        if (after && item.expanded === true)
            return null
        if (urls.length > 0 && !listing.fits(urls, item.path, after))
            return null
        const corner = view.contentItem.mapToItem(area, item.x, item.y)
        return { path: item.path, name: item.path.slice(item.path.lastIndexOf("/") + 1), after: after,
                 x: grid ? corner.x + (after !== mirrored ? item.width : 0) : corner.x,
                 y: grid ? corner.y : corner.y + (after ? item.height : 0),
                 length: grid ? item.height : item.width }
    }

    containmentMask: QtObject {
        function contains(point: point) : bool {
            return point.x >= 0 && point.y >= 0 && point.x < area.width && point.y < area.height
                && area.slotAt(point.x, point.y, area.held) !== null
        }
    }

    function takes(drag) {
        return drag.hasUrls && (listing.holds(drag.urls) || fileOps.canDrop(drag.urls, folder))
    }

    // From another folder, what a drop would do is said as in FolderDrop.
    property bool hinting: false
    function letGo() {
        slot = null
        held = []
        if (hinting)
            fileOps.leaveDrop(folder)
        hinting = false
    }
    function hover(drag) {
        const at = takes(drag) ? slotAt(drag.x, drag.y, drag.urls) : null
        drag.accepted = at !== null
        if (!drag.accepted) {
            letGo()
            return
        }
        slot = at
        held = drag.urls
        if (!hinting && !listing.holds(drag.urls)) {
            hinting = true
            fileOps.hoverDrop(drag.urls, folder)
        }
    }
    onEntered: (drag) => hover(drag)
    onPositionChanged: (drag) => hover(drag)
    onExited: letGo()
    onEnabledChanged: letGo()
    onFolderChanged: slot = null
    onDropped: (drop) => {
        const to = slotAt(drop.x, drop.y, drop.urls)
        letGo()
        if (!to || !takes(drop)) {
            drop.accepted = false
            return
        }
        const urls = drop.urls
        if (listing.holds(urls)) {
            const problem = listing.place(urls, to.path, to.after)
            if (problem.length > 0)
                backend.showMessage(problem)
            // Nothing moved on disk, so the source mustn't hear of a move.
            drop.accept(drop.supportedActions & Qt.CopyAction ? Qt.CopyAction : Qt.IgnoreAction)
            return
        }
        // Placed once it's here, by the name it got: it may wait its turn, or
        // be skipped or kept beside one of the same name.
        const action = fileOps.dropAt(urls, folder, listing.shownNames(), to.name, to.after,
                                      listing.foldersFirst)
        if (action === Qt.IgnoreAction) {
            drop.accepted = false
            return
        }
        const moved = action === Qt.MoveAction
        drop.accept(moved && (drop.supportedActions & Qt.MoveAction) ? Qt.MoveAction
                    : drop.supportedActions & Qt.CopyAction ? Qt.CopyAction
                    : moved ? drop.proposedAction : Qt.IgnoreAction)
    }

    // Held near the top or bottom, a long folder scrolls.
    Timer {
        interval: 16
        repeat: true
        running: area.containsDrag && area.view && area.view.contentHeight > area.height
        onTriggered: {
            const zone = 28
            const step = area.drag.y < zone ? -6 : area.drag.y > area.height - zone ? 6 : 0
            const top = area.view.originY
            const next = Math.max(top, Math.min(top + area.view.contentHeight - area.height, area.view.contentY + step))
            if (next !== area.view.contentY) {
                area.view.contentY = next
                area.slot = area.slotAt(area.drag.x, area.drag.y, area.held)
            }
        }
    }

    Rectangle {
        objectName: "orderLine"
        visible: area.containsDrag && area.slot !== null
        x: area.slot ? Math.max(0, Math.min(area.width - width, area.slot.x - (area.grid ? 1 : 0))) : 0
        y: area.slot ? Math.max(0, Math.min(area.height - height, area.slot.y - (area.grid ? 0 : 1))) : 0
        width: area.grid ? 3 : area.slot ? area.slot.length : 0
        height: area.grid ? (area.slot ? area.slot.length : 0) : 3
        color: theme.accent
    }
}
