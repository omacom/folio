import QtQuick

// The orders a folder can be in, plus whether folders group ahead of files
// (off by default, like macOS Finder). Ctrl+S steps through the orders from the keyboard.
FolioMenu {
    id: menu

    // The pane's, so sort order definitions live in one place.
    property var orders: []
    // The backend of the pane whose folder it sorts.
    property var target: backend

    Instantiator {
        model: menu.orders
        delegate: FolioMenuItem {
            required property var modelData
            text: modelData.label
            checked: menu.target.folder.sortMode === modelData.mode || menu.target.folder.sortMode === modelData.reverse
            onTriggered: menu.target.chooseSort(modelData.mode)
        }
        onObjectAdded: (index, object) => menu.insertItem(index, object)
        onObjectRemoved: (index, object) => menu.removeItem(object)
    }

    MenuLine { }

    FolioMenuItem {
        text: qsTr("Folders first")
        checked: !!menu.target.folder.foldersFirst
        onTriggered: menu.target.setFoldersFirst(!menu.target.folder.foldersFirst)
    }
}
