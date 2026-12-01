import QtQuick
import QtQuick.Shapes
import QtQuick.Window
import "ActionWheel.js" as Wheel

// Radial action wheel over a folder pane: root file actions on the outer
// ring and compatible conversion targets in a sub-wheel. Created lazily on
// first open by FolderPane.qml.
Item {
    id: root
    objectName: "actionWheel"

    property var pane: null

    property bool opened: false
    // -1 means the hub is showing; a sector is lit from pointer or keyboard.
    property int highlighted: -1
    property string mode: "actions"
    readonly property var currentItems: {
        if (!root.opened && dial.opacity <= 0)
            return []
        if (typeof translator !== "undefined")
            translator.language
        if (backend && backend.folder) {
            backend.folder.count
            backend.folder.selectedCount
        }
        if (root.pane)
            root.pane.current
        return Wheel.itemsFor(root.mode, root.pane, backend, fileOps)
    }
    readonly property int actionCount: root.currentItems ? root.currentItems.length : 0
    readonly property real inner: Wheel.GEOMETRY.inner
    readonly property real outer: Wheel.GEOMETRY.outer
    readonly property real backdrop: Wheel.GEOMETRY.backdrop
    readonly property real textScale: Math.min(1.15, theme.textScale)

    // Wheel center in this overlay's coordinates, clamped so petals stay inside.
    property real wheelX: width / 2
    property real wheelY: height / 2

    // Saved focus item to restore when the wheel closes.
    property Item focusHolder: null

    signal closed()
    signal chosen(string action)

    function placeAt(point) {
        const margin = root.backdrop + 10
        const x = point ? point.x : root.width / 2
        const y = point ? point.y : root.height / 2
        root.wheelX = root.width > margin * 2 ? Math.max(margin, Math.min(root.width - margin, x)) : root.width / 2
        root.wheelY = root.height > margin * 2 ? Math.max(margin, Math.min(root.height - margin, y)) : root.height / 2
    }

    function openAt(scenePoint, initialMode) {
        if (!root.pane)
            return
        root.focusHolder = root.Window.window ? root.Window.window.activeFocusItem : null
        const at = scenePoint ? root.mapFromItem(null, scenePoint.x, scenePoint.y) : null
        root.placeAt(at)
        root.highlighted = -1
        root.mode = initialMode === "convert" && Wheel.canConvert(root.pane, backend) ? "convert" : "actions"
        root.opened = true
        keyCatcher.forceActiveFocus()
    }

    function close() {
        if (!root.opened)
            return
        root.opened = false
        root.highlighted = -1
        const holder = root.focusHolder && root.focusHolder.visible && root.focusHolder.enabled ? root.focusHolder : null
        if (holder)
            holder.forceActiveFocus()
        else if (root.pane && root.pane.focusView)
            root.pane.focusView()
        root.focusHolder = null
        root.closed()
    }

    function step(delta) {
        if (root.actionCount <= 0)
            return
        if (root.highlighted < 0)
            root.highlighted = delta > 0 ? 0 : root.actionCount - 1
        else
            root.highlighted = (root.highlighted + delta + root.actionCount) % root.actionCount
    }

    function choose(index) {
        if (index < 0 || index >= root.actionCount)
            return
        const item = root.currentItems[index]
        if (item.sub === "convert" || item.id === "convert") {
            root.mode = "convert"
            root.highlighted = -1
            return
        }
        root.close()
        Wheel.run(item, root.pane, backend, fileOps)
        root.chosen(item.id)
    }

    function pointerAt(x, y) {
        root.highlighted = Wheel.indexAt(x - root.backdrop, y - root.backdrop, root.actionCount)
    }

    anchors.fill: parent
    visible: root.opened || dial.opacity > 0
    enabled: root.opened
    z: 100
    Accessible.role: Accessible.Dialog
    Accessible.name: qsTr("File action wheel")

    onVisibleChanged: if (!visible) root.mode = "actions"

    Rectangle {
        anchors.fill: parent
        color: Qt.rgba(0, 0, 0, 0.14)
        opacity: dial.opacity
    }

    MouseArea {
        id: ground
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        hoverEnabled: true
        onClicked: root.close()
        onWheel: (wheel) => { wheel.accepted = true }
    }

    Item {
        id: dial
        objectName: "actionWheelDial"
        width: root.backdrop * 2
        height: root.backdrop * 2
        x: Math.round(root.wheelX - width / 2)
        y: Math.round(root.wheelY - height / 2)
        opacity: root.opened ? 1 : 0
        scale: root.opened ? 1 : 0.82
        transformOrigin: Item.Center

        Behavior on opacity {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
        Behavior on scale {
            NumberAnimation { duration: 150; easing.type: Easing.OutCubic }
        }

        // Translucent disc under the petals.
        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: Qt.rgba(theme.background.r, theme.background.g, theme.background.b, 0.86)
            border.width: 1
            border.color: Qt.alpha(theme.foreground, 0.16)
        }

        Repeater {
            model: root.currentItems
            delegate: Shape {
                id: petal
                objectName: "actionWheelPetal"
                required property var modelData
                required property int index

                readonly property string outlinePath: Wheel.sectorPath(petal.index, root.actionCount, root.backdrop, root.backdrop)
                width: root.backdrop * 2
                height: root.backdrop * 2
                antialiasing: true
                preferredRendererType: Shape.CurveRenderer

                ShapePath {
                    fillColor: petal.index === root.highlighted
                               ? theme.accent
                               : Qt.rgba(theme.lighterBackground.r, theme.lighterBackground.g, theme.lighterBackground.b, 0.94)
                    strokeColor: petal.index === root.highlighted
                                 ? theme.accent
                                 : Qt.alpha(theme.foreground, 0.18)
                    strokeWidth: 1
                    PathSvg { path: petal.outlinePath }
                }
            }
        }

        Repeater {
            model: root.currentItems
            delegate: Item {
                id: caption
                objectName: "actionWheelCaption"
                required property var modelData
                required property int index

                readonly property point at: Wheel.labelPoint(caption.index, root.actionCount)
                width: root.actionCount > 6 ? 80 : 92
                height: 42
                x: root.backdrop + caption.at.x - width / 2
                y: root.backdrop + caption.at.y - height / 2

                Accessible.role: Accessible.Button
                Accessible.name: caption.modelData.label
                Accessible.onPressAction: root.choose(caption.index)

                Column {
                    anchors.centerIn: parent
                    spacing: 2

                    Glyph {
                        anchors.horizontalCenter: parent.horizontalCenter
                        scaled: false
                        size: root.actionCount > 6 ? 13 : 15
                        name: caption.modelData.glyph
                        color: caption.index === root.highlighted ? theme.accentForeground : theme.foreground
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: root.actionCount > 6 ? 78 : 90
                        text: caption.modelData.label
                        textFormat: Text.PlainText
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        color: caption.index === root.highlighted ? theme.accentForeground : theme.foreground
                        font.family: theme.fontFamily
                        font.pixelSize: Math.round((root.actionCount > 6 ? 10 : 11) * root.textScale)
                        font.weight: Font.DemiBold
                    }
                }
            }
        }

        // Center hub pill: shows the wheel title at rest or the hovered action.
        // Clicking the hub in convert mode navigates back to root actions.
        Rectangle {
            id: hub
            objectName: "actionWheelHub"
            anchors.centerIn: dial
            width: 92
            height: 42
            radius: height / 2
            color: Qt.rgba(theme.lighterBackground.r, theme.lighterBackground.g, theme.lighterBackground.b, 0.96)
            border.width: 1
            border.color: root.highlighted >= 0 ? theme.accent : Qt.alpha(theme.foreground, 0.22)

            Column {
                anchors.centerIn: parent
                spacing: 0

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 82
                    text: Wheel.centerText(root.highlighted, root.mode, root.currentItems)
                    textFormat: Text.PlainText
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    color: root.highlighted >= 0 ? theme.accent : theme.brightForeground
                    font.family: theme.fontFamily
                    font.pixelSize: Math.round(11 * root.textScale)
                    font.weight: Font.DemiBold
                }

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 82
                    text: Wheel.centerSubText(root.highlighted, root.mode, root.currentItems)
                    textFormat: Text.PlainText
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    color: theme.secondaryForeground
                    font.family: theme.fontFamily
                    font.pixelSize: Math.round(9 * root.textScale)
                }
            }
        }

        // One hit area over the entire dial (annulus + hub) so moving over the
        // hub clears any lit sector and clicking the hub returns from sub-mode.
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton
            cursorShape: root.highlighted >= 0 || root.mode !== "actions" ? Qt.PointingHandCursor : Qt.ArrowCursor
            onEntered: root.pointerAt(mouseX, mouseY)
            onPositionChanged: (mouse) => root.pointerAt(mouse.x, mouse.y)
            onExited: root.highlighted = -1
            onClicked: (mouse) => {
                const index = Wheel.indexAt(mouse.x - root.backdrop, mouse.y - root.backdrop, root.actionCount)
                if (index >= 0) {
                    root.choose(index)
                } else if (root.mode !== "actions") {
                    const r = Math.hypot(mouse.x - root.backdrop, mouse.y - root.backdrop)
                    if (r < root.inner) {
                        root.mode = "actions"
                        root.highlighted = -1
                    }
                }
            }
        }
    }

    Item {
        id: keyCatcher
        objectName: "actionWheelKeys"
        anchors.fill: parent
        focus: true

        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Escape) {
                if (root.mode !== "actions") {
                    root.mode = "actions"
                    root.highlighted = -1
                } else {
                    root.close()
                }
            } else if (event.key === Qt.Key_Backspace) {
                if (root.mode !== "actions") {
                    root.mode = "actions"
                    root.highlighted = -1
                }
            } else if (event.key === Qt.Key_Tab || event.text === "c" || event.text === "C") {
                if (root.mode === "convert") {
                    root.mode = "actions"
                    root.highlighted = -1
                } else if (Wheel.canConvert(root.pane, backend)) {
                    root.mode = "convert"
                    root.highlighted = -1
                }
            } else if (event.key === Qt.Key_Left || event.key === Qt.Key_Up || event.text === "h" || event.text === "k") {
                root.step(-1)
            } else if (event.key === Qt.Key_Right || event.key === Qt.Key_Down || event.text === "l" || event.text === "j") {
                root.step(1)
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                if (root.highlighted < 0)
                    root.highlighted = 0
                else
                    root.choose(root.highlighted)
            }
            event.accepted = true
        }
    }
}
