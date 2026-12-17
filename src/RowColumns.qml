import QtQuick

// Where a list row's columns sit, and which it has room for: the rows and
// the sort arrows over them (SortArrows) line up by it.
QtObject {
    property real width
    property bool tree: false
    property int depth: 0
    property real zoom: 1
    property bool detailed: false

    readonly property int picture: Math.round(20 * zoom * theme.textScale)
    readonly property int metaWidth: Math.round(96 * theme.textScale)
    readonly property int leadingInset: tree ? 4 + depth * (Math.round(picture / 2) + 10) : 14
    readonly property int leadingWidth: leadingInset + (tree ? Math.round(18 * theme.textScale) + 4 : 0) + picture + 12
    readonly property int minWidthForSize: leadingWidth + 120 + (12 + metaWidth) + 14
    readonly property int minWidthForDate: minWidthForSize + (24 + metaWidth)

    // The name always gets room: in a narrow window the date goes first,
    // then the size. (The icon says what kind a file is; there's no column
    // for it.)
    readonly property bool showDate: detailed && width >= Math.max(Math.round(480 * theme.textScale), minWidthForDate)
    readonly property bool showSize: detailed && width >= Math.max(Math.round(380 * theme.textScale), minWidthForSize)
}
