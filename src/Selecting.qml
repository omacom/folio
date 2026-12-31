import QtQuick

// How a view selects, shared by the grid, the list and the column view:
// click selects one, Shift+click or Shift+arrows a range from the anchor,
// Ctrl+click or Alt+click adds or removes one, and moving the cursor with the
// arrows selects what it lands on. Ctrl+arrows move the cursor alone, leaving
// the selection as it is, and Ctrl+Space then adds or removes the item under
// it. The selection itself lives in the folder model.
QtObject {
    id: selecting

    // The ListView or GridView whose currentIndex is the cursor.
    required property var view
    readonly property Connections viewChanges: Connections {
        target: selecting.view
        function onCurrentIndexChanged() { selecting.cursorMoved() }
    }
    property int anchor: -1
    // The anchor's item, so its row is found again when rows come or go
    // above it (a folder opening in the list's tree): it can be on the
    // other side of them from the cursor.
    property string anchorPath: ""
    function setAnchor(row) {
        anchor = row
        anchorPath = row >= 0 ? (backend.folder.get(row).path || "") : ""
    }
    // Set while the cursor is moved on purpose, so moving it doesn't also
    // reset the selection.
    property bool quiet: false
    // Vim's visual mode (v): the cursor moves extend the selection from the
    // anchor until v, Escape, a click, or a file action ends it.
    property bool visualMode: false

    function moveTo(index) {
        quiet = true
        view.currentIndex = index
        quiet = false
        placed()
    }

    // The item the cursor is on. Rows coming or going above it (a folder
    // opening in the list's tree) move the cursor's row without moving the
    // cursor: that isn't a move, and leaves the selection alone.
    property string cursorPath: ""
    function placed() {
        cursorPath = view.currentIndex >= 0 ? (backend.folder.get(view.currentIndex).path || "") : ""
    }

    // The cursor moved by the keyboard (or the view itself).
    function cursorMoved() {
        if (quiet)
            return
        const path = view.currentIndex >= 0 ? (backend.folder.get(view.currentIndex).path || "") : ""
        if (path.length > 0 && path === cursorPath) {
            // Still on its item: the anchor stays on its own item too.
            if (anchorPath.length > 0)
                anchor = backend.folder.indexOfPath(anchorPath)
            return
        }
        if (visualMode && view.currentIndex >= 0) {
            if (anchor < 0)
                setAnchor(view.currentIndex)
            backend.folder.selectRange(anchor, view.currentIndex, false)
            view.positionViewAtIndex(view.currentIndex, ListView.Contain)
            placed()
            return
        }
        backend.folder.selectOnly(view.currentIndex)
        setAnchor(view.currentIndex)
        view.positionViewAtIndex(view.currentIndex, ListView.Contain)
        placed()
    }

    function click(index, modifiers) {
        if (index < 0)
            return
        visualMode = false
        const adding = (modifiers & (Qt.AltModifier | Qt.ControlModifier)) !== 0
        if (modifiers & Qt.ShiftModifier) {
            // With no anchor (let go of by a click on empty space), the
            // range starts here, for the next Shift+click to extend.
            if (anchor < 0)
                setAnchor(index)
            backend.folder.selectRange(anchor, index, adding)
        } else if (adding) {
            backend.folder.toggleSelected(index)
            setAnchor(index)
        } else {
            backend.folder.selectOnly(index)
            setAnchor(index)
        }
        moveTo(index)
    }

    // How many items Page Up and Page Down move by: a screenful, less one
    // row so the one paged from stays in sight.
    property int pageStep: 1
    // Whether the view lays items out in a grid (arrows step in all four directions).
    property bool grid: false

    // Modifiers reserved for window/pane shortcuts (Alt+Left/Right/Up/Home,
    // Ctrl+…, Meta+…); view navigation leaves combos with any of these alone.
    readonly property int commandModifiers: Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier

    // A plain key without Shift or any command modifier (KeypadModifier is fine).
    function plain(event) {
        return (event.modifiers & (commandModifiers | Qt.ShiftModifier)) === 0
    }

    // Page Up and Page Down move the cursor a screenful, Home and End to
    // the first or last item, selecting what it lands on (and collapsing any
    // range if already at the boundary); with Shift they extend the selection,
    // as Shift+arrows do. Returns whether the key was one of them.
    function page(event) {
        // Leave Ctrl/Alt/Meta combos (e.g. Alt+Home, Ctrl+Home/End) alone.
        if (event.modifiers & commandModifiers)
            return false
        if (event.key !== Qt.Key_PageUp && event.key !== Qt.Key_PageDown
                && event.key !== Qt.Key_Home && event.key !== Qt.Key_End)
            return false
        event.accepted = true
        if (view.count === 0)
            return true
        const from = Math.max(0, view.currentIndex)
        const to = event.key === Qt.Key_Home ? 0
                 : event.key === Qt.Key_End ? view.count - 1
                 : Math.max(0, Math.min(view.count - 1, from + (event.key === Qt.Key_PageUp ? -pageStep : pageStep)))
        if ((event.modifiers & Qt.ShiftModifier) || visualMode)
            extendTo(to)
        else
            select(to, false)
        return true
    }

    // Shift+arrow, `step` items on: extends the selection from the anchor.
    function extendBy(event, step) {
        extendTo(view.currentIndex + step)
        event.accepted = true
        return true
    }

    // Ctrl alone (Shift, Alt and Meta not held): the keys that pick items
    // one by one from the keyboard, as other file managers have them.
    function ctrlOnly(event) {
        return (event.modifiers & (commandModifiers | Qt.ShiftModifier)) === Qt.ControlModifier
    }

    // Ctrl+arrow, `step` items on: moves the cursor without touching the
    // selection. With no cursor (let go of by a click on empty space) the
    // key is left alone, as it was before.
    function moveBy(event, step) {
        if (view.currentIndex < 0 || view.count === 0)
            return false
        event.accepted = true
        const index = view.currentIndex + step
        if (index < 0 || index >= view.count)
            return true
        moveTo(index)
        view.positionViewAtIndex(index, ListView.Contain)
        return true
    }

    // Ctrl+Space adds the cursor's item to the selection, or takes it out,
    // and makes it the anchor a Shift range starts from. Returns whether
    // the key was it.
    function toggleAtCursor(event) {
        if (event.key !== Qt.Key_Space || !ctrlOnly(event))
            return false
        event.accepted = true
        if (view.currentIndex < 0)
            return true
        backend.folder.toggleSelected(view.currentIndex)
        setAnchor(view.currentIndex)
        return true
    }

    // Plain ↑ / ↓ moves the cursor in a list; Shift+↑ / ↓ extends the
    // selection; Ctrl+↑ / ↓ moves the cursor alone. Alt/Meta combos
    // (e.g. Alt+Up) are left alone.
    function stepList(event) {
        if (event.key !== Qt.Key_Up && event.key !== Qt.Key_Down)
            return false
        const step = event.key === Qt.Key_Up ? -1 : 1
        if (ctrlOnly(event))
            return moveBy(event, step)
        if (event.modifiers & commandModifiers)
            return false
        if (event.modifiers & Qt.ShiftModifier)
            return extendBy(event, step)
        if (step < 0)
            view.decrementCurrentIndex()
        else
            view.incrementCurrentIndex()
        event.accepted = true
        return true
    }

    // Plain arrows move the cursor across a grid; Shift+arrows extend the
    // selection; Ctrl+arrows move the cursor alone. Alt/Meta combos
    // (e.g. Alt+Left/Right/Up) are left alone.
    function stepGrid(event) {
        if (event.key !== Qt.Key_Left && event.key !== Qt.Key_Right
                && event.key !== Qt.Key_Up && event.key !== Qt.Key_Down)
            return false
        // Mirrored, the next item is to the left, as the plain arrows know.
        const ahead = view.effectiveLayoutDirection === Qt.RightToLeft ? -1 : 1
        const step = event.key === Qt.Key_Left ? -ahead
                   : event.key === Qt.Key_Right ? ahead
                   : event.key === Qt.Key_Up ? -view.columns : view.columns
        if (ctrlOnly(event))
            return moveBy(event, step)
        if (event.modifiers & commandModifiers)
            return false
        // With no cursor (after a click on empty space), Down starts at the
        // first item, not a row's width on from before it.
        if (event.key === Qt.Key_Down && view.currentIndex < 0 && view.count > 0) {
            view.currentIndex = 0
            event.accepted = true
            return true
        }
        if (event.modifiers & Qt.ShiftModifier)
            return extendBy(event, step)
        if (event.key === Qt.Key_Left)
            view.moveCurrentIndexLeft()
        else if (event.key === Qt.Key_Right)
            view.moveCurrentIndexRight()
        else if (event.key === Qt.Key_Up)
            view.moveCurrentIndexUp()
        else
            view.moveCurrentIndexDown()
        event.accepted = true
        return true
    }

    // Moves by `delta` items (Vim's h, j, k and l), extending the range when
    // Shift is held or visual mode is active.
    function step(delta, extend) {
        if (view.count === 0 || delta === 0)
            return
        if (view.currentIndex < 0) {
            jumpTo(0)
            return
        }
        const to = Math.max(0, Math.min(view.count - 1, view.currentIndex + delta))
        if (extend || visualMode)
            extendTo(to)
        else
            jumpTo(to)
    }

    // Puts the cursor on `index`, keeping the selection to one item, or
    // extending the range in visual mode.
    function jumpTo(index) {
        if (view.count === 0)
            return
        const to = Math.max(0, Math.min(view.count - 1, index))
        if (visualMode) {
            extendTo(to)
            return
        }
        select(to, false)
    }
    function jumpFirst() { jumpTo(0) }
    function jumpLast() { jumpTo(view.count - 1) }
    // Ctrl+D and Ctrl+U: half a screenful down or up.
    function halfPage(direction) {
        if (view.count === 0)
            return
        const delta = Math.max(1, Math.floor(pageStep / 2)) * (direction < 0 ? -1 : 1)
        jumpTo(Math.max(0, view.currentIndex) + delta)
    }
    // v: visual mode on or off.
    function toggleVisual() {
        if (view.count === 0)
            return
        if (visualMode) {
            visualMode = false
            return
        }
        if (view.currentIndex < 0)
            select(0, false)
        setAnchor(view.currentIndex)
        backend.folder.selectOnly(view.currentIndex)
        visualMode = true
    }
    // Escape ends visual mode; `narrow` keeps only the cursor selected,
    // as leaving visual mode with Escape does in Vim.
    function exitVisual(narrow) {
        if (!visualMode)
            return
        visualMode = false
        if (narrow && view.currentIndex >= 0) {
            backend.folder.selectOnly(view.currentIndex)
            setAnchor(view.currentIndex)
        }
    }

    // Extends from the anchor to where the cursor goes.
    function extendTo(index) {
        if (index < 0 || index >= view.count)
            return
        // With no cursor (let go of by a click on empty space), the range
        // starts at the first item, where a step from no cursor starts.
        if (anchor < 0)
            setAnchor(Math.max(0, view.currentIndex))
        moveTo(index)
        backend.folder.selectRange(anchor, index, false)
        view.positionViewAtIndex(index, ListView.Contain)
    }

    // No cursor, as a click on empty space leaves it. What's selected (by
    // Ctrl+A or the rubber band since) stays selected.
    function letGo() {
        visualMode = false
        moveTo(-1)
        setAnchor(-1)
    }

    // Puts the cursor on `row` (or, for -1, the first item). `keep` leaves a
    // selection of several alone, for a folder that was only re-read.
    function select(row, keep) {
        visualMode = false
        const index = row >= 0 ? row : (view.count > 0 ? 0 : -1)
        moveTo(index)
        if (!(keep && backend.folder.selectedCount > 0)) {
            backend.folder.selectOnly(index)
            setAnchor(index)
        }
        if (index >= 0)
            view.positionViewAtIndex(index, ListView.Contain)
    }

    // Right-click on an item outside the selection selects just it, so
    // the menu acts on what was clicked. Returns the item, or null for
    // empty space.
    // The handler is on the view's content (a Flickable puts it there), so
    // its point is in content coordinates already: adding the scroll again
    // picked an item as far further on as the view was scrolled (#129).
    function menuAt(point) {
        const index = view.indexAt(point.position.x, point.position.y)
        if (index >= 0 && !backend.folder.isSelected(index))
            click(index, 0)
        return index >= 0 ? backend.folder.get(index) : null
    }
}
