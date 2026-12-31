import QtQuick
import QtQuick.Controls

// A text field in Folio's look: a dark box with an accent edge while typing
// and the hint inside it, where it stays (no floating label animation).
TextField {
    id: field
    // Optional spell check: a misspelling turns the field border red. The
    // checker skips custom-dictionary words and whitelisted file extensions.
    property var spellChecker: null
    property var spellingMisses: []
    onTextChanged: spellingMisses = spellChecker ? spellChecker.check(text) : []
    onSpellCheckerChanged: spellingMisses = spellChecker ? spellChecker.check(text) : []
    font.family: theme.fontFamily
    font.pixelSize: Math.round(13 * theme.textScale)
    color: theme.brightForeground
    selectionColor: theme.accent
    selectedTextColor: theme.accentForeground
    // Material floats its own placeholder up onto the edge as a label, so
    // that one stays hidden and the hint below takes its place.
    placeholderTextColor: "transparent"
    leftPadding: 12
    rightPadding: 12
    topPadding: 9
    bottomPadding: 9
    background: Rectangle {
        implicitHeight: Math.round(38 * theme.textScale)
        color: theme.darkBackground
        border.width: 1
        border.color: field.spellingMisses.length > 0 ? theme.red
                        : field.activeFocus ? theme.accent : Qt.alpha(theme.foreground, 0.18)
        radius: Math.min(4, theme.radius)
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
