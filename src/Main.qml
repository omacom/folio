import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtCore

// The window: tabs over the path bars and a sidebar shared by the tabs.
// Each tab keeps its own panes, including the right pane when split.
ApplicationWindow {
    id: win
    required property var initialPane
    // A file chooser's window is a dialog, the size of GTK's.
    width: chooser ? 875 : 1280
    height: chooser ? 600 : 800
    minimumWidth: 720
    minimumHeight: 460
    // The backend's title (Home, Trash) is translated in C++, which
    // retranslating QML doesn't redo, so the language is read here too.
    title: {
        translator.language
        if (chooser && chooser.title.length > 0)
            return chooser.title
        return activeBackend && activeBackend.title.length > 0 ? activeBackend.title : qsTr("Files")
    }
    color: theme.background

    // Rows and tiles start their drags through this.
    readonly property alias drags: drags
    FileDrag {
        id: drags
        ops: win.activePane ? win.activePane.paneFileOps : null
        folder: win.activePane ? win.activePane.paneBackend.folder : null
    }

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
        } else if (activePane) {
            activePane.focusView()
        }
    }
    // Columns on a first launch; after that, whichever view was used last.
    property string viewMode: "columns"
    property real zoom: 1

    property var tabs: []
    property var closedTabs: []
    property var currentTab: null
    readonly property var leftPane: currentTab ? currentTab.leftPane : null
    readonly property var rightPane: currentTab ? currentTab.rightPane : null
    property var activePane: null
    readonly property var activeBackend: activePane ? activePane.paneBackend : null
    readonly property bool split: rightPane !== null
    readonly property bool modalOpen: helpVisible || chooserAsking || (!!currentTab && currentTab.asking)
    readonly property bool tabControls: !chooser && settled && !!activePane && !modalOpen
    // Exposed separately from `typing` so FolderPane can read chooser state
    // without a circular binding back through `activePane.typing`.
    readonly property bool chooserTyping: !!chooserBar.item && chooserBar.item.typing
    readonly property bool chooserAsking: !!chooserBar.item && chooserBar.item.asking
    // Whether keys are going into a text field. The right pane can go before
    // the window does when it closes, leaving activePane null.
    readonly property bool typing: (!!activePane && activePane.typing) || chooserTyping

    // The process works in the folder the window used last shows, in the
    // pane used last, for Omarchy's terminal key to open there.
    onActiveChanged: if (active && activeBackend) activeBackend.keepWorkingDirectory()
    onActivePaneChanged: {
        if (!activePane || (activePane !== leftPane && activePane !== rightPane))
            return
        currentTab.lastPane = activePane
        if (active)
            activePane.paneBackend.keepWorkingDirectory()
    }

    // Remembers the view between launches (~/.config/folio/folio.conf).
    Settings {
        property alias viewMode: win.viewMode
        property alias zoom: win.zoom
    }

    Component.onCompleted: addTab(initialPane, null, "", true)

    function focusFiles() {
        if (activePane && !modalOpen && !chooserTyping)
            activePane.focusView()
    }

    function attachPane(pane, tab, host, source) {
        pane.viewMode = source ? source.viewMode : viewMode
        pane.zoom = source ? source.zoom : zoom
        pane.presented = Qt.binding(() => win.currentTab === tab && (tab.leftPane === pane || tab.rightPane === pane))
        pane.parent = host
        pane.anchors.fill = host
    }

    function loadPane(pane, source, path) {
        const backend = pane.paneBackend
        backend.folder.showHidden = source.paneBackend.folder.showHidden
        // A plugin item goes through its open action so it's remembered in the sidebar.
        if (path.startsWith("plugin:") && path.includes("/"))
            backend.open(path)
        else
            backend.navigate(path)
        if (backend.path)
            return true
        if (backend.message)
            source.paneBackend.showMessage(backend.message)
        windows.closePane(win, pane)
        return false
    }

    function createTab(pane, source) {
        const tab = tabComponent.createObject(tabHost, { leftPane: pane })
        if (!tab) {
            windows.closePane(win, pane)
            return null
        }
        pane.barLeft = Qt.binding(() => sidebar.width + 1)
        attachPane(pane, tab, tab.leftHost, source)
        return tab
    }

    function insertTab(tab, at) {
        tabs = [...tabs.slice(0, at), tab, ...tabs.slice(at)]
    }

    function addTab(pane, source, path, foreground) {
        const tab = createTab(pane, source)
        if (!tab)
            return
        if (source && !loadPane(pane, source, path)) {
            tab.destroy()
            return
        }
        insertTab(tab, tabs.indexOf(currentTab) + 1)
        if (foreground)
            selectTab(tab)
    }

    function openTab(path, source, foreground) {
        if (!tabControls || !source || !path)
            return
        const pane = windows.openPane(win)
        if (pane)
            addTab(pane, source, path, foreground)
    }

    function newTab(source) {
        if (source)
            openTab(source.paneBackend.path || places.home, source, true)
    }

    function selectTab(tab, pane) {
        if (!tabs.includes(tab) || (tab === currentTab && (!pane || pane === activePane)))
            return
        const target = pane || tab.lastPane
        currentTab = tab
        activePane = target
        focusFiles()
    }

    function revealPane(pane) {
        if (modalOpen)
            return
        const tab = tabs.find(tab => tab.leftPane === pane || tab.rightPane === pane)
        if (tab)
            selectTab(tab, pane)
    }

    function stepTab(step) {
        const at = tabs.indexOf(currentTab)
        selectTab(tabs[(at + step + tabs.length) % tabs.length])
    }

    function moveTab(tab, destination) {
        const from = tabs.indexOf(tab)
        const to = tabs.indexOf(destination)
        if (!tabControls || from < 0 || to < 0 || from === to)
            return
        const order = tabs.slice()
        order.splice(from, 1)
        order.splice(to, 0, tab)
        tabs = order
    }

    function releaseTab(tab) {
        if (tab.rightPane)
            windows.closePane(win, tab.rightPane)
        windows.closePane(win, tab.leftPane)
        tab.destroy()
    }

    function paneState(pane) {
        const backend = pane.paneBackend
        return {
            viewMode: pane.viewMode,
            zoom: pane.zoom,
            showHidden: backend.folder.showHidden,
            history: backend.navigationHistory(),
            historyIndex: backend.navigationIndex()
        }
    }

    function rememberClosedTab(tab, index) {
        const closed = {
            index: index,
            left: paneState(tab.leftPane),
            right: tab.rightPane ? paneState(tab.rightPane) : null,
            rightActive: tab.lastPane === tab.rightPane
        }
        closedTabs = [...closedTabs, closed].slice(-20)
    }

    function restorePane(pane, state) {
        const backend = pane.paneBackend
        backend.folder.showHidden = state.showHidden
        if (backend.restoreNavigation(state.history, state.historyIndex))
            return true
        if (backend.message)
            activeBackend.showMessage(backend.message)
        return false
    }

    function reopenTab() {
        if (!tabControls || !closedTabs.length)
            return
        const closed = closedTabs[closedTabs.length - 1]
        const pane = windows.openPane(win)
        if (!pane)
            return
        const tab = createTab(pane, closed.left)
        if (!tab)
            return
        if (closed.right) {
            tab.rightPane = createRightPane(tab, closed.right)
            if (!tab.rightPane) {
                releaseTab(tab)
                return
            }
        }
        closedTabs = closedTabs.slice(0, -1)
        if (!restorePane(tab.leftPane, closed.left) || (tab.rightPane && !restorePane(tab.rightPane, closed.right))) {
            releaseTab(tab)
            return
        }
        insertTab(tab, Math.min(closed.index, tabs.length))
        selectTab(tab, closed.rightActive ? tab.rightPane : tab.leftPane)
    }

    function closeTab(tab) {
        if (!tabControls || !tabs.includes(tab) || tab.asking)
            return
        if (tabs.length === 1) {
            close()
            return
        }
        const at = tabs.indexOf(tab)
        rememberClosedTab(tab, at)
        if (tab === currentTab)
            selectTab(tabs[at + 1] || tabs[at - 1])
        tabs = tabs.filter(other => other !== tab)
        releaseTab(tab)
    }

    function closeOtherTabs(tab) {
        if (!tabControls || !tabs.includes(tab) || tabs.some(other => other !== tab && other.asking))
            return
        selectTab(tab)
        const order = tabs
        tabs = [tab]
        // Close right to left so reopening puts the lower indices back first.
        for (let at = order.length - 1; at >= 0; --at) {
            const other = order[at]
            if (other !== tab) {
                rememberClosedTab(other, at)
                releaseTab(other)
            }
        }
    }

    function createRightPane(tab, source) {
        const pane = windows.openPane(win)
        if (!pane)
            return null
        pane.closable = true
        attachPane(pane, tab, tab.rightHost, source)
        pane.closeRequested.connect(closeSplit)
        return pane
    }

    // Ctrl+Alt+N: a second pane on the right, starting where the active
    // one is. Pressed again, it moves the keyboard there.
    function openSplit() {
        const tab = currentTab
        if (!rightPane) {
            const source = activePane
            const pane = createRightPane(tab, source)
            if (!pane || !loadPane(pane, source, source.paneBackend.path))
                return
            tab.rightPane = pane
        }
        rightPane.focusView()
    }
    function closeSplit() {
        if (!rightPane || modalOpen)
            return
        const pane = rightPane
        activePane = leftPane
        currentTab.rightPane = null
        windows.closePane(win, pane)
        leftPane.focusView()
    }

    Shortcut { sequence: "?"; enabled: !win.typing || win.helpVisible; onActivated: win.helpVisible = !win.helpVisible }
    Shortcut { sequence: "Escape"; enabled: win.helpVisible; onActivated: win.helpVisible = false }
    Shortcut { sequence: "Ctrl+Alt+N"; enabled: !!win.activePane && !win.typing; onActivated: win.openSplit() }
    Shortcut { sequence: "Ctrl+T"; enabled: win.tabControls; onActivated: win.newTab(win.activePane) }
    Shortcut { sequence: "Ctrl+Shift+T"; enabled: win.tabControls && win.closedTabs.length > 0; onActivated: win.reopenTab() }
    Shortcut { sequence: "Ctrl+Tab"; enabled: win.tabControls && win.tabs.length > 1; onActivated: win.stepTab(1) }
    Shortcut {
        sequences: ["Ctrl+Shift+Tab", "Ctrl+Shift+Backtab"]
        enabled: win.tabControls && win.tabs.length > 1
        onActivated: win.stepTab(-1)
    }
    Instantiator {
        model: 9
        delegate: Shortcut {
            required property int index
            sequence: "Alt+" + (index + 1)
            enabled: win.tabControls && win.tabs.length > 1 && index < win.tabs.length
            onActivated: win.selectTab(win.tabs[index])
        }
    }
    Shortcut {
        sequence: "Ctrl+W"
        enabled: (win.tabControls || (!!chooser && win.split)) && !win.modalOpen
        onActivated: {
            if (win.tabs.length === 1 && win.split)
                win.closeSplit()
            else
                win.closeTab(win.currentTab)
        }
    }
    Shortcut {
        sequence: "Ctrl+Alt+W"
        enabled: win.tabControls && win.split
        onActivated: win.closeSplit()
    }
    // Tab moves the keyboard: sidebar, left pane and its details column
    // (while there's an app to pick there), right pane and its details, and
    // around. Shift+Tab goes back.
    Shortcut { sequence: "Tab"; enabled: !!win.activePane && !win.typing; onActivated: win.moveKeyboard(1) }
    Shortcut { sequence: "Shift+Backtab"; enabled: !!win.activePane && !win.typing; onActivated: win.moveKeyboard(-1) }
    function moveKeyboard(step) {
        // A file chooser's bar is the last stop: its name, or its answer.
        const bar = chooserBar.item
        // Each pane, then its details, the same way round whichever has the
        // keyboard.
        const stops = [sidebar]
        const details = []
        for (const pane of split ? [leftPane, rightPane] : [leftPane]) {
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
        enabled: win.settled
        onEnabledChanged: if (enabled) win.focusFiles()
        opacity: win.settled ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 100 } }
        // A file chooser cancels on Escape that nothing inside wanted.
        Keys.enabled: !!chooser
        Keys.onEscapePressed: chooser.cancel()

        Loader {
            id: tabStrip
            width: parent.width
            height: item ? item.implicitHeight : 0
            active: !chooser && win.tabs.length > 1
            sourceComponent: FolderTabs {
                enabled: win.tabControls
                tabs: win.tabs
                selectedTab: win.currentTab
                onSelected: (tab) => win.selectTab(tab)
                onMoveRequested: (tab, destination) => win.moveTab(tab, destination)
                onNewRequested: (source) => win.newTab(source)
                onCloseRequested: (tab) => win.closeTab(tab)
                onCloseOthersRequested: (tab) => win.closeOtherTabs(tab)
            }
        }

        // The bar across the top; the panes' path bars draw over it.
        readonly property int barHeight: Math.round(60 * theme.textScale)
        Rectangle {
            y: tabStrip.height
            width: parent.width
            height: parent.barHeight
            color: theme.background
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }
        }

        RowLayout {
            anchors.fill: parent
            anchors.topMargin: tabStrip.height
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
                id: tabHost
                Layout.fillWidth: true
                Layout.fillHeight: true
            }
        }

        Component {
            id: tabComponent
            RowLayout {
                id: tab
                anchors.fill: parent
                spacing: 0
                visible: win.currentTab === tab
                enabled: visible

                property var leftPane
                property var rightPane: null
                property var lastPane: leftPane
                readonly property bool asking: (!!leftPane && leftPane.asking) || (!!rightPane && rightPane.asking)
                property alias leftHost: leftHost
                property alias rightHost: rightHost

                Item { id: leftHost; Layout.fillWidth: true; Layout.fillHeight: true }
                // The divider runs through the path bar when split.
                Rectangle {
                    visible: !!tab.rightPane
                    Layout.fillHeight: true
                    implicitWidth: 1
                    color: Qt.alpha(theme.foreground, 0.12)
                }
                Item { id: rightHost; visible: !!tab.rightPane; Layout.fillWidth: true; Layout.fillHeight: true }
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
        Binding { target: help.item; property: "tabsAvailable"; value: !chooser }
        Connections {
            target: help.item
            function onDismissed() { win.helpVisible = false }
        }
    }
}
