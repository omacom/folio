import QtQuick
import QtQuick.Layouts
import QtQuick.Controls

// Every shortcut, one keypress away (?), in groups: what it does on the
// left, its keys as keycaps on the right. The groups flow into as many
// columns as the window has room for. It has the keyboard while it's shown,
// so the arrows scroll it rather than move through the files behind.
Rectangle {
    id: overlay

    signal dismissed()

    color: Qt.rgba(0, 0, 0, 0.55)

    // ↑ ↓, Page Up, Page Down, Home and End, for a window too short for it
    // all. Tab stays here too, rather than going on to a button behind the
    // overlay.
    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab) {
            event.accepted = true
            return
        }
        const page = flick.height - 40
        const by = { [Qt.Key_Up]: -40, [Qt.Key_Down]: 40, [Qt.Key_PageUp]: -page, [Qt.Key_PageDown]: page,
                     [Qt.Key_Home]: -flick.contentHeight, [Qt.Key_End]: flick.contentHeight }[event.key]
        if (by === undefined)
            return
        flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, flick.contentY + by))
        event.accepted = true
    }

    // Each shortcut is what it does, then its keys: the ways to do it, each
    // a list of keys pressed together. A word starting with ~ is something
    // done with the mouse ("click"), said rather than drawn as a key. Key
    // names (Shift, Alt, Ctrl) stay as they are in every language.
    // The preview window gives its own, in the same form.
    readonly property bool mirrored: LayoutMirroring.enabled
    // The window's Shortcuts, for keys set in folio.conf; alone (and in the
    // preview window), the built-in ones.
    property var bindings: null
    function keys(action, fallback) { return bindings ? bindings.keycaps(action) : fallback }
    property var groups: [
        { title: qsTr("Moving around"), shortcuts: [
            [qsTr("Move the selection"), [["←", "↑", "→", "↓"]]],
            [qsTr("Into a folder / back out"), mirrored ? [["←"], ["→"]] : [["→"], ["←"]]],
            [qsTr("A screenful up or down"), [["Page Up"], ["Page Down"]]],
            [qsTr("First or last item"), [["Home"], ["End"]]],
            [qsTr("Open"), keys("open", [["⏎"]])],
            [qsTr("Go to the parent folder"), keys("goUp", [["Backspace"]])],
            [qsTr("Back / forward"), keys("back", [["Alt", "←"]]).concat(keys("forward", [["Alt", "→"]]))],
            [qsTr("Go home"), keys("home", [["Alt", "Home"]])],
            [qsTr("Type a path or a server's address"), keys("editPath", [["Ctrl", "L"], ["Alt", "D"]])],
            [qsTr("Show only what matches, as you type"), [["~" + qsTr("type a name")]]],
            [qsTr("Search this folder and below"), keys("search", [["/"]])],
            [qsTr("Search by extension, alone or after a name"), [keys("search", [["/"]])[0].concat(["~ext:jpg,png"])]],
            [qsTr("Sidebar, panes and details"), [["Tab"], ["Shift", "Tab"]]]
        ]},
        { title: qsTr("Selecting"), shortcuts: [
            [qsTr("Select a range"), [["Shift", "~" + qsTr("click")], ["Shift", "↑↓"]]],
            [qsTr("Add or remove one"), [["Ctrl", "~" + qsTr("click")], ["Ctrl", "Space"]]],
            [qsTr("Move without changing the selection"), [["Ctrl", "↑↓"]]],
            [qsTr("Select with a rectangle"), [["~" + qsTr("drag on empty space")]]],
            [qsTr("Select everything"), keys("selectAll", [["Ctrl", "A"]])]
        ]},
        { title: qsTr("Files"), shortcuts: [
            [qsTr("Copy, cut, paste"), keys("copy", [["Ctrl", "C"]]).concat(keys("cut", [["Ctrl", "X"]]), keys("paste", [["Ctrl", "V"]]))],
            [qsTr("Copy the path as text"), keys("copyPath", [["Ctrl", "Shift", "C"]])],
            [qsTr("Rename"), keys("rename", [["F2"]])],
            [qsTr("Duplicate"), keys("duplicate", [["Ctrl", "Shift", "D"]])],
            [qsTr("New folder"), keys("newFolder", [["Ctrl", "Shift", "N"]])],
            [qsTr("Preview the selected file"), keys("preview", [["Space"]])],
            [qsTr("Move to the trash"), keys("trash", [["Delete"]])],
            [qsTr("Delete permanently (asks first)"), keys("deletePermanently", [["Shift", "Delete"]])],
            [qsTr("Undo / redo"), keys("undo", [["Ctrl", "Z"]]).concat(keys("redo", [["Ctrl", "Shift", "Z"]]))],
            [qsTr("Pin or unpin the folder"), keys("pin", [["Ctrl", "P"]])],
            [qsTr("Everything else"), [["~" + qsTr("right-click")]].concat(keys("contextMenu", [["Alt", "⏎"]]))],
            [qsTr("Stop the work under way"), [["Escape"]]],
            [qsTr("Clear what waits behind it"), [["Shift", "Escape"]]]
        ]},
        { title: qsTr("View"), shortcuts: [
            [qsTr("Columns, list or grid"), keys("viewColumns", [["Ctrl", "1"]]).concat(keys("viewList", [["Ctrl", "2"]]), keys("viewGrid", [["Ctrl", "3"]]))],
            [qsTr("Bigger, smaller or normal tiles and rows"), keys("zoomIn", [["Ctrl", "="]]).concat(keys("zoomOut", [["Ctrl", "-"]]), keys("zoomReset", [["Ctrl", "0"]]))],
            [qsTr("Next or previous sort order"), keys("sortNext", [["Ctrl", "S"]]).concat(keys("sortPrevious", [["Ctrl", "Shift", "S"]]))],
            [qsTr("Folders first"), keys("foldersFirst", [["Ctrl", "Alt", "S"]])],
            [qsTr("Show hidden files"), keys("showHidden", [["Ctrl", "H"]])],
            [qsTr("Reload"), keys("reload", [["F5"]])]
        ]},
        { title: qsTr("Window"), shortcuts: [
            [qsTr("New window"), keys("newWindow", [["Ctrl", "N"]])],
            [qsTr("Split into two panes"), keys("split", [["Ctrl", "Alt", "N"]])],
            [qsTr("Close the right pane"), keys("closeSplit", [["Ctrl", "W"]])],
            [qsTr("Unpin from the sidebar"), [["Delete"]]],
            [qsTr("Show these shortcuts"), keys("help", [["?"]])]
        ]}
    ]

    // As many columns as fit cleanly at the current text scale, capped at the
    // number of groups, and balanced so the tallest column is about as short as
    // it can be. Each column takes its natural width when there is room, and
    // narrows to fit a small window (the preview's can be 480 wide), eliding
    // descriptions first; anything taller than the card scrolls with a visible
    // scroll bar.
    readonly property int cardMargin: 24
    readonly property int cardPadding: 24
    readonly property int columnGap: Math.round(40 * theme.textScale)
    readonly property int availableWidth: Math.max(0, width - cardMargin * 2 - cardPadding * 2)
    // Sized for the longest English row ("Search by extension, alone or after a name" plus its keycaps).
    readonly property int minColumnWidth: Math.round(520 * theme.textScale)
    readonly property int columnCount: Math.max(1, Math.min(3, groups.length,
        Math.floor((availableWidth + columnGap) / (minColumnWidth + columnGap))))
    readonly property var columns: {
        const columns = [], lengths = []
        for (let i = 0; i < columnCount; ++i) {
            columns.push([])
            lengths.push(0)
        }
        const ordered = columnCount > 1 ? [...groups].sort((a, b) => b.shortcuts.length - a.shortcuts.length) : groups
        for (const group of ordered) {
            const shortest = lengths.indexOf(Math.min(...lengths))
            columns[shortest].push(group)
            lengths[shortest] += group.shortcuts.length + 2
        }
        if (columnCount > 1) {
            const rank = g => groups.indexOf(g)
            for (const c of columns)
                c.sort((a, b) => rank(a) - rank(b))
            columns.sort((a, b) => rank(a[0]) - rank(b[0]))
        }
        return columns
    }

    MouseArea { anchors.fill: parent; onClicked: overlay.dismissed() }

    Rectangle {
        id: card
        anchors.centerIn: parent
        width: Math.min(parent.width - overlay.cardMargin * 2, Math.ceil(content.implicitWidth) + overlay.cardPadding * 2)
        height: Math.min(parent.height - overlay.cardMargin * 2, Math.ceil(content.implicitHeight) + overlay.cardPadding * 2)
        color: theme.background
        border.width: 1
        border.color: Qt.alpha(theme.foreground, 0.16)
        radius: theme.radius
        // Clicks inside don't dismiss it.
        MouseArea { anchors.fill: parent }

        Flickable {
            id: flick
            anchors.fill: parent
            anchors.topMargin: overlay.cardPadding
            anchors.bottomMargin: overlay.cardPadding
            anchors.leftMargin: overlay.cardPadding / 2
            anchors.rightMargin: overlay.cardPadding / 2
            contentWidth: width
            contentHeight: Math.ceil(content.implicitHeight)
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: FolioScrollBar { policy: ScrollBar.AlwaysOn }

            ColumnLayout {
                id: content
                x: overlay.cardPadding / 2
                width: flick.width - overlay.cardPadding
                spacing: 16

                RowLayout {
                    Layout.fillWidth: true
                    FolioText {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignLeft
                        text: qsTr("Keyboard shortcuts")
                        color: theme.brightForeground
                        size: 16
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }
                    FolioText { text: qsTr("Escape closes"); color: theme.secondaryForeground; size: 12 }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: overlay.columnGap
                    Repeater {
                        model: overlay.columns
                        ColumnLayout {
                            id: column
                            required property var modelData
                            Layout.fillWidth: true
                            Layout.alignment: Qt.AlignTop
                            spacing: 14
                            Repeater {
                                model: column.modelData
                                Group { }
                            }
                        }
                    }
                }
            }
        }
    }

    // A group: its title, then a row for each shortcut.
    component Group: ColumnLayout {
        id: group
        required property var modelData
        Layout.fillWidth: true
        spacing: 2
        FolioText {
            Layout.fillWidth: true
            Layout.bottomMargin: 4
            horizontalAlignment: Text.AlignLeft
            text: group.modelData.title
            color: theme.secondaryForeground
            size: 11
            font.letterSpacing: 1.3
            font.capitalization: Font.AllUppercase
            elide: Text.ElideRight
        }
        Repeater {
            model: group.modelData.shortcuts
            RowLayout {
                id: shortcut
                required property var modelData
                Layout.fillWidth: true
                Layout.preferredHeight: Math.round(25 * theme.textScale)
                spacing: 16
                // Aligned explicitly, so that it's mirrored with the rest.
                FolioText {
                    objectName: "shortcutDescription"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    text: shortcut.modelData[0]
                    color: theme.foreground
                    elide: Text.ElideRight
                }
                Row {
                    spacing: 6
                    Repeater {
                        model: shortcut.modelData[1]
                        Row {
                            id: way
                            required property var modelData
                            required property int index
                            spacing: 4
                            FolioText {
                                visible: way.index > 0
                                anchors.verticalCenter: parent.verticalCenter
                                text: "/"
                                color: theme.secondaryForeground
                                size: 12
                            }
                            Repeater {
                                model: way.modelData
                                Key { }
                            }
                        }
                    }
                }
            }
        }
    }

    // A key as a keycap, or something done with the mouse as a word.
    component Key: Item {
        id: key
        required property string modelData
        readonly property bool word: modelData.startsWith("~")
        implicitWidth: word ? said.implicitWidth : Math.max(Math.round(24 * theme.textScale), cap.implicitWidth + Math.round(14 * theme.textScale))
        implicitHeight: Math.round(22 * theme.textScale)
        Rectangle {
            visible: !key.word
            anchors.fill: parent
            radius: Math.min(4, theme.radius)
            color: Qt.alpha(theme.foreground, 0.06)
            border.width: 1
            border.color: Qt.alpha(theme.foreground, 0.18)
        }
        FolioText {
            id: cap
            visible: !key.word
            anchors.centerIn: parent
            text: key.modelData
            color: theme.accent
            size: 12
        }
        FolioText {
            id: said
            visible: key.word
            anchors.verticalCenter: parent.verticalCenter
            text: key.modelData.slice(1)
            color: theme.secondaryForeground
            size: 12
        }
    }
}
