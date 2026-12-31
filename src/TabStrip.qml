import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// One side's tabs, under its path bar: a tab per folder pane and a button
// for another, shown once the side has more than one. The tab shown is
// filled in; the side with the keyboard has the accent.
Rectangle {
    id: strip

    property string side: "left"
    readonly property var host: ApplicationWindow.window
    readonly property var tabs: !host ? [] : side === "right" ? host.rightTabs : host.leftTabs
    readonly property int current: !host ? 0 : side === "right" ? host.rightIndex : host.leftIndex
    readonly property bool activeSide: !!host && host.activeSide === side
    // The last tab on the left can't be closed; the last on the right closes the split.
    readonly property bool closable: side === "right" || tabs.length > 1
    // The tab being dragged, by where it is now.
    property int dragIndex: -1

    // The tab at a point of the window, for a tab dropped from the other side.
    function indexAtScene(x, y) {
        const p = list.mapFromItem(null, x, y)
        if (p.y < 0 || p.y >= list.height)
            return -1
        return list.indexAt(p.x + list.contentX, list.height / 2)
    }

    height: !host ? 0 : side === "right" ? host.rightStripHeight : host.leftStripHeight
    visible: height > 0
    color: theme.background
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.10) }

    function label(pane) {
        const backend = pane ? pane.paneBackend : null
        if (!backend)
            return ""
        if (backend.title && backend.title.length > 0)
            return backend.title
        const parts = backend.path.split("/").filter(s => s.length > 0)
        return parts.length > 0 ? parts[parts.length - 1] : "/"
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 6
        anchors.bottomMargin: 1
        spacing: 2

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            // A tab drags along the strip to change the order, and off it
            // to the other side. It's the strip's drag, not the tab's: the
            // tabs are made again each time the order changes.
            DragHandler {
                id: tabDrag
                target: null
                acceptedButtons: Qt.LeftButton
                cursorShape: active ? Qt.ClosedHandCursor : Qt.ArrowCursor
                property point scenePoint
                onActiveChanged: {
                    if (active) {
                        strip.dragIndex = list.indexAt(centroid.pressPosition.x + list.contentX, list.height / 2)
                        if (strip.dragIndex >= 0)
                            strip.host.selectTab(strip.side, strip.dragIndex)
                        return
                    }
                    const index = strip.dragIndex
                    const to = strip.host.tabDropSide
                    strip.dragIndex = -1
                    strip.host.tabDropSide = ""
                    if (index >= 0 && to.length > 0 && to !== strip.side) {
                        const other = strip.host.stripFor(to)
                        strip.host.moveTabAcross(strip.side, index, strip.host.split && other ? other.indexAtScene(scenePoint.x, scenePoint.y) : -1)
                    }
                }
                onCentroidChanged: {
                    if (!active || strip.dragIndex < 0)
                        return
                    scenePoint = centroid.scenePosition
                    const to = strip.host.tabDropTarget(strip.side, scenePoint.x, scenePoint.y)
                    strip.host.tabDropSide = to
                    if (to.length > 0)
                        return
                    const over = list.indexAt(centroid.position.x + list.contentX, list.height / 2)
                    if (over >= 0 && over !== strip.dragIndex) {
                        strip.host.moveTab(strip.side, strip.dragIndex, over)
                        strip.dragIndex = over
                    }
                }
            }
            WheelHandler {
                onWheel: wheel => {
                    const by = wheel.angleDelta.y !== 0 ? wheel.angleDelta.y : wheel.angleDelta.x
                    list.contentX = Math.max(0, Math.min(list.contentX - by / 2, Math.max(0, list.contentWidth - list.width)))
                }
            }

        ListView {
            id: list
            anchors.fill: parent
            interactive: false
            orientation: ListView.Horizontal
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            spacing: 2
            model: strip.tabs
            currentIndex: strip.current
            onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)

            readonly property real tabWidth: {
                const n = Math.max(1, strip.tabs.length)
                return Math.max(Math.round(64 * theme.textScale),
                                Math.min(Math.round(220 * theme.textScale), Math.floor((width - (n - 1) * spacing) / n)))
            }

            delegate: Item {
                id: tab
                required property var modelData
                required property int index
                readonly property bool shown: index === strip.current
                width: list.tabWidth
                height: list.height

                Rectangle {
                    anchors.fill: parent
                    anchors.topMargin: 5
                    anchors.bottomMargin: 4
                    radius: Math.min(6, theme.radius)
                    color: drop.lit ? Qt.alpha(theme.accent, 0.30)
                         : tab.shown ? Qt.alpha(strip.activeSide ? theme.accent : theme.foreground, strip.activeSide ? 0.18 : 0.10)
                         : hover.hovered ? Qt.alpha(theme.foreground, 0.06) : "transparent"
                    border.width: drop.lit || tab.index === strip.dragIndex ? 2 : 0
                    border.color: theme.accent
                }
                // Files dropped on a tab land in its folder; held over it,
                // they bring the tab forward.
                ItemDrop {
                    id: drop
                    folder: tab.modelData && tab.modelData.paneBackend && tab.modelData.paneBackend.path.startsWith("/")
                            ? tab.modelData.paneBackend.path : ""
                    ops: tab.modelData ? tab.modelData.paneFileOps : null
                    springs: !tab.shown
                    onOpened: strip.host.selectTab(strip.side, tab.index)
                }
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 4
                    anchors.topMargin: 5
                    anchors.bottomMargin: 4
                    spacing: 6
                    Glyph {
                        name: "folder"
                        size: 14
                        color: tab.shown && strip.activeSide ? theme.accent : theme.secondaryForeground
                    }
                    FolioText {
                        Layout.fillWidth: true
                        text: strip.label(tab.modelData)
                        size: 13
                        elide: Text.ElideRight
                        color: tab.shown ? theme.brightForeground : theme.secondaryForeground
                        font.weight: tab.shown ? Font.DemiBold : Font.Normal
                    }
                    IconButton {
                        implicitWidth: Math.round(22 * theme.textScale)
                        implicitHeight: Math.round(22 * theme.textScale)
                        glyph: "close"
                        glyphSize: 12
                        quiet: true
                        opacity: strip.closable && (hover.hovered || tab.shown) ? 1 : 0
                        enabled: strip.closable
                        text: qsTr("Close tab (Ctrl+W)")
                        onClicked: strip.host.closeTabAt(strip.side, tab.index)
                    }
                }
                HoverHandler { id: hover }
                TapHandler { onTapped: strip.host.selectTab(strip.side, tab.index) }
                TapHandler {
                    acceptedButtons: Qt.MiddleButton
                    onTapped: if (strip.closable) strip.host.closeTabAt(strip.side, tab.index)
                }
            }
        }
        }

        IconButton {
            implicitWidth: Math.round(30 * theme.textScale)
            implicitHeight: Math.round(30 * theme.textScale)
            glyph: "plus"
            glyphSize: 15
            quiet: true
            text: qsTr("New tab (Ctrl+T)")
            onClicked: {
                const from = strip.tabs[strip.current]
                strip.host.newTab(strip.side, from ? from.paneBackend.path : places.home, from)
            }
        }
    }
}
