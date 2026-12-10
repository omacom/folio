import QtQuick
import QtQuick.Layouts
import Folio
import "Format.js" as Format

// Properties (Ctrl+I, or from the right-click menu): what an item is,
// where, how big, when it was made, changed and last opened, who owns it
// and who may read, change or run it, and where a link points. Each fact
// has its icon beside its name. For several
// items, how many and how big together. A folder's size is counted in the
// background and grows as it's counted; closing the dialog stops it.
// Escape, Enter or a click outside closes it.
FolioDialog {
    id: dialog

    property var paths: []
    readonly property var facts: inspection.facts
    readonly property bool one: paths.length === 1
    readonly property bool isDir: one && facts.isDir === true

    title: one ? (facts.name || paths[0].slice(paths[0].lastIndexOf("/") + 1))
               : qsTr("%Ln Items", "", paths.length)
    cardWidth: 480
    visible: paths.length > 0
    onScrimClicked: close()

    function open(targets) {
        firstChange = -1
        lastChange = -1
        shownMode = undefined
        modeProblem = ""
        paths = targets
        closeButton.forceActiveFocus()
    }
    function close() { paths = []; showAccess = false; modeProblem = ""; firstChange = -1; lastChange = -1; shownMode = undefined }
    // Who may do what, opened from the permissions' line.
    property bool showAccess: false
    property string modeProblem
    // One's own file or folder, not a link: its permissions can be changed.
    readonly property bool canChangeMode: one && facts.yours === true && facts.isLink !== true
                                          && facts.mode !== undefined
    // The permissions as the boxes show them: as changed, while the changes
    // are under way, otherwise as read.
    property var shownMode: undefined
    readonly property var mode: shownMode !== undefined ? shownMode : facts.mode
    // The numbers of the first and last of the changes asked for here and
    // not yet made (-1 when none). Each switches one bit on the item's mode
    // as it is then, so quick ones never undo each other; they're made in
    // the order asked, so the last one made means all are, and one asked
    // for before the dialog was opened again isn't counted.
    property int firstChange: -1
    property int lastChange: -1
    function setBit(bit, on) {
        shownMode = on ? (mode | bit) : (mode & ~bit)
        modeProblem = ""
        lastChange = fileOps.setModeBit(paths[0], bit, on)
        if (firstChange < 0)
            firstChange = lastChange
    }
    Connections {
        target: fileOps
        function onModeSet(ticket, path, problem, mode) {
            if (dialog.firstChange < 0 || ticket < dialog.firstChange || ticket > dialog.lastChange)
                return
            if (problem)
                dialog.modeProblem = problem
            // The last one in: the boxes show what the item has now, until
            // the rest of what's said about who may use it is read again.
            if (ticket === dialog.lastChange) {
                dialog.firstChange = -1
                dialog.lastChange = -1
                dialog.shownMode = mode >= 0 ? mode : undefined
                inspection.rereadMode()
            }
        }
    }
    function homeless(path) { return path.startsWith(places.home + "/") ? "~" + path.slice(places.home.length) : path }

    Inspection {
        id: inspection
        paths: dialog.paths
        // Read again with nothing more asked for since: the boxes follow
        // what's read from here on, whoever changed it last.
        onModeReread: if (dialog.firstChange < 0) dialog.shownMode = undefined
    }

    Keys.onEscapePressed: dialog.close()
    Keys.onReturnPressed: dialog.close()
    Keys.onEnterPressed: dialog.close()

    component FactLabel: RowLayout {
        property alias text: factName.text
        property string glyph
        property bool filled: false
        Layout.alignment: Qt.AlignTop
        spacing: 8
        Glyph {
            name: parent.glyph
            filled: parent.filled
            size: 14
            color: theme.secondaryForeground
        }
        FolioText {
            id: factName
            color: theme.secondaryForeground
            size: 13
        }
    }
    component FactValue: FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        color: theme.foreground
        size: 13
        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
    }

    GridLayout {
        Layout.fillWidth: true
        columns: 2
        rowSpacing: 10
        columnSpacing: 18

        FactLabel { visible: dialog.facts.missing === true; glyph: "close"; text: qsTr("Missing") }
        FactValue { visible: dialog.facts.missing === true; text: qsTr("It's no longer there."); color: theme.red }

        FactLabel {
            visible: dialog.one && !!dialog.facts.mime
            glyph: dialog.facts.isLink ? "link" : Format.kindGlyph(dialog.facts.kind || "")
            // A folder's type filled, so it stands apart from Location's.
            filled: dialog.isDir && !dialog.facts.isLink
            text: qsTr("Type")
        }
        FactValue {
            visible: dialog.one && !!dialog.facts.mime
            text: {
                translator.language // The type's name comes from the system, in the language of the moment.
                const mime = dialog.facts.mime || ""
                return mime ? qsTr("%1 (%2)").arg(backend.typeName(mime)).arg(mime) : ""
            }
        }

        // Where a link points, as it was written.
        FactLabel { visible: !!dialog.facts.linkTarget; glyph: "link"; text: qsTr("Target") }
        FactValue {
            visible: !!dialog.facts.linkTarget
            text: (dialog.facts.linkTarget ? dialog.homeless(dialog.facts.linkTarget) : "")
                  + (dialog.facts.brokenLink ? " " + qsTr("(missing)") : "")
        }

        FactLabel { visible: !!dialog.facts.location; glyph: "folder"; text: qsTr("Location") }
        FactValue { visible: !!dialog.facts.location; text: dialog.facts.location ? dialog.homeless(dialog.facts.location) : "" }

        // A file's own size; a folder's, or several items', as they're
        // counted, with how much room they take on the drive beside it.
        FactLabel { glyph: "drive"; text: qsTr("Size") }
        FactValue {
            objectName: "sizeValue"
            text: {
                translator.language
                const f = dialog.facts
                const bytes = dialog.one && !dialog.isDir && f.size !== undefined ? f.size : f.bytes
                if (bytes === undefined)
                    return qsTr("Counting…")
                const room = f.onDisk !== undefined && f.onDisk !== bytes ? qsTr("%1 on disk").arg(Format.size(f.onDisk)) : ""
                //: A size, as "1.2 MB (1,234,567 bytes)".
                let text = qsTr("%1 (%2 bytes)").arg(Format.size(bytes)).arg(Format.integer(bytes))
                if (room)
                    text += "\n" + room
                return inspection.measuring && (dialog.isDir || !dialog.one) ? text + "…" : text
            }
        }

        // What a folder, or a selection with folders in it, holds.
        readonly property bool holds: (dialog.isDir || !dialog.one) && dialog.facts.files !== undefined
        FactLabel { visible: parent.holds; glyph: "list"; text: qsTr("Contains") }
        FactValue {
            visible: parent.holds
            text: {
                translator.language
                const f = dialog.facts
                if (f.files === undefined)
                    return ""
                const parts = [qsTr("%Ln files", "", f.files), qsTr("%Ln folders", "", f.folders)]
                if (f.unreadable > 0)
                    parts.push(qsTr("%Ln unreadable", "", f.unreadable))
                return parts.join(", ")
            }
        }

        // Dates with the year in full: there's room for it here.
        FactLabel { visible: !!dialog.facts.created; glyph: "calendar"; text: qsTr("Created") }
        FactValue { objectName: "createdValue"; visible: !!dialog.facts.created; text: dialog.facts.created ? Format.fullStamp(dialog.facts.created, translator.dateLocale) : "" }
        FactLabel { visible: !!dialog.facts.modified; glyph: "recent"; text: qsTr("Modified") }
        FactValue { visible: !!dialog.facts.modified; text: dialog.facts.modified ? Format.fullStamp(dialog.facts.modified, translator.dateLocale) : "" }
        //: When the file was last read or opened.
        FactLabel { visible: !!dialog.facts.accessed; glyph: "eye"; text: qsTr("Accessed") }
        FactValue { visible: !!dialog.facts.accessed; text: dialog.facts.accessed ? Format.fullStamp(dialog.facts.accessed, translator.dateLocale) : "" }

        // As ls writes it, with the octal; the button beside it opens who
        // may do what, as boxes to tick when it's one's own.
        FactLabel { visible: dialog.facts.mode !== undefined; glyph: "lock"; text: qsTr("Permissions") }
        RowLayout {
            visible: dialog.facts.mode !== undefined
            Layout.fillWidth: true
            spacing: 6
            FactValue {
                objectName: "permissionsValue"
                Layout.fillWidth: false
                text: {
                    const p = dialog.facts.permissions || ""
                    return p ? p.slice(0, 3) + " " + p.slice(3, 6) + " " + p.slice(6, 9) + "  (" + dialog.facts.octal + ")" : ""
                }
            }
            // Up from Close comes here, and down goes on to the boxes when
            // they're open and can be ticked, or back to Close.
            IconButton {
                id: accessButton
                objectName: "accessButton"
                glyph: "info"
                glyphSize: 14
                implicitWidth: Math.round(24 * theme.textScale)
                implicitHeight: Math.round(24 * theme.textScale)
                focusPolicy: Qt.StrongFocus
                active: dialog.showAccess
                text: dialog.canChangeMode ? qsTr("Change permissions") : qsTr("Show permissions")
                onClicked: dialog.showAccess = !dialog.showAccess
                Keys.onReturnPressed: toggleAccess()
                Keys.onEnterPressed: toggleAccess()
                Keys.onDownPressed: {
                    if (dialog.showAccess && dialog.canChangeMode)
                        boxes.itemAt(0).forceActiveFocus(Qt.TabFocusReason)
                    else
                        closeButton.forceActiveFocus(Qt.TabFocusReason)
                }
                function toggleAccess() { dialog.showAccess = !dialog.showAccess }
                Rectangle {
                    visible: accessButton.activeFocus
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: Math.min(4, theme.radius) + 3
                    color: "transparent"
                    border.width: 2
                    border.color: theme.accent
                }
            }
            Item { Layout.fillWidth: true }
        }

        // The owner, the group and everyone else, a row each, with a box for
        // each thing they may do: for a folder, listing it, adding to it and
        // going into it.
        // It opens and closes by sliding, the dialog growing with it.
        Rectangle {
            objectName: "access"
            readonly property real openHeight: accessColumn.implicitHeight + 24
            visible: (dialog.showAccess || implicitHeight > 0) && dialog.facts.mode !== undefined
            Layout.columnSpan: 2
            Layout.fillWidth: true
            implicitHeight: dialog.showAccess ? openHeight : 0
            Behavior on implicitHeight { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
            clip: true
            radius: Math.min(4, theme.radius)
            color: Qt.alpha(theme.foreground, 0.05)
            ColumnLayout {
                id: accessColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 12
                spacing: 8
                GridLayout {
                    Layout.fillWidth: true
                    columns: 4
                    columnSpacing: 16
                    rowSpacing: 8
                    Repeater {
                        model: [
                            { who: dialog.facts.owner ? qsTr("Owner: %1").arg(dialog.facts.owner) : qsTr("Owner"), shift: 6 },
                            { who: dialog.facts.group ? qsTr("Group: %1").arg(dialog.facts.group) : qsTr("Group"), shift: 3 },
                            //: Everyone who is neither the owner nor in the group.
                            { who: qsTr("Others"), shift: 0 }
                        ]
                        delegate: FolioText {
                            required property var modelData
                            required property int index
                            Layout.row: index
                            Layout.column: 0
                            Layout.fillWidth: true
                            text: modelData.who
                            color: theme.secondaryForeground
                            size: 13
                            elide: Text.ElideRight
                        }
                    }
                    Repeater {
                        id: boxes
                        // Each person's read, write and run (or list, add and
                        // go into, for a folder). The arrows move between
                        // them as they're laid out, up from the top row to
                        // the button, down from the last to Close.
                        model: 9
                        delegate: FolioCheckBox {
                            required property int index
                            readonly property int bit: 1 << ((2 - Math.floor(index / 3)) * 3 + (2 - index % 3))
                            objectName: "access" + index
                            Layout.row: Math.floor(index / 3)
                            Layout.column: 1 + index % 3
                            enabled: dialog.canChangeMode
                            opacity: enabled ? 1 : 0.6
                            text: index % 3 === 0 ? (dialog.isDir ? qsTr("List") : qsTr("Read"))
                                : index % 3 === 1 ? qsTr("Write")
                                : (dialog.isDir ? qsTr("Access") : qsTr("Run"))
                            checked: ((dialog.mode || 0) & bit) !== 0
                            // Bound again, as a click sets it outright: one
                            // that couldn't be made shows as it was.
                            onToggled: {
                                dialog.setBit(bit, checked)
                                checked = Qt.binding(() => ((dialog.mode || 0) & bit) !== 0)
                            }
                            Keys.onUpPressed: (index < 3 ? accessButton : boxes.itemAt(index - 3)).forceActiveFocus(Qt.TabFocusReason)
                            Keys.onDownPressed: (index >= 6 ? closeButton : boxes.itemAt(index + 3)).forceActiveFocus(Qt.TabFocusReason)
                            // Left and right as they're drawn: mirrored, the first box is on the right.
                            Keys.onLeftPressed: step(LayoutMirroring.enabled ? 1 : -1)
                            Keys.onRightPressed: step(LayoutMirroring.enabled ? -1 : 1)
                            function step(by) {
                                const column = index % 3 + by
                                if (column >= 0 && column < 3)
                                    boxes.itemAt(index + by).forceActiveFocus(Qt.TabFocusReason)
                            }
                        }
                    }
                }
                FolioText {
                    visible: !dialog.canChangeMode || dialog.modeProblem !== ""
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    wrapMode: Text.Wrap
                    size: 12
                    color: dialog.modeProblem ? theme.red : theme.secondaryForeground
                    text: dialog.modeProblem ? dialog.modeProblem
                        : dialog.facts.isLink ? qsTr("A link's own permissions aren't used: its target's are.")
                        : qsTr("Only the owner can change permissions.")
                }
            }
        }
    }

    actions: [
        PlainButton {
            id: closeButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Close")
            primary: true
            onClicked: dialog.close()
            Keys.onUpPressed: if (dialog.facts.mode !== undefined) accessButton.forceActiveFocus(Qt.BacktabFocusReason)
        }
    ]
}
