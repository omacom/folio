import QtQuick
import QtQuick.Controls
import "Format.js" as Format

// Menu entries drawn as a row of glyphs in one entry's room, as the
// right-click menu puts Rename, Copy, Cut and Copy Path across its top.
// The arrow keys come to the row as to any entry, Left and Right then go
// between its buttons, and Return runs the one lit, as a click on it does.
// A button says its entry's label and keys in a tooltip, since neither is
// drawn. With none of its buttons shown, there's no row.
FolioMenuItem {
    id: row

    // Its buttons, in order.
    default property list<MenuButton> buttons
    readonly property var showing: {
        const shown = []
        for (let i = 0; i < buttons.length; ++i)
            if (buttons[i].shown)
                shown.push(buttons[i])
        return shown
    }
    // The one lit while the row is, among those showing: the first as the
    // menu opens, then the last the pointer or Left and Right came to.
    property int current: 0
    readonly property MenuButton currentButton: showing[current] ?? null

    shown: showing.length > 0
    onTriggered: if (currentButton) currentButton.triggered()
    Connections {
        target: row.menu
        function onAboutToShow() { row.current = 0 }
    }

    // "Rename… (F2)": the label and keys of the entry it stands in for.
    function says(button) {
        return qsTr("%1 (%2)").arg(button.text, Format.keys(button.keys))
    }
    Accessible.name: currentButton ? says(currentButton) : ""

    // Left and Right go the way they point, so mirrored they're swapped;
    // they stop at either end.
    function go(event, delta) {
        current = Math.max(0, Math.min(showing.length - 1, current + (mirrored ? -delta : delta)))
        event.accepted = true
    }
    Keys.onLeftPressed: (event) => go(event, -1)
    Keys.onRightPressed: (event) => go(event, 1)

    // The buttons fill the row, so a click anywhere on it is on one.
    leftPadding: 0
    rightPadding: 0
    topPadding: 0
    bottomPadding: 0
    background: null
    arrow: null
    indicator: null

    contentItem: Item {
        implicitWidth: row.showing.length * Math.round(40 * theme.textScale)
        implicitHeight: Math.round(18 * theme.textScale)

        Repeater {
            model: row.showing
            AbstractButton {
                id: button
                required property MenuButton modelData
                required property int index
                readonly property bool lit: row.highlighted && row.current === index
                // Its place from the left: placed by hand, so mirrored by
                // hand, like the entries' arrows.
                readonly property int place: row.mirrored ? row.showing.length - 1 - index : index

                x: Math.round(place * parent.width / row.showing.length)
                width: Math.round((place + 1) * parent.width / row.showing.length) - x
                height: parent.height
                focusPolicy: Qt.NoFocus
                hoverEnabled: row.hoverEnabled
                text: row.says(modelData)
                Accessible.name: text

                onHoveredChanged: if (hovered) row.current = index
                // Through the row, so the menu closes as it does for an entry.
                onClicked: {
                    row.current = index
                    row.click()
                }

                FolioToolTip {
                    visible: button.lit
                    text: button.text
                }
                // Tinted like an entry: 4 in from the menu's sides, as the
                // entries' tint is, and 4 apart from the next one's.
                background: Rectangle {
                    x: button.place === 0 ? 4 : 2
                    width: parent.width - x - (button.place === row.showing.length - 1 ? 4 : 2)
                    radius: Math.min(4, theme.radius)
                    color: button.lit ? Qt.alpha(theme.accent, 0.18) : "transparent"
                }
                contentItem: Item {
                    Glyph {
                        anchors.centerIn: parent
                        name: button.modelData.glyph
                        color: button.lit ? theme.brightForeground : theme.foreground
                    }
                }
            }
        }
    }
}
