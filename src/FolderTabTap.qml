import QtQuick

// Middle-click opens the folder under the pointer without changing the selection.
TapHandler {
    id: tap
    required property var view
    required property string folder
    signal requested(string path)

    acceptedButtons: Qt.MiddleButton
    enabled: (typeof chooser === "undefined" || !chooser) && folder.length > 0 && !folder.startsWith("plugin:")
    onTapped: (point) => {
        const row = view.indexAt(point.position.x, point.position.y)
        if (row < 0 || fileOps.inTrash(folder))
            return
        const item = view.model.get(row)
        if (item.isDir)
            tap.requested(item.path)
    }
}
