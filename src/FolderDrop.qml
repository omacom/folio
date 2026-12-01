import QtQuick

// Takes files dropped on a view's empty space into its folder, lighting up
// while they hover. A folder item in the view takes drops on itself first;
// where it refuses one (it's the folder being dropped, or the one the drop
// is already in), this refuses too, rather than catching the drop as it
// falls through and landing it in this folder instead.
DropArea {
    id: area

    property string folder
    // The list or grid whose items lie over this area.
    property Item items
    // Keep the drop area registered while dragging over this folder so moving
    // across a subfolder doesn't make Qt ignore the backdrop for the rest of
    // the drag; `acceptable` tracks whether the pointer itself is on empty
    // space and drives the highlight.
    property bool acceptable: false

    function canDropHere(drag) {
        return !!drag && !!items && !!items.contentItem && typeof items.itemAt === "function"
            && fileOps.canDrop(drag.urls, folder)
    }

    function overFolder(drag) {
        const at = area.mapToItem(items.contentItem, drag.x, drag.y)
        const item = items.itemAt(at.x, at.y)
        return !!(item && item.isDir)
    }

    function updateDrag(drag) {
        const can = canDropHere(drag)
        acceptable = can && !overFolder(drag)
        drag.accepted = can
    }

    keys: ["text/uri-list"]
    onContainsDragChanged: if (!containsDrag) acceptable = false
    onEntered: (drag) => updateDrag(drag)
    onPositionChanged: (drag) => updateDrag(drag)
    onExited: acceptable = false
    onDropped: (drop) => {
        acceptable = false
        if (!canDropHere(drop) || overFolder(drop))
            return
        fileOps.dropInto(drop.urls, folder)
        drop.accept(drop.supportedActions & Qt.MoveAction ? Qt.MoveAction : drop.proposedAction)
    }

    Rectangle {
        anchors.fill: parent
        anchors.margins: 2
        visible: area.containsDrag && area.acceptable
        color: Qt.alpha(theme.accent, 0.05)
        border.width: 2
        border.color: theme.accent
        radius: Math.min(6, theme.radius)
    }
}
