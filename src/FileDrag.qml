import QtQuick

// The drag of files out of a view. It's the window's rather than the row's
// or tile's it began on, so it outlives them: a folder that springs open
// under the drag replaces the view the drag started in.
Item {
    id: source

    // The files as a URI list, the picture that follows the pointer, and
    // where on it the pointer holds.
    function start(uriList, picture, hotSpot) {
        Drag.mimeData = { "text/uri-list": uriList }
        // Cleared first: Qt (6.12) reloads a new picture at the size of the
        // one before, which for a grab only warns ("Ignoring sourceSize").
        Drag.imageSource = ""
        Drag.imageSource = picture
        Drag.hotSpot = hotSpot
        starter.start()
    }

    // Dragged, a file is one for the sidebar, a folder or another app.
    // MoveAction is intentionally omitted so Qt Quick's automatic drag
    // doesn't default to moving files on drops into external applications.
    Drag.dragType: Drag.Automatic
    Drag.supportedActions: Qt.CopyAction | Qt.LinkAction

    // Qt runs the whole drag inside the change to active. That's done from
    // here, not from the handler of a row that may be gone before it ends.
    Timer {
        id: starter
        interval: 0
        onTriggered: source.Drag.active = true
    }
}
