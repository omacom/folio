import QtQuick
import QtQuick.Layouts

// Over the list's names (at their pictures), sizes and dates, at the side
// each is aligned to, no headings: only an arrow over the column the folder
// is sorted by, down for its usual order (A to Z, largest first, newest
// first) and up for the other way round. With the mouse over
// them, the other columns' arrows show faintly. A click on a column sorts
// by it, in its usual order; on the column already sorting, the other way.
// Sorted by kind, which has no column, none shows until the mouse comes.
Item {
    id: arrows

    // The list the arrows stand over, for its rows' columns.
    property var list: null
    // The pane's sort orders, for what each click does (FolderPane).
    property var orders: []
    property string sortMode: "name"
    // Whether the size column shows sizes: a plugin's view shows each item's
    // own word there instead.
    property bool sizes: true
    signal chosen(string mode)

    // Each column's orders: its usual one first.
    readonly property var pairs: ({ name: ["name", "namedesc"], size: ["size", "smallest"], date: ["modified", "oldest"] })

    implicitHeight: Math.round(14 * theme.textScale)

    RowColumns {
        id: columns
        width: arrows.width
        tree: !!arrows.list && !!backend.folder.expandable
        zoom: arrows.list ? arrows.list.zoom : 1
        detailed: true
    }

    HoverHandler { id: over }

    // One column's arrow: at its start (centred on its first `lead`, if
    // given), or at its end.
    component Arrow: Item {
        id: arrow
        property string column
        property bool atEnd: false
        property real lead: 0
        readonly property var pair: arrows.pairs[column]
        readonly property bool sorting: pair.indexOf(arrows.sortMode) >= 0
        readonly property bool usual: arrows.sortMode === pair[0]
        // A click's order: the other way round on the column sorting.
        readonly property string next: sorting && usual ? pair[1] : pair[0]
        readonly property var nextOrder: arrows.orders.find(o => o.mode === next)
        Layout.fillHeight: true
        Accessible.role: Accessible.Button
        Accessible.name: nextOrder ? nextOrder.tip : next
        Accessible.onPressAction: arrows.chosen(arrow.next)

        Glyph {
            id: glyph
            objectName: "sortArrow"
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: arrow.atEnd ? undefined : parent.left
            anchors.right: arrow.atEnd ? parent.right : undefined
            anchors.leftMargin: arrow.lead > 0 ? (arrow.lead - width) / 2 : 0
            name: "sort-arrow"
            size: 12
            rotation: arrow.sorting && !arrow.usual ? 180 : 0
            visible: arrow.sorting || over.hovered
            color: arrow.sorting || hover.hovered ? theme.foreground : theme.secondaryForeground
            opacity: arrow.sorting || hover.hovered ? 1 : 0.6
        }
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: arrows.chosen(arrow.next) }
        // Over the arrow, not the middle of a wide column.
        FolioToolTip {
            parent: glyph
            text: arrow.nextOrder ? arrow.nextOrder.tip : ""
            visible: hover.hovered && text.length > 0
        }
    }

    // Laid out as a row is (FileRow), so each arrow stands over its column.
    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: columns.leadingInset
        anchors.rightMargin: 14
        spacing: 12
        Item {
            visible: columns.tree
            Layout.rightMargin: -8
            implicitWidth: Math.round(18 * theme.textScale)
        }
        // Over the pictures, the name beside them.
        Arrow {
            objectName: "sortByName"
            column: "name"
            lead: columns.picture
            Layout.fillWidth: true
            Layout.minimumWidth: columns.picture + 12 + 120
        }
        // At the sizes' end, as they're aligned there.
        Arrow {
            objectName: "sortBySize"
            column: "size"
            atEnd: true
            visible: columns.showSize && arrows.sizes
            Layout.preferredWidth: columns.metaWidth
        }
        Arrow {
            objectName: "sortByDate"
            column: "date"
            visible: columns.showDate
            Layout.preferredWidth: columns.metaWidth
            Layout.leftMargin: 12
        }
    }
}
