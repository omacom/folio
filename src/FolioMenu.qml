import QtQuick
import QtQuick.Controls

// A menu in Folio's look: the theme's colors, a hairline border, entries
// tinted in the accent when highlighted, and no opening or closing
// animation. Used for the right-click menu, its submenus and the sort menu.
Menu {
    id: menu
    enter: null
    exit: null
    topPadding: 4
    bottomPadding: 4
    // Submenu entries (Open With, Share) are made from this.
    delegate: FolioMenuItem { }
    // As wide as its widest entry shown, so a long label (in any language)
    // never runs into its keys.
    width: {
        let widest = implicitBackgroundWidth
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (entry && entry.visible)
                widest = Math.max(widest, entry.implicitWidth + leftPadding + rightPadding)
        }
        return widest
    }

    background: Rectangle {
        implicitWidth: 240
        color: theme.background
        border.width: 1
        border.color: Qt.alpha(theme.foreground, 0.16)
        radius: Math.min(6, theme.radius)
    }

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside `near`. Maps into our own parent rather than calling
    // popup(near, ...), which would reparent the menu to a view or sidebar
    // delegate that disappears on reload. Mirrored, it opens leftward and
    // beside the item's right end; Menu mirrors neither by itself.
    function openAt(near, at) {
        if (!parent) {
            popup()
            return
        }
        // The menu's own `mirrored` is only set once it's open.
        const rtl = Qt.application.layoutDirection === Qt.RightToLeft || parent.LayoutMirroring.enabled
        if (near) {
            const x = Math.min(near.width / 2, 120)
            const p = parent.mapFromItem(near, rtl ? near.width - x : x, near.height / 2)
            popup(rtl ? p.x - width : p.x, p.y)
        } else if (at) {
            const p = parent.mapFromItem(null, at.x, at.y)
            popup(rtl ? p.x - width : p.x, p.y)
        } else {
            popup()
        }
    }

    // Opt-in Shift polling for menus with a Shift-modified action (Trash →
    // Delete…). Shift can go down or up anywhere while the menu's open, so
    // it's checked a few times a second rather than through key events. When
    // opened via Shift+F10, ignore the Shift key that opened the menu until
    // it is released and pressed again.
    property bool trackShift: false
    property bool shifted: false
    property bool waitingForShiftRelease: false

    function syncShift(ignoreInitial) {
        const down = fileOps.shiftHeld()
        waitingForShiftRelease = ignoreInitial === true && down
        shifted = !waitingForShiftRelease && down
    }

    Timer {
        interval: 50
        repeat: true
        running: menu.trackShift && menu.visible
        onTriggered: {
            const down = fileOps.shiftHeld()
            if (menu.waitingForShiftRelease) {
                if (!down)
                    menu.waitingForShiftRelease = false
                menu.shifted = false
            } else {
                menu.shifted = down
            }
        }
    }
}
