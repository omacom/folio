import QtQuick
import QtQuick.Layouts
import Folio
import "Format.js" as Format

// Properties (Ctrl+I, or from the right-click menu): what an item is,
// where, how big, when it was made, changed and last opened, who owns it
// and who may read, change or run it, and where a link points. For several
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
        paths = targets
        closeButton.forceActiveFocus()
    }
    function close() { paths = [] }
    function homeless(path) { return path.startsWith(places.home + "/") ? "~" + path.slice(places.home.length) : path }

    Inspection {
        id: inspection
        paths: dialog.paths
    }

    Keys.onEscapePressed: dialog.close()
    Keys.onReturnPressed: dialog.close()
    Keys.onEnterPressed: dialog.close()

    component FactLabel: FolioText {
        color: theme.secondaryForeground
        size: 13
        Layout.alignment: Qt.AlignTop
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

        FactLabel { visible: dialog.facts.missing === true; text: qsTr("Missing") }
        FactValue { visible: dialog.facts.missing === true; text: qsTr("It's no longer there."); color: theme.red }

        FactLabel { visible: dialog.one && !!dialog.facts.mime; text: qsTr("Type") }
        FactValue {
            visible: dialog.one && !!dialog.facts.mime
            text: {
                translator.language // The type's name comes from the system, in the language of the moment.
                const mime = dialog.facts.mime || ""
                return mime ? qsTr("%1 (%2)").arg(backend.typeName(mime)).arg(mime) : ""
            }
        }

        // Where a link points, as it was written.
        FactLabel { visible: !!dialog.facts.linkTarget; text: qsTr("Target") }
        FactValue {
            visible: !!dialog.facts.linkTarget
            text: (dialog.facts.linkTarget ? dialog.homeless(dialog.facts.linkTarget) : "")
                  + (dialog.facts.brokenLink ? " " + qsTr("(missing)") : "")
        }

        FactLabel { visible: !!dialog.facts.location; text: qsTr("Location") }
        FactValue { visible: !!dialog.facts.location; text: dialog.facts.location ? dialog.homeless(dialog.facts.location) : "" }

        // A file's own size; a folder's, or several items', as they're
        // counted, with how much room they take on the drive beside it.
        FactLabel { text: qsTr("Size") }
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
        FactLabel { visible: parent.holds; text: qsTr("Contains") }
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

        FactLabel { visible: !!dialog.facts.created; text: qsTr("Created") }
        FactValue { visible: !!dialog.facts.created; text: dialog.facts.created ? Format.stamp(dialog.facts.created, translator.dateLocale) : "" }
        FactLabel { visible: !!dialog.facts.modified; text: qsTr("Modified") }
        FactValue { visible: !!dialog.facts.modified; text: dialog.facts.modified ? Format.stamp(dialog.facts.modified, translator.dateLocale) : "" }
        //: When the file was last read or opened.
        FactLabel { visible: !!dialog.facts.accessed; text: qsTr("Accessed") }
        FactValue { visible: !!dialog.facts.accessed; text: dialog.facts.accessed ? Format.stamp(dialog.facts.accessed, translator.dateLocale) : "" }

        FactLabel { visible: !!dialog.facts.owner; text: qsTr("Owner") }
        FactValue {
            visible: !!dialog.facts.owner
            //: The owner and the group a file belongs to, as "sam (users)".
            text: dialog.facts.group ? qsTr("%1 (%2)").arg(dialog.facts.owner).arg(dialog.facts.group) : (dialog.facts.owner || "")
        }
        FactLabel { visible: !!dialog.facts.permissions; text: qsTr("Permissions") }
        FactValue {
            visible: !!dialog.facts.permissions
            text: dialog.facts.permissions ? dialog.facts.permissions + "  " + dialog.facts.octal : ""
        }
    }

    actions: [
        PlainButton {
            id: closeButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Close")
            primary: true
            onClicked: dialog.close()
        }
    ]
}
