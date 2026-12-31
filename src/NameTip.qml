import QtQuick
import QtQuick.Controls

// The whole of a text cut short with "…": shown over it after a moment with
// the mouse on it, or a little longer with the keyboard's cursor resting on
// its item, as moving through items with the arrows stops on each only
// briefly. Never for a text that fits, and never two at once: whichever of
// the mouse and the keyboard came onto a name cut short last shows it, the
// other's put away until it moves again.
//
// Made only for a text cut short, through a Loader, so the many rows and
// tiles whose names fit carry none.
FolioToolTip {
    id: tip
    objectName: "nameTip"
    // Only to be read: the mouse's hover and clicks pass through it to the
    // row or tile it may cover, which would otherwise lose the hover to it
    // when it comes up under a mouse at rest.
    enabled: false
    // Shown and put away by what's below alone: neither Escape nor a click
    // elsewhere closes it behind their back.
    closePolicy: Popup.NoAutoClose

    // The text that may be cut short, and what to show for it: its own
    // text, unless said otherwise.
    required property Text target
    parent: target
    property bool truncated: target.truncated
    property bool hovered: false
    // Where the mouse is over it, when known: moving it there counts as
    // coming onto it again.
    property point pointer
    property bool keyed: false

    // The window keeps the turns (Main.qml); without one, each shows alone.
    readonly property var host: target.Window.window
    readonly property bool turns: !!host && host.tipTurn !== undefined
    function take(turn) {
        if (!turns)
            return
        host.tipTurn += 1
        host[turn] = host.tipTurn
    }
    onHoveredChanged: if (hovered && truncated) take("pointedTipTurn")
    onPointerChanged: if (hovered && truncated && turns && host.keyedTipTurn > host.pointedTipTurn) take("pointedTipTurn")
    onKeyedChanged: if (keyed && truncated) take("keyedTipTurn")
    // Made while already pointed at, or on the cursor (a name that's just
    // been cut short by a narrower window): its turn then.
    Component.onCompleted: {
        if (hovered && truncated)
            take("pointedTipTurn")
        else if (keyed && truncated)
            take("keyedTipTurn")
    }

    text: target.text
    delay: hovered ? 600 : 1000
    visible: truncated && ((hovered && (!turns || host.pointedTipTurn >= host.keyedTipTurn))
                           || (keyed && (!turns || host.keyedTipTurn > host.pointedTipTurn)))
}
