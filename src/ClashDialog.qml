import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Asks what to do when a name is already taken where files are going,
// before anything is copied or moved: replace what's there (it goes to the
// trash, so undo can bring it back), merge a folder into the folder, skip
// it, or keep both, the new one under a "(copy)" name. Keep Both is the
// default; Escape or a click outside cancels the whole operation.
FolioDialog {
    id: dialog

    readonly property var clash: fileOps.clash
    readonly property bool merge: clash.merge === true
    readonly property int others: clash.others || 0

    title: qsTr("“%1” already exists in %2.").arg(clash.name || "").arg(clash.folder || "")
    visible: !!clash.name
    onScrimClicked: fileOps.dropClash()
    // Each clash starts on Keep Both; "for the others" is asked afresh for
    // each operation.
    function reset() {
        forAll.checked = false
        if (visible)
            keepBoth.forceActiveFocus()
    }

    onClashChanged: if (visible && clash.name) keepBoth.forceActiveFocus()
    onVisibleChanged: reset()
    // Defensive: focus even if loaded already visible (no false -> true transition).
    Component.onCompleted: if (visible) reset()

    function answer(choice) {
        fileOps.answerClash(choice, forAll.checked && others > 0)
    }

    Keys.onEscapePressed: fileOps.dropClash()

    FolioText {
        Layout.fillWidth: true
        text: dialog.merge ? qsTr("Merging adds what's in this folder to the one there. What has the same name inside is replaced, and the replaced items go to the trash.")
                           : qsTr("Replacing moves the one there now to the trash.")
        color: theme.foreground
        wrapMode: Text.Wrap
    }

    AbstractButton {
        id: forAll
        visible: dialog.others > 0
        Layout.fillWidth: true
        checkable: true
        text: qsTr("Do this for the other %Ln clashes", "", dialog.others)
        Accessible.name: text
        Keys.onReturnPressed: toggle()
        Keys.onEnterPressed: toggle()
        contentItem: RowLayout {
            spacing: 10
            Rectangle {
                implicitWidth: Math.round(18 * theme.textScale)
                implicitHeight: Math.round(18 * theme.textScale)
                radius: Math.min(3, theme.radius)
                color: forAll.checked ? theme.accent : "transparent"
                border.width: forAll.checked ? 0 : 1
                border.color: forAll.visualFocus ? theme.accent : Qt.alpha(theme.foreground, 0.4)
                Glyph {
                    anchors.centerIn: parent
                    visible: forAll.checked
                    name: "check"
                    size: 14
                    stroke: 2
                    color: theme.accentForeground
                }
            }
            FolioText {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: forAll.text
                color: forAll.visualFocus ? theme.brightForeground : theme.foreground
            }
        }
    }

    Flow {
        id: actions
        Layout.fillWidth: true
        readonly property real singleLineWidth: {
            let total = 0, shown = 0
            for (let i = 0; i < children.length; ++i) {
                const child = children[i]
                if (child.visible && child.implicitWidth > 0) {
                    total += child.implicitWidth
                    shown++
                }
            }
            return shown > 0 ? total + (shown - 1) * spacing : 0
        }
        Layout.alignment: Qt.AlignRight
        Layout.maximumWidth: Math.ceil(singleLineWidth)
        spacing: 10
        PlainButton {
            id: replace
            width: Math.min(implicitWidth, actions.width)
            text: dialog.merge ? qsTr("Merge") : qsTr("Replace")
            onClicked: dialog.answer("replace")
            KeyNavigation.right: skip
        }
        PlainButton {
            id: skip
            width: Math.min(implicitWidth, actions.width)
            text: qsTr("Skip")
            onClicked: dialog.answer("skip")
            KeyNavigation.left: replace
            KeyNavigation.right: keepBoth
        }
        PlainButton {
            id: keepBoth
            width: Math.min(implicitWidth, actions.width)
            text: qsTr("Keep Both")
            primary: true
            onClicked: dialog.answer("both")
            KeyNavigation.left: skip
        }
    }
}
