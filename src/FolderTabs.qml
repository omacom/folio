import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Folio 1.0

Rectangle {
    id: strip
    objectName: "folderTabs"

    required property var tabs
    required property var selectedTab
    signal selected(var tab)
    signal moveRequested(var tab, var destination)
    signal newRequested(var pane)
    signal closeRequested(var tab)
    signal closeOthersRequested(var tab)

    implicitHeight: Math.round(36 * theme.textScale)
    color: theme.background
    clip: true
    Accessible.role: Accessible.PageTabList

    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Qt.alpha(theme.foreground, 0.12)
    }

    RowLayout {
        id: controls
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        spacing: 4

        ListView {
            id: tabList
            readonly property int tabWidth: Math.round(144 * theme.textScale)
            property var draggedTab: null
            property real grabOffset: 0
            readonly property int dragFrom: strip.tabs.indexOf(draggedTab)
            readonly property int dragOver: dragFrom >= 0 ? indexAtPoint(tabDrag.centroid.scenePosition) : -1

            Layout.preferredWidth: Math.min(
                Math.max(0, controls.width - addButton.implicitWidth - 2 * controls.spacing),
                count * tabWidth)
            Layout.fillWidth: false
            Layout.fillHeight: true
            orientation: ListView.Horizontal
            model: strip.tabs
            currentIndex: strip.tabs.indexOf(strip.selectedTab)
            highlightFollowsCurrentItem: false
            keyNavigationEnabled: false
            clip: true
            spacing: 0
            boundsBehavior: Flickable.StopAtBounds
            acceptedButtons: Qt.NoButton
            KineticScroll { target: tabList; horizontal: true }
            ScrollBar.horizontal: FolioScrollBar {
                id: tabScroll
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 2
                policy: ScrollBar.AlwaysOn
                visible: size < 1
            }

            function revealTab(tab) {
                const index = strip.tabs.indexOf(tab)
                if (index >= 0)
                    positionViewAtIndex(index, ListView.Contain)
            }
            function revealSelected() { revealTab(strip.selectedTab) }
            onCountChanged: Qt.callLater(revealSelected)
            onCurrentIndexChanged: Qt.callLater(revealSelected)
            onWidthChanged: Qt.callLater(revealSelected)
            onModelChanged: draggedTab = null

            function indexAtPoint(scenePosition) {
                const point = mapFromItem(null, scenePosition)
                return contains(point) ? indexAt(contentX + point.x, contentY + point.y) : -1
            }

            // The list holds the grab so the drag survives scrolling its source tab out of view.
            DragHandler {
                id: tabDrag
                target: null
                enabled: !tabScroll.pressed
                acceptedButtons: Qt.LeftButton
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                yAxis.enabled: false
                cursorShape: Qt.ClosedHandCursor
                onCanceled: tabList.draggedTab = null
                onGrabChanged: (transition, point) => {
                    if (transition === PointerDevice.GrabExclusive) {
                        const source = tabList.itemAtIndex(tabList.indexAtPoint(point.scenePressPosition))
                        if (source) {
                            tabList.grabOffset = source.mapFromItem(null, point.scenePressPosition).x
                            tabList.draggedTab = source.tab
                        }
                    } else if (transition === PointerDevice.UngrabExclusive) {
                        const tab = tabList.draggedTab
                        const destination = strip.tabs[tabList.indexAtPoint(point.scenePosition)]
                        tabList.draggedTab = null
                        if (tab && destination && destination !== tab) {
                            // Reordering replaces delegates. Wait until the grab has been released.
                            Qt.callLater(() => {
                                strip.moveRequested(tab, destination)
                                Qt.callLater(tabList.revealTab, tab)
                            })
                        }
                    }
                }
            }

            Timer {
                running: tabList.dragFrom >= 0 && tabScroll.size < 1
                interval: 180
                repeat: true
                onTriggered: {
                    const point = tabList.mapFromItem(null, tabDrag.centroid.scenePosition)
                    if (!tabList.contains(point))
                        return
                    const edge = Math.min(24 * theme.textScale, tabList.width / 2)
                    const step = point.x < edge ? -1 : point.x > tabList.width - edge ? 1 : 0
                    if (step === 0)
                        return
                    const x = step < 0 ? 1 : tabList.width - 1
                    const at = tabList.indexAt(tabList.contentX + x, tabList.contentY + point.y)
                    const next = at + (tabList.effectiveLayoutDirection === Qt.RightToLeft ? -step : step)
                    if (at >= 0 && next >= 0 && next < tabList.count)
                        tabList.positionViewAtIndex(next, ListView.Contain)
                }
            }

            delegate: TabButton {
                id: tabButton
                required property int index
                required property var modelData

                tab: modelData
                opacity: tab === tabList.draggedTab ? 0 : 1
                Rectangle {
                    visible: tabList.dragOver === tabButton.index && tabList.dragFrom !== tabButton.index
                    x: ((tabList.dragFrom < tabButton.index) !== tabButton.mirrored) ? parent.width - width : 0
                    anchors.verticalCenter: parent.verticalCenter
                    width: 2
                    height: Math.round(24 * theme.textScale)
                    color: theme.accent
                }
                TapHandler {
                    acceptedButtons: Qt.MiddleButton | Qt.RightButton
                    onTapped: (point, mouseButton) => {
                        if (mouseButton === Qt.MiddleButton)
                            strip.closeRequested(tabButton.tab)
                        else {
                            tabMenu.tab = tabButton.tab
                            tabMenu.openAt(null, point.scenePosition)
                            tabMenu.currentIndex = 0
                        }
                    }
                }
            }
        }

        IconButton {
            id: addButton
            objectName: "newTabButton"
            implicitWidth: Math.round(28 * theme.textScale)
            implicitHeight: implicitWidth
            glyph: "plus"
            glyphSize: 14
            quiet: true
            text: qsTr("New Tab")
            onClicked: if (strip.selectedTab) strip.newRequested(strip.selectedTab.lastPane)
        }
        Item { Layout.fillWidth: true }
    }

    // Draw above the strip independently of the delegates, which can scroll out of view.
    Loader {
        active: tabList.draggedTab !== null
        enabled: false
        z: 1
        x: strip.mapFromItem(null, tabDrag.centroid.scenePosition).x - tabList.grabOffset
        y: controls.y + tabList.y
        sourceComponent: TabButton {
            objectName: "draggedFolderTab"
            tab: tabList.draggedTab
            lifted: true
        }
    }

    component TabButton: AbstractButton {
        id: button
        required property var tab
        property bool lifted: false
        readonly property bool current: tab === strip.selectedTab
        readonly property bool needsAnswer: !!tab && tab.asking
        readonly property var backend: tab && tab.lastPane ? tab.lastPane.paneBackend : null
        readonly property string location: backend ? backend.path : ""

        text: {
            translator.language
            return backend && backend.title ? backend.title : qsTr("Files")
        }
        width: Math.min(tabList.width, tabList.tabWidth)
        height: tabList.height
        leftPadding: mirrored ? 4 : 12
        rightPadding: mirrored ? 12 : 4
        hoverEnabled: true
        focusPolicy: Qt.NoFocus
        Accessible.ignored: lifted
        Accessible.role: Accessible.PageTab
        Accessible.name: text
        Accessible.selected: current
        Accessible.description: needsAnswer ? qsTr("Needs attention") : location
        onClicked: strip.selected(tab)

        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: button.lifted ? Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.10))
                 : button.hovered ? Qt.alpha(theme.foreground, 0.06) : "transparent"
            // The same accent line that marks the focused split pane.
            Rectangle {
                visible: button.current
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                height: 2
                color: theme.accent
            }
        }
        contentItem: RowLayout {
            spacing: 6
            Rectangle {
                visible: button.needsAnswer
                Layout.preferredWidth: 6
                Layout.preferredHeight: 6
                radius: 3
                color: theme.yellow
            }
            FolioText {
                Layout.fillWidth: true
                text: button.text
                elide: Text.ElideRight
                horizontalAlignment: Text.AlignLeft
                color: button.current ? theme.brightForeground
                     : button.hovered || button.lifted ? theme.foreground : theme.secondaryForeground
                font.weight: button.current ? Font.DemiBold : Font.Normal
            }
            IconButton {
                id: closeButton
                Layout.preferredWidth: Math.round(26 * theme.textScale)
                Layout.preferredHeight: Math.round(26 * theme.textScale)
                glyph: "close"
                glyphSize: 14
                quiet: true
                text: qsTr("Close Tab")
                enabled: !button.needsAnswer
                Accessible.ignored: button.lifted
                onClicked: strip.closeRequested(button.tab)
            }
        }
        FolioToolTip {
            visible: !button.lifted && button.hovered && !closeButton.hovered && !tabMenu.visible && !tabDrag.active
            text: button.location.startsWith("/") ? button.location : button.text
        }
    }

    FolioMenu {
        id: tabMenu
        property var tab: null
        FolioMenuItem {
            text: qsTr("New Tab")
            onTriggered: if (tabMenu.tab) strip.newRequested(tabMenu.tab.lastPane)
        }
        FolioMenuItem {
            text: qsTr("Close Tab")
            enabled: !!tabMenu.tab && !tabMenu.tab.asking
            onTriggered: strip.closeRequested(tabMenu.tab)
        }
        FolioMenuItem {
            text: qsTr("Close Other Tabs")
            enabled: strip.tabs.length > 1 && !strip.tabs.some(other => other !== tabMenu.tab && other.asking)
            onTriggered: strip.closeOthersRequested(tabMenu.tab)
        }
    }
}
