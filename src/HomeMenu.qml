import QtQuick

// The menu of Home in the sidebar, on its row or on its section's label:
// whether home's folders are listed under it, or Home is one row beside
// Recents and Trash, with its folders pinned like any others.
FolioMenu {
    id: homeMenu

    function show(near, at) {
        openAt(near, at)
        currentIndex = 0
    }

    FolioMenuItem {
        text: places.homeAsRow ? qsTr("Show Folders") : qsTr("Hide Folders")
        onTriggered: places.homeAsRow = !places.homeAsRow
    }
}
