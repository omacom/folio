import QtQuick
import QtQuick.Controls
import Folio 1.0

// A folder's items one per row, as the list and each of the columns show
// them: clipped to its edges, scrolled by the wheel but not dragged, with
// Folio's scroll bar. Sorted by date, newest or oldest first, the rows are
// headed in groups, as Windows does: Today, Yesterday, Earlier this week,
// Last week and on to A long time ago (each column by its own folder's sort).
ListView {
    id: view
    clip: true
    acceptedButtons: Qt.NoButton
    boundsBehavior: Flickable.StopAtBounds
    flickDeceleration: 1800
    maximumFlickVelocity: 5000
    // No cache buffer, here or in the grid: Qt's 16 ms pause before filling
    // one can leave an idle window drawing every refresh.
    cacheBuffer: 0
    // Rows scrolled out are given to the files scrolled in rather than made
    // anew, in both the list and the columns.
    reuseItems: true
    KineticScroll { target: view }
    ScrollBar.vertical: FolioScrollBar { }

    // Each row's height, as the list or the columns lay them out.
    property int rowHeight: 0

    // The headings are ListView sections on the model's dateGroup.
    readonly property var folderModel: model && typeof model.dateGroups === "function" ? model : null
    readonly property bool grouped: !!folderModel
        && (folderModel.sortMode === "modified" || folderModel.sortMode === "oldest")
    readonly property int headingHeight: Math.round(30 * theme.textScale)
    readonly property var headings: ({
        "folders": qsTr("Folders"),
        "later": qsTr("Later"),
        "today": qsTr("Today"),
        "yesterday": qsTr("Yesterday"),
        "week": qsTr("Earlier this week"),
        "lastWeek": qsTr("Last week"),
        "month": qsTr("Earlier this month"),
        "lastMonth": qsTr("Last month"),
        "year": qsTr("Earlier this year"),
        "older": qsTr("A long time ago")
    })
    section.property: grouped ? "dateGroup" : ""
    section.criteria: ViewSection.FullString
    section.delegate: Item {
        id: sectionItem
        // Qt hands headings it made before to other groups, updating
        // `section` but not a property declared here (Qt 6.12).
        readonly property string group: section
        width: view.width
        height: group ? view.headingHeight : 0
        visible: !!group
        FolioText {
            id: heading
            anchors.left: parent.left
            anchors.leftMargin: 14
            anchors.bottom: parent.bottom
            anchors.bottomMargin: Math.round(6 * theme.textScale)
            text: view.headings[sectionItem.group] || ""
            size: 12
            color: theme.accent
            font.bold: true
            // As wide as its words, so the rule can follow them; in a narrow
            // column, cut short.
            width: Math.min(implicitWidth, parent.width - 28)
            elide: Text.ElideRight
        }
        Rectangle {
            anchors.left: heading.right
            anchors.leftMargin: 10
            anchors.right: parent.right
            anchors.rightMargin: 14
            anchors.verticalCenter: heading.verticalCenter
            height: 1
            color: theme.secondaryForeground
            opacity: 0.3
            visible: width > 0
        }
    }

    // Where each row starts once headings sit between them, for the band.
    property var rowTops: []
    function layOutRows() {
        if (!grouped) {
            rowTops = []
            return
        }
        const groups = folderModel.dateGroups()
        const tops = new Array(groups.length)
        let y = 0
        for (let i = 0; i < groups.length; ++i) {
            if (groups[i] && (i === 0 || groups[i] !== groups[i - 1]))
                y += headingHeight
            tops[i] = y
            y += rowHeight
        }
        rowTops = tops
    }
    function relayOut() { Qt.callLater(layOutRows) }
    onGroupedChanged: relayOut()
    onHeadingHeightChanged: relayOut()
    onRowHeightChanged: relayOut()
    onFolderModelChanged: relayOut()
    Component.onCompleted: relayOut()
    Connections {
        target: view.folderModel
        ignoreUnknownSignals: true
        function onModelReset() { view.relayOut() }
        function onRowsInserted() { view.relayOut() }
        function onRowsRemoved() { view.relayOut() }
        function onRowsMoved() { view.relayOut() }
        function onLayoutChanged() { view.relayOut() }
        function onDataChanged() { view.relayOut() }
    }
    function rowTop(i) { return i < rowTops.length ? rowTops[i] : i * rowHeight }
    // For a Band: the area a row takes, and the rows from the first ending
    // below an area's top to the last starting above its bottom.
    function bandRect(i) { return Qt.rect(0, rowTop(i), width, rowHeight) }
    function bandRange(area) {
        const last = count - 1
        if (last < 0)
            return [0, -1]
        let lo = 0, hi = last
        while (lo < hi) {
            const mid = (lo + hi) >> 1
            if (rowTop(mid) + rowHeight <= area.y) lo = mid + 1; else hi = mid
        }
        let end = lo
        while (end < last && rowTop(end + 1) < area.y + area.height)
            ++end
        return [lo, end]
    }
}
