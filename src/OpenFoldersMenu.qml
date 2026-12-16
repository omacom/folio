import QtQuick

// What the sidebar's list of open folders is made of, to pick from.
FolioMenu {
    id: menu

    property var openFolders

    function show(near, at) {
        openAt(near, at)
        currentIndex = 0
    }

    component Source: FolioMenuItem {
        property string source
        checked: !!menu.openFolders && menu.openFolders.sources.includes(source)
        onTriggered: menu.openFolders.offer(source, !checked)
    }

    Source { source: "windows"; text: qsTr("Files windows") }
    Source { source: "terminals"; text: qsTr("Terminals") }
}
