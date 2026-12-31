import QtQuick

// Actions for the Trash view in the sidebar. Emptying asks first, as it
// can't be undone, and is dimmed while there's nothing in the trash.
FolioMenu {
    id: trashMenu

    // Whether there's anything to empty, read as the menu opens.
    property bool canEmpty: false

    signal emptyTrashRequested()

    function show(near, at) {
        canEmpty = fileOps.trashCount() > 0
        openAt(near, at)
        currentIndex = 0
    }

    FolioMenuItem {
        text: qsTr("Empty Trash…")
        enabled: trashMenu.canEmpty
        onTriggered: trashMenu.emptyTrashRequested()
    }
}
