import QtQuick
import QtQuick.Layouts
import "Format.js" as Format

// Quiet strip along the foot of a folder pane: how many items are here,
// what's selected (with its byte total when every selected item is a file),
// and how much room is left on the local drive. Hidden in file choosers,
// which already have their own bar along the bottom.
Rectangle {
    id: bar

    readonly property bool inChooser: typeof chooser !== "undefined" && !!chooser
    visible: !inChooser
    color: theme.background
    implicitHeight: visible ? Math.max(Math.round(30 * theme.textScale), Math.ceil(row.implicitHeight) + 10) : 0

    readonly property string summaryText: {
        translator.language
        const folder = backend.folder
        if (folder.error.length > 0 || (folder.loading && folder.count === 0))
            return ""
        const items = Format.count(folder.count)
        if (folder.selectedCount <= 0)
            return items
        const picked = qsTr("%Ln selected", "", folder.selectedCount)
        const selection = folder.selectedSize >= 0
                        ? qsTr("%1 · %2").arg(picked).arg(Format.size(folder.selectedSize))
                        : picked
        return qsTr("%1 · %2").arg(items).arg(selection)
    }

    readonly property string freeText: {
        translator.language
        if (typeof places === "undefined" || !places || typeof places.freeSpaceFor !== "function")
            return ""
        if (places.spaceRevision !== undefined)
            places.spaceRevision
        const bytes = places.freeSpaceFor(backend.path)
        return bytes >= 0 ? Format.free(bytes) : ""
    }

    Rectangle {
        width: parent.width
        height: 1
        color: Qt.alpha(theme.foreground, 0.10)
    }

    RowLayout {
        id: row
        anchors.fill: parent
        anchors.leftMargin: 16
        anchors.rightMargin: 16
        spacing: 12

        FolioText {
            id: summary
            objectName: "statusSummary"
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            text: bar.summaryText
            color: theme.secondaryForeground
            size: 11
            elide: Text.ElideRight
        }

        FolioText {
            id: freeSpace
            objectName: "statusFreeSpace"
            visible: bar.freeText.length > 0
            text: bar.freeText
            color: theme.secondaryForeground
            size: 11
        }
    }
}
