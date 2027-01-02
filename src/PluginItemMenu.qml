import QtQuick

// The menu of a plugin item in the sidebar: Open, Connect as… for SFTP mounts
// whose username can be chosen, and Remove from the sidebar for opened rows.
FolioMenu {
    id: menu

    property var item: ({})
    readonly property bool canChooseUser: !!item.path && plugins.canChooseMountUser(item.path)

    signal openRequested(var item)
    signal connectAsRequested(var item)

    function show(row, near, at) {
        item = row || ({})
        openAt(near, at)
        currentIndex = 0
    }

    FolioMenuItem {
        text: qsTr("Open")
        onTriggered: menu.openRequested(menu.item)
    }
    FolioMenuItem {
        shown: menu.canChooseUser
        text: qsTr("Connect as…")
        onTriggered: menu.connectAsRequested(menu.item)
    }
    MenuLine { shown: !!menu.item.forgettable }
    FolioMenuItem {
        shown: !!menu.item.forgettable
        text: qsTr("Remove from the sidebar")
        onTriggered: plugins.forget(menu.item.plugin, menu.item.id)
    }
}
