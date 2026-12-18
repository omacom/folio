import QtQuick

// The orders a folder can be in, plus whether folders group ahead of files
// (off by default, like macOS Finder), and in the list view whether the
// Modified column shows both date and time. Ctrl+S steps through the orders
// from the keyboard.
FolioMenu {
    id: menu

    // The pane's, so sort order definitions live in one place.
    property var orders: []
    // The backend of the pane whose folder it sorts.
    property var target: backend
    // Whether the pane is showing the list view, where the Modified column lives.
    property bool listView: true

    Instantiator {
        model: menu.orders
        delegate: FolioMenuItem {
            required property var modelData
            text: modelData.label
            checked: menu.target.folder.sortMode === modelData.mode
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

    FolioMenuItem {
        shown: menu.listView
        text: qsTr("Show date and time")
        checked: !!menu.target.showDateTime
        onTriggered: menu.target.setShowDateTime(!menu.target.showDateTime)
    }
}
