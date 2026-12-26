import QtQuick

// The menu of a folder in the sidebar's Home or Pinned section: Rename…,
// Hide (taking it out of Home, until Show in Home in its own menu puts it
// back) or Unpin, and Trash, which with Shift held becomes Delete… (for
// good, after asking). A pinned server is an address, not a folder: it has
// Unmount, while it's mounted, Unpin and the moves, and nothing is done to
// its files.
FolioMenu {
    id: menu
    trackShift: true

    // The sidebar's row for the folder: {name, path}, and whether it's
    // pinned rather than one of home's own.
    property var place: ({})
    property bool pinned: false
    readonly property bool server: place.remote === true
    readonly property int pinIndex: pinned ? places.pinned.findIndex(pin => pin.path === place.path) : -1

    signal renameRequested(string path)
    signal trashRequested(string path)
    signal deleteRequested(string path)
    signal movePinRequested(string path, string destination)

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside the row, with its first entry already highlighted. When opened
    // via Shift+F10, ignore the Shift key that opened the menu until it is
    // released and pressed again.
    function show(row, isPinned, near, at, ignoreInitialShift) {
        place = row
        pinned = isPinned
        syncShift(ignoreInitialShift)
        openAt(near, at)
        currentIndex = !server ? 0 : place.mounted ? 1 : 2
    }

    FolioMenuItem {
        shown: !menu.server
        text: qsTr("Rename…")
        onTriggered: menu.renameRequested(menu.place.path)
    }
    FolioMenuItem {
        shown: menu.server && menu.place.mounted === true
        text: qsTr("Unmount")
        onTriggered: places.unmountServer(menu.place.path)
    }
    FolioMenuItem {
        text: menu.pinned ? qsTr("Unpin") : qsTr("Hide")
        onTriggered: menu.pinned ? places.unpin(menu.place.path) : places.hideFromHome(menu.place.path)
    }
    FolioMenuItem {
        shown: menu.pinned && places.pinned.length > 1
        enabled: menu.pinIndex > 0
        text: qsTr("Move Up")
        onTriggered: menu.movePinRequested(menu.place.path, places.pinned[menu.pinIndex - 1].path)
    }
    FolioMenuItem {
        shown: menu.pinned && places.pinned.length > 1
        enabled: menu.pinIndex >= 0 && menu.pinIndex < places.pinned.length - 1
        text: qsTr("Move Down")
        onTriggered: menu.movePinRequested(menu.place.path, places.pinned[menu.pinIndex + 1].path)
    }
    MenuLine { shown: !menu.server }
    FolioMenuItem {
        shown: !menu.server
        text: menu.shifted ? qsTr("Delete…") : qsTr("Trash")
        onTriggered: menu.shifted ? menu.deleteRequested(menu.place.path) : menu.trashRequested(menu.place.path)
    }
}
