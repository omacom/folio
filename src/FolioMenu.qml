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

    // Pause item hover while stepping with the keyboard so scrolling a long
    // menu doesn't move another row under a stationary pointer and steal Return.
    property bool ignoreHover: false
    property point hoverAnchor: Qt.point(-1, -1)
    onAboutToShow: {
        ignoreHover = false
        hoverAnchor = Qt.point(-1, -1)
        assignAccessKeys()
    }
    onShiftedChanged: if (visible) Qt.callLater(assignAccessKeys)

    function isAccessLetter(ch) {
        if (!ch || ch.length !== 1)
            return false
        if (/[\u3040-\u30ff\u3400-\u9fff\uf900-\ufaff\uac00-\ud7af]/.test(ch))
            return false
        return ch.toLocaleLowerCase() !== ch.toLocaleUpperCase()
            || /[\u05d0-\u05ea\u0621-\u064a\u0671-\u06d3]/.test(ch)
    }

    function isWordStart(text, idx) {
        if (idx === 0)
            return true
        return /[\s\-/(\[]/.test(text.charAt(idx - 1))
    }

    // Assign a unique underlined access key to each shown, enabled entry:
    // Pass 1 takes unused word-initial letters so every entry with a free
    // initial (e.g. "Open With" -> W, "Make Executable" -> M) keeps it;
    // Pass 2 falls back to the first unused inner letter.
    function assignAccessKeys() {
        const used = ({})
        const eligible = []
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (!entry || entry.accessKey === undefined)
                continue
            entry.accessKey = ""
            entry.accessKeyIndex = -1
            if (entry.shown !== false && entry.enabled && entry.activeFocusOnTab && entry.text)
                eligible.push(entry)
        }
        const remaining = []
        for (let i = 0; i < eligible.length; ++i) {
            const entry = eligible[i]
            const t = entry.text
            let matched = false
            for (let j = 0; j < t.length; ++j) {
                if (!isWordStart(t, j))
                    continue
                const ch = t.charAt(j)
                if (!isAccessLetter(ch))
                    continue
                const key = ch.toLocaleLowerCase()
                if (!used[key]) {
                    used[key] = true
                    entry.accessKey = key
                    entry.accessKeyIndex = j
                    matched = true
                    break
                }
            }
            if (!matched)
                remaining.push(entry)
        }
        for (let i = 0; i < remaining.length; ++i) {
            const entry = remaining[i]
            const t = entry.text
            for (let j = 0; j < t.length; ++j) {
                const ch = t.charAt(j)
                if (!isAccessLetter(ch))
                    continue
                const key = ch.toLocaleLowerCase()
                if (!used[key]) {
                    used[key] = true
                    entry.accessKey = key
                    entry.accessKeyIndex = j
                    break
                }
            }
        }
    }

    function focusFirst() {
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (entry && entry.shown !== false && entry.enabled && entry.activeFocusOnTab) {
                contentItem.positionViewAtIndex(i, ListView.Contain)
                currentIndex = i
                entry.forceActiveFocus(Qt.TabFocusReason)
                return
            }
        }
        contentItem.forceActiveFocus()
    }

    function handleAccessKey(event) {
        if (event.isAutoRepeat)
            return
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
            return
        const raw = event.text || ""
        if (raw.length !== 1 || !isAccessLetter(raw))
            return
        const key = raw.toLocaleLowerCase()
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (!entry || !entry.visible || !entry.enabled || !entry.activeFocusOnTab)
                continue
            if (entry.accessKey !== key)
                continue
            const prev = currentIndex >= 0 ? itemAt(currentIndex) : null
            if (prev && prev !== entry && prev.subMenu && prev.subMenu.visible)
                prev.subMenu.close()
            currentIndex = i
            if (entry.subMenu) {
                if (menuHover.hovered) {
                    ignoreHover = true
                    hoverAnchor = menuHover.point.scenePosition
                }
                const sub = entry.subMenu
                const targetParent = sub.parent || sub.Overlay.overlay || menu.parent
                if (targetParent) {
                    const subW = sub.width > 0 ? sub.width : sub.implicitWidth
                    const subH = sub.height > 0 ? sub.height : sub.implicitHeight
                    const preferred = entry.mapToItem(targetParent, entry.mirrored ? -subW : entry.width, -sub.topPadding)
                    let sx = preferred.x
                    if (sx + subW > targetParent.width || sx < 0)
                        sx = entry.mapToItem(targetParent, entry.mirrored ? entry.width : -subW, -sub.topPadding).x
                    sub.x = Math.max(0, Math.min(sx, Math.max(0, targetParent.width - subW)))
                    sub.y = Math.max(0, Math.min(preferred.y, Math.max(0, targetParent.height - subH)))
                }
                sub.open()
                sub.focusFirst()
            } else {
                entry.triggered()
                if (menu.visible)
                    menu.dismiss()
            }
            event.accepted = true
            return
        }
    }

    // Move highlight up or down, wrapping around at the top and bottom and
    // skipping hidden, disabled, and separator entries.
    function step(event, delta) {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) {
            event.accepted = true
            return
        }
        const start = currentIndex >= 0 ? currentIndex : (delta > 0 ? count - 1 : 0)
        for (let i = 1; i <= count; ++i) {
            const idx = (start + delta * i + count) % count
            const entry = itemAt(idx)
            if (entry && entry.visible && entry.enabled && entry.activeFocusOnTab) {
                const prev = currentIndex >= 0 ? itemAt(currentIndex) : null
                if (prev && prev !== entry && prev.subMenu && prev.subMenu.visible)
                    prev.subMenu.close()
                if (menuHover.hovered) {
                    ignoreHover = true
                    hoverAnchor = menuHover.point.scenePosition
                }
                contentItem.positionViewAtIndex(idx, ListView.Contain)
                currentIndex = idx
                entry.forceActiveFocus(delta > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason)
                event.accepted = true
                return
            }
        }
        event.accepted = true
    }

    contentItem: ListView {
        focus: true
        implicitHeight: contentHeight
        model: menu.contentModel
        interactive: Window.window
                     ? contentHeight + menu.topPadding + menu.bottomPadding > menu.height
                     : false
        clip: true
        currentIndex: menu.currentIndex
        ScrollIndicator.vertical: ScrollIndicator { }
        HoverHandler {
            id: menuHover
            onPointChanged: {
                if (!menu.ignoreHover)
                    return
                const p = point.scenePosition
                if (Math.abs(p.x - menu.hoverAnchor.x) > 1 || Math.abs(p.y - menu.hoverAnchor.y) > 1)
                    menu.ignoreHover = false
            }
            onHoveredChanged: if (!hovered) menu.ignoreHover = false
        }
        Keys.onUpPressed: (event) => menu.step(event, -1)
        Keys.onDownPressed: (event) => menu.step(event, 1)
        Keys.onPressed: (event) => menu.handleAccessKey(event)
    }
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
