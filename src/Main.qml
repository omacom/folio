import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtCore

// The window: one bar across the top, under it the sidebar, one folder pane
// or two side by side (Ctrl+Alt+N splits, Ctrl+W closes the right one).
// Each pane's path sits in the bar above its files; the sidebar follows
// the pane used last.
ApplicationWindow {
    id: win
    // A file chooser's window is a dialog, the size of GTK's.
    width: chooser ? 875 : 1280
    height: chooser ? 600 : 800
    minimumWidth: 720
    minimumHeight: 460
    visible: true
    // The backend's title (Home, Trash) is translated in C++, which
    // retranslating QML doesn't redo, so the language is read here too.
    title: {
        translator.language
        if (chooser && chooser.title.length > 0)
            return chooser.title
        return activePane && activePane.paneBackend.title.length > 0 ? activePane.paneBackend.title : qsTr("Files")
    }
    color: theme.background

    // Rows and tiles start their drags through this.
    readonly property alias drags: drags
    FileDrag { id: drags }

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.foreground: theme.foreground
    Material.background: theme.background
    Material.roundedScale: theme.radius

    // Right-to-left languages mirror the window, its menus and tooltips
    // included: they live in the window's overlay, outside its other items.
    // The Translator sets the application's layout direction.
    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    // Hyprland sizes a new window only once it's on screen: the first frames
    // are drawn at the size asked for above (or the compositor's first
    // guess), then the real size arrives and everything moves. The contents
    // stay hidden until that size is in, or until it's clear none is coming,
    // so they first appear where they'll stay. Until then they take no
    // clicks or keys either, so nothing acts on files no one can see yet.
    property bool settled: false
    onSettledChanged: activePane.focusView()
    property bool drawn: false
    onFrameSwapped: if (!drawn) { drawn = true; settleTimer.start() }
    onWidthChanged: if (drawn) settled = true
    onHeightChanged: if (drawn) settled = true
    Timer { id: settleTimer; interval: 150; onTriggered: win.settled = true }

    property bool helpVisible: false
    // The shortcuts take the keyboard while they're shown, and give it back
    // to the files.
    onHelpVisibleChanged: {
        if (helpVisible) {
            if (help.item)
                help.item.forceActiveFocus()
        } else {
            activePane.focusView()
        }
    }
    // Columns on a first launch; after that, whichever view was used last.
    property string viewMode: "columns"
    property real zoom: 1

    // The pane keys, the sidebar and the details go to.
    property var activePane: leftPane
    // Each side's tabs: folder panes with their own folder, history and
    // selection, one shown at a time. The left side always has one; the
    // right side has none until the window is split.
    property var leftTabs: [leftPane]
    property var rightTabs: []
    property int leftIndex: 0
    property int rightIndex: 0
    readonly property var leftCurrent: leftTabs[Math.min(leftIndex, leftTabs.length - 1)] || leftPane
    // The right side's pane while the window is split.
    readonly property var rightPane: rightTabs.length > 0 ? rightTabs[Math.min(rightIndex, rightTabs.length - 1)] : null
    readonly property bool split: rightPane !== null
    // The window's own pane can't be let go as the tabs made later can: once
    // its tab is closed it waits out of sight for the next tab on the left.
    property bool leftPaneSpare: false
    // A side's tabs show once it has more than one, so a window that uses
    // none looks as it always did.
    readonly property int tabStripHeight: Math.round(38 * theme.textScale)
    readonly property int leftStripHeight: !chooser && leftTabs.length > 1 ? tabStripHeight : 0
    readonly property int rightStripHeight: !chooser && rightTabs.length > 1 ? tabStripHeight : 0
    // Exposed separately from `typing` so FolderPane can read chooser state
    // without a circular binding back through `activePane.typing`.
    readonly property bool chooserTyping: !!chooserBar.item && chooserBar.item.typing
    readonly property bool chooserAsking: !!chooserBar.item && chooserBar.item.asking
    // Whether keys are going into a text field. The right pane can go before
    // the window does when it closes, leaving activePane null.
    readonly property bool typing: (!!activePane && activePane.typing) || chooserTyping

    // The process works in the folder the window used last shows, in the
    // pane used last, for Omarchy's terminal key to open there.
    onActiveChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()
    onActivePaneChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()

    // Remembers the view between launches (~/.config/folio/folio.conf).
    Settings {
        property alias viewMode: win.viewMode
        property alias zoom: win.zoom
    }

    function sideOf(pane) { return rightTabs.indexOf(pane) >= 0 ? "right" : "left" }
    readonly property string activeSide: sideOf(activePane)

    function adopt(pane, side) {
        const host = side === "right" ? splitHost : leftHost
        pane.parent = host
        pane.anchors.fill = host
        // A lone pane on the right closes from its path bar; tabs close from the strip.
        pane.closable = Qt.binding(() => side === "right" && win.rightTabs.length === 1)
        pane.topInset = Qt.binding(() => side === "right" ? win.rightStripHeight : win.leftStripHeight)
        if (side === "left")
            pane.barLeft = Qt.binding(() => sidebar.width + 1)
        else
            pane.barLeft = 0
        pane.visible = Qt.binding(() => side === "right" ? win.rightPane === pane : win.leftCurrent === pane)
    }
    // Ctrl+T: another tab on a side, starting at `folder`.
    function newTab(side, folder, from) {
        let pane
        if (side === "left" && leftPaneSpare) {
            pane = leftPane
            leftPaneSpare = false
            adopt(pane, "left")
            pane.paneBackend.startOver(folder)
        } else {
            pane = windows.openTab(win, folder)
            if (!pane)
                return null
            adopt(pane, side)
            // Each tab has its own view; the window remembers its own pane's.
            pane.keepsView = false
            pane.closeRequested.connect(() => win.closePane(pane))
        }
        if (from) {
            pane.viewMode = from.viewMode
            pane.zoom = from.zoom
        }
        if (side === "right") {
            rightTabs = rightTabs.concat([pane])
            rightIndex = rightTabs.length - 1
        } else {
            leftTabs = leftTabs.concat([pane])
            leftIndex = leftTabs.length - 1
        }
        activePane = pane
        pane.focusView()
        return pane
    }
    function selectTab(side, index) {
        const tabs = side === "right" ? rightTabs : leftTabs
        if (index < 0 || index >= tabs.length)
            return
        if (side === "right")
            rightIndex = index
        else
            leftIndex = index
        activePane = tabs[index]
        tabs[index].focusView()
    }
    // Ctrl+W. The last tab on the left stays; the last on the right closes the split.
    function closeTabAt(side, index) {
        const tabs = side === "right" ? rightTabs : leftTabs
        const pane = tabs[index]
        if (!pane || (side === "left" && tabs.length === 1))
            return
        const wasActive = activePane === pane
        const rest = tabs.filter(p => p !== pane)
        const current = side === "right" ? rightIndex : leftIndex
        const next = Math.max(0, Math.min(current > index || current >= rest.length ? current - 1 : current, rest.length - 1))
        if (side === "right") {
            rightTabs = rest
            rightIndex = next
        } else {
            leftTabs = rest
            leftIndex = next
        }
        if (wasActive)
            activePane = (side === "right" ? rightPane : null) || leftCurrent
        if (pane === leftPane)
            leftPaneSpare = true
        else
            windows.closeTab(win, pane)
        activePane.focusView()
    }
    // Ctrl+Shift+PgUp / PgDn: the tab shown moves along its side.
    function nudgeTab(step) {
        const side = activeSide
        const current = side === "right" ? rightIndex : leftIndex
        moveTab(side, current, current + step)
    }
    function closePane(pane) {
        const side = sideOf(pane)
        closeTabAt(side, (side === "right" ? rightTabs : leftTabs).indexOf(pane))
    }
    function stepTab(step) {
        const side = activeSide
        const tabs = side === "right" ? rightTabs : leftTabs
        const current = side === "right" ? rightIndex : leftIndex
        selectTab(side, (current + step + tabs.length) % tabs.length)
    }
    // Ctrl+Alt+N: a second pane on the right, starting where the active
    // one is. Pressed again, it moves the keyboard there.
    function openSplit() {
        if (!split)
            newTab("right", activePane.paneBackend.path, activePane)
        else
            rightPane.focusView()
    }
    function closeSplit() {
        while (rightTabs.length > 0)
            closeTabAt("right", rightTabs.length - 1)
    }
    // Tabs drag: along their own side to change their order, and onto the
    // other side to move there. One dragged to the right half of a window
    // that isn't split splits it.
    property string tabDropSide: ""
    function moveTab(side, from, to) {
        const tabs = (side === "right" ? rightTabs : leftTabs).slice()
        if (from === to || from < 0 || to < 0 || from >= tabs.length || to >= tabs.length)
            return
        const shown = tabs[side === "right" ? rightIndex : leftIndex]
        const pane = tabs.splice(from, 1)[0]
        tabs.splice(to, 0, pane)
        if (side === "right") {
            rightTabs = tabs
            rightIndex = tabs.indexOf(shown)
        } else {
            leftTabs = tabs
            leftIndex = tabs.indexOf(shown)
        }
    }
    function moveTabAcross(fromSide, index, toIndex) {
        const from = fromSide === "right" ? rightTabs : leftTabs
        const pane = from[index]
        // The left side keeps a tab.
        if (!pane || (fromSide === "left" && from.length < 2))
            return
        const toSide = fromSide === "right" ? "left" : "right"
        const rest = from.filter(p => p !== pane)
        const dest = (toSide === "right" ? rightTabs : leftTabs).slice()
        const at = toIndex < 0 || toIndex > dest.length ? dest.length : toIndex
        dest.splice(at, 0, pane)
        const was = fromSide === "right" ? rightIndex : leftIndex
        const next = Math.max(0, was > index ? was - 1 : Math.min(was, rest.length - 1))
        adopt(pane, toSide)
        if (fromSide === "right") {
            rightTabs = rest
            rightIndex = next
            leftTabs = dest
            leftIndex = at
        } else {
            leftTabs = rest
            leftIndex = next
            rightTabs = dest
            rightIndex = at
        }
        activePane = pane
        pane.focusView()
    }
    // Which side a tab dragged from `fromSide` would move to if let go at
    // this point of the window, or none.
    function tabDropTarget(fromSide, x, y) {
        const tabs = fromSide === "right" ? rightTabs : leftTabs
        if (fromSide === "left" && tabs.length < 2)
            return ""
        if (split) {
            const other = fromSide === "right" ? leftHost : splitHost
            const p = other.mapFromItem(null, x, y)
            const top = content.barHeight
            return p.x >= 0 && p.x < other.width && p.y >= top && p.y < other.height
                   ? (fromSide === "right" ? "left" : "right") : ""
        }
        const p = leftHost.mapFromItem(null, x, y)
        return p.x >= leftHost.width / 2 && p.x < leftHost.width
               && p.y >= content.barHeight + leftStripHeight && p.y < leftHost.height ? "right" : ""
    }
    function stripFor(side) { return side === "right" ? rightStrip : leftStrip }

    Shortcut { sequence: "?"; enabled: !win.typing || win.helpVisible; onActivated: win.helpVisible = !win.helpVisible }
    Shortcut { sequence: "Escape"; enabled: win.helpVisible; onActivated: win.helpVisible = false }
    Shortcut { sequence: "Ctrl+Alt+N"; enabled: !win.typing; onActivated: win.openSplit() }
    readonly property bool tabKeys: !chooser && !!activePane && !activePane.modalOpen
    // In a file chooser there are no tabs, and Ctrl+W closes its split as it did.
    Shortcut {
        sequence: "Ctrl+W"
        enabled: !!win.activePane && !win.activePane.modalOpen && !(win.rightPane && win.rightPane.modalOpen)
                 && (chooser ? win.split : win.activeSide === "right" || win.leftTabs.length > 1)
        onActivated: chooser ? win.closeSplit()
                             : win.closeTabAt(win.activeSide, win.activeSide === "right" ? win.rightIndex : win.leftIndex)
    }
    Shortcut { sequence: "Ctrl+T"; enabled: win.tabKeys && !win.typing; onActivated: win.newTab(win.activeSide, win.activePane.paneBackend.path, win.activePane) }
    Shortcut { sequences: ["Ctrl+Tab", "Ctrl+PgDown"]; enabled: win.tabKeys; onActivated: win.stepTab(1) }
    Shortcut { sequences: ["Ctrl+Shift+Tab", "Ctrl+Shift+Backtab", "Ctrl+PgUp"]; enabled: win.tabKeys; onActivated: win.stepTab(-1) }
    Shortcut { sequence: "Ctrl+Shift+PgDown"; enabled: win.tabKeys; onActivated: win.nudgeTab(1) }
    Shortcut { sequence: "Ctrl+Shift+PgUp"; enabled: win.tabKeys; onActivated: win.nudgeTab(-1) }
    Repeater {
        model: 9
        Item {
            required property int index
            Shortcut { sequence: "Alt+" + (index + 1); enabled: win.tabKeys && !win.typing; onActivated: win.selectTab(win.activeSide, index) }
        }
    }
    // Tab moves the keyboard: sidebar, left pane and its details column
    // (while there's an app to pick there), right pane and its details, and
    // around. Shift+Tab goes back.
    Shortcut { sequence: "Tab"; enabled: !win.typing; onActivated: win.moveKeyboard(1) }
    Shortcut { sequence: "Shift+Backtab"; enabled: !win.typing; onActivated: win.moveKeyboard(-1) }
    function moveKeyboard(step) {
        // A file chooser's bar is the last stop: its name, or its answer.
        const bar = chooserBar.item
        // Each pane, then its details, the same way round whichever has the
        // keyboard.
        const stops = [sidebar]
        const details = []
        for (const pane of split ? [leftCurrent, rightPane] : [leftCurrent]) {
            stops.push(pane)
            if (pane.details && pane.details.takesKeyboard) {
                stops.push(pane.details)
                details.push(pane.details)
            }
        }
        if (bar)
            stops.push(bar)
        const here = sidebar.activeFocus ? sidebar : details.find(d => d.hasKeyboard)
                     ?? (bar && bar.hasKeyboard ? bar : activePane)
        const next = stops[(stops.indexOf(here) + step + stops.length) % stops.length]
        if (next === sidebar)
            sidebar.focusSidebar()
        else if (details.includes(next))
            next.focusKeyboard()
        else if (next === bar)
            bar.focusKeyboard()
        else
            next.focusView()
    }

    Item {
        anchors.fill: parent
        id: content
        enabled: win.settled
        opacity: win.settled ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 100 } }
        // A file chooser cancels on Escape that nothing inside wanted.
        Keys.enabled: !!chooser
        Keys.onEscapePressed: chooser.cancel()

        // The bar across the top; the panes' path bars draw over it.
        readonly property int barHeight: Math.round(60 * theme.textScale)
        Rectangle {
            width: parent.width
            height: parent.barHeight
            color: theme.background
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }
        }

        RowLayout {
            anchors.fill: parent
            anchors.bottomMargin: chooserBar.item ? chooserBar.item.barHeight : 0
            spacing: 0

            Sidebar {
                id: sidebar
                pane: win.activePane
                Layout.topMargin: parent.parent.barHeight
                Layout.preferredWidth: Math.round(190 * theme.textScale)
                Layout.fillHeight: true
            }
            Rectangle { Layout.topMargin: parent.parent.barHeight; Layout.fillHeight: true; implicitWidth: 1; color: Qt.alpha(theme.foreground, 0.12) }

            Item {
                id: leftHost
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredWidth: 1

                FolderPane {
                    id: leftPane
                    anchors.fill: parent
                    barLeft: sidebar.width + 1
                    topInset: win.leftStripHeight
                    keepsView: true
                    onCloseRequested: win.closePane(leftPane)
                    visible: win.leftCurrent === leftPane
                    focus: true
                }
                TabStrip {
                    id: leftStrip
                    side: "left"
                    y: content.barHeight
                    width: parent.width
                    z: 5
                }
                // Where a dragged tab would land: this side, or the right
                // half, which becomes a second pane.
                Rectangle {
                    visible: win.tabDropSide === "left" || (win.tabDropSide === "right" && !win.split)
                    x: win.tabDropSide === "left" ? 0 : parent.width / 2
                    y: content.barHeight
                    width: win.tabDropSide === "left" ? parent.width : parent.width / 2
                    height: parent.height - y
                    z: 20
                    color: Qt.alpha(theme.accent, 0.10)
                    border.width: 2
                    border.color: theme.accent
                    radius: Math.min(6, theme.radius)
                }
            }

            // openSplit() puts the right pane of a split here. Between the
            // panes the divider runs up through the top bar, so each path
            // reads as belonging to the files below it.
            Rectangle { visible: win.split; Layout.fillHeight: true; implicitWidth: 1; color: Qt.alpha(theme.foreground, 0.12) }
            Item {
                id: splitHost
                visible: win.split
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredWidth: 1

                TabStrip {
                    id: rightStrip
                    side: "right"
                    y: content.barHeight
                    width: parent.width
                    z: 5
                }
                Rectangle {
                    visible: win.tabDropSide === "right" && win.split
                    y: content.barHeight
                    width: parent.width
                    height: parent.height - y
                    z: 20
                    color: Qt.alpha(theme.accent, 0.10)
                    border.width: 2
                    border.color: theme.accent
                    radius: Math.min(6, theme.radius)
                }
            }
        }

        Loader {
            id: chooserBar
            anchors.fill: parent
            active: !!chooser
            sourceComponent: ChooserBar { pane: win.activePane }
        }

        Loader {
            id: help
            anchors.fill: parent
            active: win.helpVisible
            visible: active
            source: "HelpOverlay.qml"
            onLoaded: item.forceActiveFocus()
        }
        Connections {
            target: help.item
            function onDismissed() { win.helpVisible = false }
        }
    }
}
