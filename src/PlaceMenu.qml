import QtQuick

// The menu of a folder in the sidebar's Home or Pinned section: Rename…,
// Hide (taking it out of Home, until Show in Home in its own menu puts it
// back) or Unpin, and Trash, which with Shift held becomes Delete… (for
// good, after asking).
FolioMenu {
    id: menu

    // The sidebar's row for the folder: {name, path}, and whether it's
    // pinned rather than one of home's own.
    property var place: ({})
    property bool pinned: false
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
        waitingForShiftRelease = ignoreInitialShift === true && fileOps.shiftHeld()
        shifted = !waitingForShiftRelease && fileOps.shiftHeld()
        openAt(near, at)
        currentIndex = 0
    }

    // Shift can go down or up anywhere while the menu's open, so it's checked
    // a few times a second rather than through key events.
    property bool shifted: false
    property bool waitingForShiftRelease: false
    Timer {
        interval: 50
        repeat: true
        running: menu.visible
        onTriggered: {
            const down = fileOps.shiftHeld()
            if (menu.waitingForShiftRelease) {
                if (!down)
                    menu.waitingForShiftRelease = false
                menu.shifted = false
            } else {
                menu.shifted = down
            }
        }
    }

    FolioMenuItem {
        text: qsTr("Rename…")
        onTriggered: menu.renameRequested(menu.place.path)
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
    MenuLine { }
    FolioMenuItem {
        text: menu.shifted ? qsTr("Delete…") : qsTr("Trash")
        onTriggered: menu.shifted ? menu.deleteRequested(menu.place.path) : menu.trashRequested(menu.place.path)
    }
}
