import QtQuick

// The menu for sidebar locations with no file or drive actions.
FolioMenu {
    id: recentMenu

    property bool tabsAvailable: false
    property bool recents: true
    property string path
    signal clearRequested()
    signal folderTabRequested(string path)

    function show(row, near, at) {
        path = row.path
        recents = row.icon === "recent"
        openAt(near, at)
        currentIndex = recents ? 0 : 1
    }

    FolioMenuItem {
        shown: recentMenu.recents
        text: qsTr("Clear Recents")
        onTriggered: recentMenu.clearRequested()
    }
    FolioMenuItem {
        shown: recentMenu.tabsAvailable
        text: qsTr("Open in New Tab")
        onTriggered: recentMenu.folderTabRequested(recentMenu.path)
    }
}
