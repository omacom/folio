import QtQuick

// The menu of a server in the sidebar's Network section: Open (connecting
// first when it isn't), Edit… (its address and name, in Connect to
// Server), Disconnect (unmounting it, its saved password kept), Forget
// Password (unmounting it and forgetting its password, so the next time
// asks again) and Remove (all that, and out of the sidebar).
FolioMenu {
    id: menu

    // The sidebar's row for it: {name, address, kind, host, mount, path}.
    property var server: ({})

    signal openRequested(var server)
    signal editRequested(var server)

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside the row, with its first entry already highlighted.
    function show(row, near, at) {
        server = row
        openAt(near, at)
        currentIndex = 0
    }

    FolioMenuItem {
        text: menu.server.mount ? qsTr("Open") : qsTr("Connect")
        onTriggered: menu.openRequested(menu.server)
    }
    FolioMenuItem {
        text: qsTr("Edit…")
        onTriggered: menu.editRequested(menu.server)
    }
    FolioMenuItem {
        text: qsTr("Disconnect")
        enabled: !!menu.server.mount
        onTriggered: places.disconnectServer(menu.server.address)
    }
    FolioMenuItem {
        text: qsTr("Forget Password")
        onTriggered: places.forgetServerPassword(menu.server.address)
    }
    MenuLine { }
    FolioMenuItem {
        text: qsTr("Remove")
        onTriggered: places.removeServer(menu.server.address)
    }
}
