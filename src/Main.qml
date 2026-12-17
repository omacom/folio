import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtCore
import Folio 1.0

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
    // Current view in this window, independent of the default for new ones.
    property string viewMode: "columns"
    property bool rememberView: false
    property bool initialViewPending: !chooser
    onViewModeChanged: if (rememberView) {
        initialViewPending = false
        viewSettings.viewMode = viewMode
    }
    property real zoom: 1

    // The pane keys, the sidebar and the details go to.
    property var activePane: leftPane
    // The right pane while the window is split.
    property var rightPane: null
    readonly property bool split: rightPane !== null
    // Exposed separately from `typing` so FolderPane can read chooser state
    // without a circular binding back through `activePane.typing`.
    readonly property bool chooserTyping: !!chooserBar.item && chooserBar.item.typing
    readonly property bool chooserAsking: !!chooserBar.item && chooserBar.item.asking
    readonly property bool clearRecentsAsking: !!privacyConfirmation.item && privacyConfirmation.item.visible
    readonly property bool settingsAsking: settings.active || clearRecentsAsking
    readonly property bool privacyMessageVisible: privacyStatus.visible
    property Item settingsReturnFocus
    // Whether keys are going into a text field. The right pane can go before
    // the window does when it closes, leaving activePane null.
    readonly property bool typing: (!!activePane && activePane.typing) || chooserTyping
    onSettingsAskingChanged: if (!settingsAsking) {
        const previous = settingsReturnFocus
        settingsReturnFocus = null
        // Let a newly unblocked file-operation prompt take focus first.
        Qt.callLater(() => {
            if (!activePane || activePane.modalOpen)
                return
            if (previous && previous.visible && previous.enabled && previous.Window.window === win)
                previous.forceActiveFocus(Qt.OtherFocusReason)
            else
                activePane.focusView()
        })
    }

    onClearRecentsAskingChanged: if (!clearRecentsAsking) {
        // On cancellation, return to the same action in Settings. On
        // confirmation the settings card is closed by the action below.
        Qt.callLater(() => {
            if (settings.item && !clearRecentsAsking)
                settings.item.restoreClearFocus()
        })
    }

    function confirmClearRecents() {
        if (!settings.active || clearRecentsAsking || !Privacy.canClearRecents)
            return
        privacyConfirmation.active = true
        privacyConfirmation.item.ask(qsTr("Clear recent-file history?"),
            qsTr("Clear Folio and shared recent-file history and hide Recents. Folio and apps that follow the desktop setting stop recording. Your files aren't deleted."),
            qsTr("Clear and Stop Recording"), () => {
                settings.active = false
                Privacy.clearRecentsAndStopRecording(win)
            }, true)
    }
    function openSettings() {
        if (!settled || !activePane || activePane.modalOpen)
            return
        // End path editing before moving focus; the editor otherwise hands
        // the keyboard back to the file view from under the settings card.
        if (activePane.editingPath)
            activePane.focusView()
        settingsReturnFocus = win.activeFocusItem
        // Show choices saved by another Files process or the file chooser.
        GeneralSettings.reload()
        settings.active = true
    }
    function dismissPrivacyMessage() { privacyStatus.message = "" }

    // The process works in the folder the window used last shows, in the
    // pane used last, for Omarchy's terminal key to open there.
    onActiveChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()
    onActivePaneChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()

    // Keep the existing last-used key for Files and Open/Save. Opening a
    // window with a fixed default isn't a manual change to that last view.
    Settings {
        id: viewSettings
        property string viewMode: "columns"
        property alias zoom: win.zoom
    }
    function applyInitialView() {
        const choice = chooser ? "last" : GeneralSettings.newWindowView
        rememberView = false
        viewMode = choice === "last" ? viewSettings.viewMode : choice
        rememberView = true
    }
    Component.onCompleted: applyInitialView()
    // Show the cached view immediately. Window sizing can finish before
    // the opening read, but later preference changes must not switch views.
    Connections {
        target: GeneralSettings
        enabled: win.initialViewPending
        function onReloadFinished(success) {
            win.initialViewPending = false
            if (success)
                win.applyInitialView()
        }
        function onNewWindowViewSaved() { win.initialViewPending = false }
    }

    // Ctrl+Alt+N: a second pane on the right, starting where the active
    // one is. Pressed again, it moves the keyboard there.
    function openSplit() {
        if (!rightPane) {
            rightPane = windows.openSplit(win, activePane.paneBackend.path)
            if (!rightPane)
                return
            rightPane.parent = splitHost
            rightPane.anchors.fill = splitHost
            rightPane.closable = true
            rightPane.viewMode = activePane.viewMode
            rightPane.zoom = activePane.zoom
            rightPane.closeRequested.connect(closeSplit)
        }
        rightPane.focusView()
    }
    function closeSplit() {
        if (!rightPane)
            return
        activePane = leftPane
        rightPane = null
        windows.closeSplit(win)
        leftPane.focusView()
    }

    Shortcut { sequence: "?"; enabled: !win.typing || win.helpVisible; onActivated: win.helpVisible = !win.helpVisible }
    Shortcut { sequence: "Escape"; enabled: win.helpVisible; onActivated: win.helpVisible = false }
    Shortcut { sequence: "Ctrl+Alt+N"; enabled: !win.typing; onActivated: win.openSplit() }
    Shortcut { sequence: "Ctrl+W"; enabled: win.split && !win.rightPane.modalOpen && !(win.activePane && win.activePane.modalOpen); onActivated: win.closeSplit() }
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
        opacity: win.settled ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 100 } }
        // Escape that nothing inside wanted dismisses the window's privacy
        // result first; otherwise it cancels a file chooser.
        Keys.enabled: !win.settingsAsking && (win.privacyMessageVisible || !!chooser)
        Keys.onEscapePressed: {
            if (win.privacyMessageVisible)
                win.dismissPrivacyMessage()
            else if (chooser)
                chooser.cancel()
        }

        // Privacy affects the whole window, including both sides of a split.
        // Keep the full result visible without needing a pointer or a tooltip.
        Rectangle {
            id: privacyStatus
            property string message: ""
            property bool error: false
            width: parent.width
            visible: message.length > 0
            height: visible ? Math.max(Math.round(40 * theme.textScale), Math.ceil(privacyRow.implicitHeight) + 8) : 0
            color: error ? Qt.alpha(theme.red, 0.14) : Qt.alpha(theme.accent, 0.10)

            function show(message, error) {
                privacyStatus.error = error
                privacyStatus.message = message
                if (error)
                    expiry.stop()
                else
                    expiry.restart()
            }
            Timer { id: expiry; interval: 5000; onTriggered: privacyStatus.message = "" }
            Connections {
                target: Privacy
                // Settings already shows these errors inline.
                function onFailed(message, owner) {
                    if (owner === win && !settings.active)
                        privacyStatus.show(message, true)
                }
                function onRecentsFinished(message, error, owner) {
                    if (owner === win)
                        privacyStatus.show(message, error)
                }
            }
            RowLayout {
                id: privacyRow
                anchors.fill: parent
                anchors.leftMargin: 24
                anchors.rightMargin: 12
                FolioText {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: privacyStatus.message
                    wrapMode: Text.Wrap
                    color: theme.brightForeground
                }
                IconButton {
                    glyph: "close"
                    text: qsTr("Dismiss")
                    onClicked: win.dismissPrivacyMessage()
                }
            }
        }

        // The bar across the top; the panes' path bars draw over it.
        readonly property int barHeight: Math.round(60 * theme.textScale)
        Rectangle {
            y: privacyStatus.height
            width: parent.width
            height: parent.barHeight
            color: theme.background
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }
        }

        RowLayout {
            anchors.fill: parent
            anchors.topMargin: privacyStatus.height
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

            FolderPane {
                id: leftPane
                onViewChosen: win.initialViewPending = false
                barLeft: sidebar.width + 1
                Layout.fillWidth: true
                Layout.fillHeight: true
                focus: true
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
            }
        }

        Loader {
            id: chooserBar
            anchors.fill: parent
            active: !!chooser
            sourceComponent: ChooserBar { pane: win.activePane }
        }
        Loader {
            id: settings
            anchors.fill: parent
            active: false
            visible: !win.clearRecentsAsking
            sourceComponent: SettingsDialog {
                hostWindow: win
                targetPane: win.activePane
                onClearRecentsRequested: win.confirmClearRecents()
                onCloseRequested: settings.active = false
            }
            onLoaded: item.takeFocus()
        }
        Loader {
            id: privacyConfirmation
            anchors.fill: parent
            active: false
            source: "ConfirmDialog.qml"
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
