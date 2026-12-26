import QtQuick
import QtQuick.Layouts
import QtQuick.Controls

// Formatting a drive, as Omarchy's format-drive does: the whole drive
// erased to one partition under the name given here, exFAT (which Linux,
// macOS and Windows all read) unless another filesystem is picked. The
// drive is named the way it's known (its name, maker, model and size), and
// erasing it is said plainly. Format is red and never the default: Enter
// and Escape cancel.
FolioDialog {
    id: dialog

    // The drive, as fileOps.driveAt() describes it, or null when closed.
    property var drive: null
    // What this machine can format it as, and which is picked.
    property var choices: []
    property int choice: 0
    readonly property var picked: choices.length > choice ? choices[choice] : ({ type: "exfat", labelLimit: 11 })

    title: qsTr("Format Drive")
    edge: theme.red
    cardWidth: 480
    visible: drive !== null
    onScrimClicked: close()

    function open(target) {
        choices = fileOps.formatChoices()
        choice = 0
        drive = target
        field.text = target.label.slice(0, field.maximumLength)
        field.forceActiveFocus()
        field.selectAll()
    }
    function close() { drive = null }
    function format() {
        const id = drive.id
        const name = field.text
        const type = picked.type
        close()
        fileOps.format(id, name, type)
    }

    Keys.onEscapePressed: dialog.close()

    GridLayout {
        id: driveRow
        Layout.fillWidth: true
        readonly property bool stacked: dialog.choices.length > 1
            && width < driveGlyph.implicitWidth + fsButton.implicitWidth + 140
        columns: stacked ? 2 : 3
        columnSpacing: 14
        rowSpacing: 10
        Glyph { id: driveGlyph; name: "drive"; color: theme.foreground }
        ColumnLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: 2
            FolioText {
                Layout.fillWidth: true
                visible: !!dialog.drive && dialog.drive.label.length > 0
                text: dialog.drive ? dialog.drive.label : ""
                color: theme.brightForeground
                elide: Text.ElideRight
            }
            FolioText {
                Layout.fillWidth: true
                text: dialog.drive ? dialog.drive.title : ""
                color: dialog.drive && dialog.drive.label.length > 0 ? theme.secondaryForeground : theme.brightForeground
                elide: Text.ElideRight
            }
        }
        // What it'll be formatted as, exFAT unless another is picked when
        // there's more than one to pick from; what it's good for is said
        // on hover.
        FolioText {
            visible: dialog.choices.length === 1
            text: dialog.picked.name || ""
            color: theme.secondaryForeground
            HoverHandler { id: fsHover }
            FolioToolTip {
                visible: fsHover.hovered && (dialog.picked.detail || "").length > 0
                text: dialog.picked.detail || ""
            }
        }
        PlainButton {
            id: fsButton
            visible: dialog.choices.length > 1
            Layout.columnSpan: driveRow.stacked ? 2 : 1
            Layout.fillWidth: driveRow.stacked
            Layout.maximumWidth: driveRow.stacked
                ? driveRow.width
                : Math.max(0, driveRow.width - driveGlyph.implicitWidth - 2 * driveRow.columnSpacing)
            text: (dialog.picked.name || "") + "  ▾"
            FolioToolTip {
                visible: fsButton.hovered && (dialog.picked.detail || "").length > 0
                text: dialog.picked.detail || ""
            }
            onClicked: fsMenu.popup(fsButton, 0, fsButton.height + 4)
            FolioMenu {
                id: fsMenu
                Repeater {
                    model: dialog.choices
                    FolioMenuItem {
                        required property var modelData
                        required property int index
                        text: modelData.name
                        tip: modelData.detail
                        checked: dialog.choice === index
                        onTriggered: dialog.choice = index
                    }
                }
            }
        }
    }
    PlainField {
        id: field
        Layout.fillWidth: true
        // The longest name the picked filesystem keeps.
        maximumLength: dialog.picked.labelLimit
        placeholderText: qsTr("Name")
        Accessible.name: qsTr("Drive name")
        // Typing the name and pressing Enter mustn't erase the drive.
        Keys.onReturnPressed: cancelButton.forceActiveFocus()
        Keys.onEnterPressed: cancelButton.forceActiveFocus()
    }
    FolioText {
        Layout.fillWidth: true
        text: qsTr("Everything on this drive will be erased. This can't be undone.")
        color: theme.red
        wrapMode: Text.Wrap
    }
    actions: [
        PlainButton {
            id: cancelButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Format")
            destructive: true
            onClicked: dialog.format()
        }
    ]
}
