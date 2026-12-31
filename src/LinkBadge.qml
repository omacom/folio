import QtQuick

// The corner mark on a symbolic link's picture, in every view: a small
// chain on a rounded chip in the theme's colours, red when the link
// leads nowhere. The views place it inside the picture and shrink it
// when the picture is too small to hold the usual size.
Rectangle {
    id: badge

    // The link's kind: "broken", "loop" and "unreadable" are links that
    // don't work.
    property string kind
    property real size: 12

    readonly property bool invalid: kind === "broken" || kind === "loop" || kind === "unreadable"

    objectName: "linkBadge"
    width: size
    height: size
    // Same corner treatment as the grid's type tags: square when the
    // theme is, a slight round when cards are (see ExtBadge on discs).
    radius: Math.min(2, theme.radius)
    color: theme.lighterBackground
    border.width: 1
    border.color: invalid ? theme.red : theme.accent

    Glyph {
        anchors.centerIn: parent
        name: badge.invalid ? "link-chain-broken" : "link-chain"
        size: Math.max(4, badge.size - Math.max(2, Math.round(badge.size * 0.18)))
        stroke: Math.max(0.9, size / 8)
        scaled: false
        color: badge.invalid ? theme.red : theme.accent
    }
}
