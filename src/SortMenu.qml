import QtQuick

// The orders a folder can be in. Folders stay first in each; S steps
// through them from the keyboard.
FolioMenu {
    id: menu

    // The pane's, so sort order definitions live in one place.
    property var orders: []
    // The backend of the pane whose folder it sorts.
    property var target: backend

    Repeater {
        model: menu.orders
        FolioMenuItem {
            required property var modelData
            text: modelData.label
            checked: menu.target.folder.sortMode === modelData.mode
            onTriggered: menu.target.chooseSort(modelData.mode)
        }
    }
}
