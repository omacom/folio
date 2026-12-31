import QtQuick

// Text in the system's fixed-width font (Omarchy's pick), followed live:
// `size` is its pixel size at Omarchy's default text size, and the system's
// size scales it (Theme.textScale). Always plain text unless a caller asks
// otherwise, so filenames and messages with "<" or "&" never parse as markup.
Text {
    property real size: 13
    // Space between the letters, left out where they join: in Arabic script,
    // and in Hindi and Bengali with a line along the top.
    property real tracking: 0
    font.letterSpacing: tracking > 0 && ["ar", "bn", "fa", "hi", "ur"].includes(translator.language) ? 0 : tracking
    font.family: theme.fontFamily
    font.pixelSize: Math.round(size * theme.textScale)
    textFormat: Text.PlainText
}
