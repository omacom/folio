import QtQuick

// Actions for the Recents view in the sidebar.
FolioMenu {
    id: recentMenu

    signal clearRequested()

    function show(near, at) {
        openAt(near, at)
        currentIndex = 0
    }

    FolioMenuItem {
        text: qsTr("Clear Recents")
        tip: qsTr("Clear only Folio's Recents list. Shared desktop history and recording are unchanged.")
        onTriggered: recentMenu.clearRequested()
    }
}
