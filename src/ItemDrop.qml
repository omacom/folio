import QtQuick

// Files dropped on a folder (a row, a tile or a sidebar place) land inside it,
// or in the trash when `trashes` is set. Holding files over a folder springs it
// open after a second, blinking its highlight on the way.
DropArea {
    id: area

    // The folder files drop into (empty disables folder drops).
    property string folder: ""
    // Trash takes dropped files instead of moving them into a folder, and never
    // springs open.
    property bool trashes: false
    // Which pane's file work handles the drop (the sidebar follows the active pane).
    property var ops: fileOps

    // Highlight for the drag, off during SpringOpen's blinks.
    readonly property bool lit: containsDrag && spring.lit
    signal opened()

    anchors.fill: parent
    enabled: folder.length > 0 || trashes
    keys: ["text/uri-list"]

    onEntered: (drag) => {
        drag.accepted = trashes ? drag.hasUrls : ops.canDrop(drag.urls, folder)
    }
    onDropped: (drop) => {
        if (trashes) {
            if (!drop.hasUrls)
                return
            ops.trash(ops.localPaths(drop.urls))
        } else {
            if (!ops.canDrop(drop.urls, folder))
                return
            ops.dropInto(drop.urls, folder)
        }
        drop.accept(drop.supportedActions & Qt.MoveAction ? Qt.MoveAction : drop.proposedAction)
    }

    SpringOpen {
        id: spring
        held: area.containsDrag && !area.trashes
        onOpened: area.opened()
    }
}
