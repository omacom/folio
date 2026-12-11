import QtQuick
import QtQuick.Layouts

// The list's headings: Name, Size and Modified over the columns FileRow
// draws, laid out as a row is, so each heading sits over its column at every
// text size and mirrors with the reading direction. A click sorts by that
// column; a click on the column already sorting turns the order round, where
// the sort orders have the other way round (Newest and Oldest). The column in
// use is marked with an arrow: down for the usual direction, up for the
// other, as the sort glyphs draw it. The order chosen is remembered for the
// folder, as one chosen from the sort menu is.
Item {
    id: header

    // The pane's sort orders (each a { mode }) and the order in use.
    property var orders: []
    property string sortMode: "name"
    // As the list's rows: their size step, and whether folders open in place.
    property real zoom: 1
    property bool tree: false
    signal sortChosen(string mode)

    // Each column with its order and the other way round. Only the modes the
    // pane offers are used, so a heading turns round once its order has a
    // partner.
    readonly property var columns: ({
        name: ["name", "namedesc"],
        size: ["size", "smallest"],
        modified: ["modified", "oldest"]
    })
    function offered(mode) { return orders.some(o => o.mode === mode) }
    function choose(column) {
        const pair = columns[column]
        const reverse = sortMode === pair[0] && offered(pair[1])
        sortChosen(reverse ? pair[1] : pair[0])
    }

    implicitHeight: Math.round(28 * theme.textScale)

    // FileRow's measures for a row at the top level, so the headings line up
    // with the columns and step aside with them in a narrow pane.
    readonly property int picture: Math.round(20 * zoom * theme.textScale)
    readonly property int metaWidth: Math.round(96 * theme.textScale)
    readonly property int leadingInset: tree ? 4 : 14
    readonly property int leadingWidth: leadingInset + (tree ? Math.round(18 * theme.textScale) + 4 : 0) + picture + 12
    readonly property int minWidthForSize: leadingWidth + 120 + (12 + metaWidth) + 14
    readonly property int minWidthForDate: minWidthForSize + (24 + metaWidth)
    readonly property bool showDate: width >= Math.max(Math.round(480 * theme.textScale), minWidthForDate)
    readonly property bool showSize: width >= Math.max(Math.round(380 * theme.textScale), minWidthForSize)

    component Heading: Item {
        id: heading
        required property string column
        property string label
        property bool trailing: false
        readonly property var pair: header.columns[column]
        readonly property bool active: header.sortMode === pair[0] || header.sortMode === pair[1]
        readonly property bool reversed: header.sortMode === pair[1]

        implicitHeight: header.implicitHeight
        implicitWidth: words.implicitWidth

        Row {
            id: words
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: heading.trailing ? undefined : parent.left
            anchors.right: heading.trailing ? parent.right : undefined
            spacing: 4
            FolioText {
                anchors.verticalCenter: parent.verticalCenter
                text: heading.label
                size: 12
                font.bold: heading.active
                color: heading.active || hover.hovered ? theme.foreground : theme.secondaryForeground
            }
            Glyph {
                visible: heading.active
                anchors.verticalCenter: parent.verticalCenter
                name: "forward"
                size: 10
                rotation: heading.reversed ? -90 : 90
                color: theme.foreground
            }
        }
        Accessible.role: Accessible.Button
        Accessible.name: heading.label
        Accessible.onPressAction: header.choose(heading.column)
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: header.choose(heading.column) }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: header.leadingInset
        anchors.rightMargin: 14
        spacing: 12

        // Room for the folders' arrows and the pictures in the rows below.
        Item {
            visible: header.tree
            Layout.rightMargin: -8
            implicitWidth: Math.round(18 * theme.textScale)
        }
        Item { implicitWidth: header.picture }

        Heading {
            objectName: "sortHeadingName"
            column: "name"
            label: qsTr("Name")
            Layout.fillWidth: true
            Layout.minimumWidth: 120
        }
        Heading {
            objectName: "sortHeadingSize"
            column: "size"
            label: qsTr("Size")
            trailing: true
            visible: header.showSize
            Layout.preferredWidth: header.metaWidth
        }
        Heading {
            objectName: "sortHeadingModified"
            column: "modified"
            label: qsTr("Modified")
            visible: header.showDate
            Layout.preferredWidth: header.metaWidth
            Layout.leftMargin: 12
        }
    }

    // A hairline between the headings and the rows.
    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Qt.alpha(theme.foreground, 0.08)
    }
}
