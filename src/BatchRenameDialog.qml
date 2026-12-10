import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Renaming several selected items (F2) in one folder: text to replace in
// each of their names, and what with, as it is or as a pattern, before
// their extensions unless those are asked for too. Each name and what it
// would become are listed as it's typed, with how many change or why they
// can't; a click on one puts it in Replace. Enter renames them all as one
// change to undo, Escape leaves them alone.
FolioDialog {
    id: dialog

    property var paths: []
    // Why renaming refused, which only the drive can say (a name that's
    // taken); it stands until what's asked changes.
    property string applyProblem: ""
    readonly property var preview: fileOps.renamePreview(paths, findField.text, replaceField.text, regexBox.checked,
                                                         extensionBox.checked)
    readonly property string problem: applyProblem || preview.problem
    // Not held back by applyProblem: the drive may say otherwise next time.
    readonly property bool ready: preview.count > 0 && preview.problem.length === 0
    // The row whose name a click put in Replace, not edited since; -1 for
    // none.
    property int filledRow: -1
    // That name left empty while there's nothing to replace it with yet:
    // what with is asked for, not wrong.
    readonly property bool replacementAsked: filledRow >= 0 && preview.empty && replaceField.text.length === 0
    readonly property int rowHeight: Math.round(28 * theme.textScale)

    title: qsTr("Rename")
    visible: paths.length > 0
    onScrimClicked: close()

    function open(targets) {
        // First, so that resetting the checkboxes puts no name back.
        filledRow = -1
        findField.text = ""
        replaceField.text = ""
        extensionBox.checked = false
        regexBox.checked = false
        applyProblem = ""
        paths = targets
        findField.forceActiveFocus()
    }
    function close() {
        paths = []
        applyProblem = ""
    }
    function submit() {
        if (!ready)
            return
        applyProblem = fileOps.renameAll(paths, findField.text, replaceField.text, regexBox.checked,
                                         extensionBox.checked)
        if (applyProblem.length === 0)
            close()
    }
    function fill(row) {
        put(row)
        findField.forceActiveFocus()
    }
    // A row's name in Replace as the checkboxes have it now.
    function put(row) {
        const part = fileOps.searchedPart(paths[row], extensionBox.checked)
        // As a pattern, escaped so that it finds just itself.
        findField.text = regexBox.checked ? part.replace(/[\\^$.|?*+()[\]{}]/g, "\\$&") : part
        filledRow = row
    }
    // Either checkbox changes what's asked; a name a click put in Replace
    // follows it, keyboard left where it is.
    function rechecked() {
        applyProblem = ""
        if (filledRow >= 0)
            put(filledRow)
    }

    Keys.onEscapePressed: dialog.close()

    // Each field has its label above it: a hint inside one goes once it's
    // typed in, and both are typed in.
    ColumnLayout {
        Layout.fillWidth: true
        spacing: 6
        FolioText {
            id: findLabel
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Replace")
            color: theme.foreground
            wrapMode: Text.Wrap
        }
        PlainField {
            id: findField
            Layout.fillWidth: true
            Accessible.name: findLabel.text
            onTextChanged: dialog.applyProblem = ""
            onTextEdited: dialog.filledRow = -1
            onAccepted: dialog.submit()
        }
    }
    ColumnLayout {
        Layout.fillWidth: true
        spacing: 6
        FolioText {
            id: replaceLabel
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Replace with")
            color: theme.foreground
            wrapMode: Text.Wrap
        }
        PlainField {
            id: replaceField
            Layout.fillWidth: true
            Accessible.name: replaceLabel.text
            onTextChanged: dialog.applyProblem = ""
            onAccepted: dialog.submit()
        }
    }
    // Side by side while both fit, the second under the first when not.
    Flow {
        Layout.fillWidth: true
        spacing: 24
        FolioCheckBox {
            id: extensionBox
            width: Math.min(implicitWidth, parent.width)
            text: qsTr("Include extension")
            onCheckedChanged: dialog.rechecked()
        }
        FolioCheckBox {
            id: regexBox
            width: Math.min(implicitWidth, parent.width)
            text: qsTr("Regex")
            onCheckedChanged: dialog.rechecked()
        }
    }
    // The examples are patterns, the same in every language. Without the
    // extension, ^ and $ are the ends of what's before it.
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: regexBox.checked
        text: qsTr("Perl-style pattern (PCRE2). \\1 is the first group.")
              + "\n^ → 2026-  ·  $ → -v2  ·  (\\w+)-(\\w+) → \\2-\\1"
        color: theme.secondaryForeground
        wrapMode: Text.Wrap
    }
    // Aligned explicitly, so that it's mirrored: it can start with a file
    // name. Asking for what to replace, or what with, isn't a problem, so
    // it's not in red.
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: dialog.replacementAsked ? qsTr("Type what to replace it with.")
              : dialog.problem
                || (dialog.preview.count > 0 ? qsTr("%Ln names change.", "", dialog.preview.count)
                                             : qsTr("No names change."))
        color: dialog.problem.length > 0 && !dialog.replacementAsked
               && dialog.problem !== qsTr("Type what to replace.") ? theme.red : theme.foreground
        wrapMode: Text.Wrap
    }
    FolioText {
        id: listHint
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: qsTr("Click a name to put it in Replace.")
        color: theme.secondaryForeground
        wrapMode: Text.Wrap
    }
    Rectangle {
        objectName: "namesBox"
        Layout.fillWidth: true
        Layout.preferredHeight: (1 + Math.min(8, dialog.paths.length)) * dialog.rowHeight + 2
        color: theme.darkBackground
        border.width: 1
        border.color: list.activeFocus ? theme.accent : Qt.alpha(theme.foreground, 0.18)
        radius: Math.min(4, theme.radius)
        clip: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 1
            spacing: 0
            RowLayout {
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.rowHeight
                Layout.leftMargin: 12
                Layout.rightMargin: 12
                spacing: 12
                FolioText {
                    Layout.fillWidth: true
                    Layout.preferredWidth: 1
                    horizontalAlignment: Text.AlignLeft
                    text: qsTr("Current")
                    color: theme.secondaryForeground
                    elide: Text.ElideRight
                }
                FolioText {
                    Layout.fillWidth: true
                    Layout.preferredWidth: 1
                    horizontalAlignment: Text.AlignLeft
                    text: qsTr("New")
                    color: theme.secondaryForeground
                    elide: Text.ElideRight
                }
            }
            // One row per item, and the same rows while typing changes only
            // what's in them, so the list stays where it was scrolled to.
            // Up and Down move along it, and Enter or Space does what a
            // click does.
            ListView {
                id: list
                Layout.fillWidth: true
                Layout.fillHeight: true
                Accessible.name: listHint.text
                activeFocusOnTab: true
                keyNavigationEnabled: true
                clip: true
                interactive: contentHeight > height
                boundsBehavior: Flickable.StopAtBounds
                highlightMoveDuration: 0
                model: dialog.paths.length
                ScrollBar.vertical: FolioScrollBar { }
                Keys.onReturnPressed: dialog.fill(currentIndex)
                Keys.onEnterPressed: dialog.fill(currentIndex)
                Keys.onSpacePressed: dialog.fill(currentIndex)
                delegate: Rectangle {
                    id: row
                    required property int index
                    // Missing for the moment the items change before what's
                    // said of them does.
                    readonly property string from: dialog.preview.names[index]?.from ?? ""
                    readonly property string to: dialog.preview.names[index]?.to ?? ""
                    width: list.width
                    height: dialog.rowHeight
                    color: list.activeFocus && index === list.currentIndex ? Qt.alpha(theme.accent, 0.18) : "transparent"
                    // Aligned explicitly, so that they're mirrored, as file
                    // rows are.
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 12
                        anchors.rightMargin: 12
                        spacing: 12
                        FolioText {
                            id: fromText
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            horizontalAlignment: Text.AlignLeft
                            text: row.from
                            color: theme.foreground
                            elide: Text.ElideMiddle
                        }
                        FolioText {
                            id: toText
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            horizontalAlignment: Text.AlignLeft
                            text: row.to
                            // A name that changes stands out.
                            color: row.to !== row.from ? theme.yellow : theme.foreground
                            elide: Text.ElideMiddle
                        }
                    }
                    MouseArea {
                        id: rowArea
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: {
                            list.currentIndex = row.index
                            dialog.fill(row.index)
                        }
                        // Both names in full, when either is cut short.
                        FolioToolTip {
                            visible: rowArea.containsMouse && (fromText.truncated || toText.truncated)
                            text: row.from + "\n" + row.to
                        }
                    }
                }
            }
        }
    }
    actions: [
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Rename")
            primary: true
            enabled: dialog.ready
            opacity: enabled ? 1 : 0.45
            onClicked: dialog.submit()
        }
    ]
}
