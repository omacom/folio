import QtQuick
import QtQuick.Controls

// A text field in Folio's look: a dark box with an accent edge while typing
// and the hint inside it, where it stays (no floating label animation).
TextField {
    id: field
    // What the field holds, said at its end once it's filled in and the
    // hint inside it has gone ("user"), so a filled-in form still says
    // which field is which.
    property string label
    readonly property bool labelled: label.length > 0 && (length > 0 || preeditText.length > 0)
    // A password field with an eye at its start that shows what's typed,
    // and hides it again: clicked, or reached with Tab and Space or Enter.
    property bool revealable: false
    property bool revealed: false
    // A glyph at its start saying what goes in it ("user", "folder").
    property string glyph
    font.family: theme.fontFamily
    font.pixelSize: Math.round(13 * theme.textScale)
    color: theme.brightForeground
    selectionColor: theme.accent
    selectedTextColor: theme.accentForeground
    // Material floats its own placeholder up onto the edge as a label, so
    // that one stays hidden and the hint below takes its place.
    placeholderTextColor: "transparent"
    leftPadding: revealable ? reveal.implicitWidth + 6 : glyph.length > 0 ? Math.round(36 * theme.textScale) : 12
    rightPadding: labelled ? fieldLabel.implicitWidth + 24 : 12
    topPadding: 9
    bottomPadding: 9
    background: Rectangle {
        implicitHeight: Math.round(38 * theme.textScale)
        color: theme.darkBackground
        border.width: 1
        border.color: field.activeFocus ? theme.accent : Qt.alpha(theme.foreground, 0.18)
        radius: Math.min(4, theme.radius)
    }

    FolioText {
        id: fieldLabel
        objectName: "fieldLabel"
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        visible: field.labelled
        text: field.label
        color: Qt.alpha(theme.secondaryForeground, 0.75)
        size: 11
    }

    Glyph {
        objectName: "fieldGlyph"
        visible: field.glyph.length > 0 && !field.revealable
        anchors.left: parent.left
        anchors.leftMargin: Math.round(10 * theme.textScale)
        anchors.verticalCenter: parent.verticalCenter
        name: field.glyph
        size: 16
        color: Qt.alpha(theme.secondaryForeground, 0.75)
    }

    IconButton {
        id: reveal
        objectName: "reveal"
        visible: field.revealable
        anchors.left: parent.left
        anchors.leftMargin: 2
        anchors.verticalCenter: parent.verticalCenter
        implicitWidth: Math.round(32 * theme.textScale)
        implicitHeight: Math.round(32 * theme.textScale)
        glyphSize: 16
        quiet: true
        // In the Tab order after the field it's in; lit while it has the
        // keyboard.
        focusPolicy: Qt.TabFocus
        active: visualFocus
        glyph: field.revealed ? "eye-off" : "eye"
        text: field.revealed ? qsTr("Hide the password") : qsTr("Show the password")
        onClicked: field.revealed = !field.revealed
        Keys.onReturnPressed: field.revealed = !field.revealed
        Keys.onEnterPressed: field.revealed = !field.revealed
    }

    FolioText {
        x: field.leftPadding
        width: field.width - field.leftPadding - field.rightPadding
        anchors.verticalCenter: parent.verticalCenter
        visible: field.length === 0 && field.preeditText.length === 0
        text: field.placeholderText
        color: theme.secondaryForeground
        font: field.font
        elide: Text.ElideRight
    }
}
