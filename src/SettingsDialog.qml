import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Folio 1.0

FolioDialog {
    id: sheet
    required property Window hostWindow
    required property var targetPane
    readonly property var folder: targetPane ? targetPane.paneBackend.folder : null
    objectName: "settingsDialog"
    title: qsTr("Settings")
    cardWidth: 600
    spacing: 12
    scrollBarPolicy: ScrollBar.AlwaysOn

    signal closeRequested()
    signal clearRecentsRequested()
    property string section: "general"
    property string errorMessage: ""
    readonly property var viewChoices: [
        { value: "last", label: qsTr("Last used") },
        { value: "columns", label: qsTr("Columns") },
        { value: "list", label: qsTr("List") },
        { value: "grid", label: qsTr("Grid") }
    ]
    function takeFocus() { generalTab.forceActiveFocus(Qt.OtherFocusReason) }
    function saveStartFolder(path) {
        sheet.errorMessage = GeneralSettings.setStartFolder(path)
        if (!sheet.errorMessage) {
            startFolderField.edited = false
            startFolderField.text = GeneralSettings.startFolder
        }
    }
    function restoreClearFocus() {
        if (clearRecentsButton.enabled)
            clearRecentsButton.forceActiveFocus(Qt.OtherFocusReason)
        else
            privacyTab.forceActiveFocus(Qt.OtherFocusReason)
    }
    Keys.onEscapePressed: sheet.closeRequested()
    onScrimClicked: sheet.closeRequested()

    Connections {
        target: Privacy
        function onFailed(message, owner) {
            if (owner === sheet.hostWindow)
                sheet.errorMessage = message
        }
    }

    component Note: FolioText {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        wrapMode: Text.Wrap
        color: theme.secondaryForeground
    }

    component GeneralLabel: Note {
        color: theme.foreground
        font.weight: Font.DemiBold
    }

    component SectionButton: PlainButton {
        required property string page
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.preferredWidth: 1
        primary: sheet.section === page
        Accessible.role: Accessible.PageTab
        Accessible.selected: primary
        onClicked: {
            sheet.section = page
            forceActiveFocus(Qt.OtherFocusReason)
        }
    }

    component SettingToggle: CheckBox {
        id: control
        required property string explanation
        signal changeRequested(bool value)
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        hoverEnabled: true
        activeFocusOnTab: true
        Accessible.description: explanation

        // A rejected write or a different window's change must be reflected
        // by the setting, not a checkmark that the control toggled itself.
        nextCheckState: function() { return checked ? Qt.Checked : Qt.Unchecked }
        onClicked: {
            sheet.errorMessage = ""
            changeRequested(!checked)
        }

        leftPadding: mirrored ? 8 : indicator.width + 20
        rightPadding: mirrored ? indicator.width + 20 : 8
        topPadding: 7
        bottomPadding: 7
        implicitHeight: Math.max(implicitIndicatorHeight, implicitContentHeight) + topPadding + bottomPadding
        indicator: Rectangle {
            width: Math.round(17 * theme.textScale)
            height: width
            x: control.mirrored ? control.width - width - 8 : 8
            y: control.topPadding + 1
            radius: Math.min(4, theme.radius)
            color: "transparent"
            border.color: control.checked && control.enabled ? theme.accent : theme.secondaryForeground
            Glyph {
                anchors.centerIn: parent
                visible: control.checked
                name: "check"
                size: 13
                color: control.enabled ? theme.accent : theme.secondaryForeground
            }
        }
        contentItem: ColumnLayout {
            spacing: 3
            Note {
                text: control.text
                color: control.enabled ? theme.foreground : theme.secondaryForeground
                font.weight: Font.DemiBold
            }
            Note { text: control.explanation; size: 12 }
        }
        background: Rectangle {
            radius: Math.min(5, theme.radius)
            color: control.activeFocus || control.hovered ? Qt.alpha(theme.accent, 0.13) : "transparent"
            border.width: control.activeFocus ? 1 : 0
            border.color: Qt.alpha(theme.accent, 0.65)
        }
    }

    component PluginToggle: SettingToggle {
        required property string setting
        objectName: setting
        enabled: !!Privacy.pluginOptions.loadPlugins
        checked: !!Privacy.pluginOptions[setting]
        onChangeRequested: value => Privacy.setPluginOption(setting, value, sheet.hostWindow)
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: 10
        SectionButton { id: generalTab; objectName: "generalTab"; page: "general"; text: qsTr("General") }
        SectionButton { id: privacyTab; objectName: "privacyTab"; page: "privacy"; text: qsTr("Privacy") }
        SectionButton { objectName: "pluginsTab"; page: "plugins"; text: qsTr("Plugins") }
    }

    Note {
        visible: sheet.errorMessage.length > 0
        text: sheet.errorMessage
        color: theme.red
    }

    ColumnLayout {
        Layout.fillWidth: true
        visible: sheet.section === "general"
        spacing: 7
        GeneralLabel { text: qsTr("New Files windows") }
        Note { text: qsTr("Start in") }
        PlainField {
            id: startFolderField
            objectName: "startFolder"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Accessible.name: qsTr("Start in")
            placeholderText: qsTr("Home")
            property bool edited: false
            Component.onCompleted: text = GeneralSettings.startFolder
            onTextEdited: edited = true
            onAccepted: sheet.saveStartFolder(text)
            Connections {
                target: GeneralSettings
                enabled: !startFolderField.edited
                function onStartFolderChanged() { startFolderField.text = GeneralSettings.startFolder }
            }
        }
        Flow {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: 7
            PlainButton {
                width: Math.min(implicitWidth, parent.width)
                text: qsTr("Set folder")
                onClicked: sheet.saveStartFolder(startFolderField.text)
            }
            PlainButton {
                width: Math.min(implicitWidth, parent.width)
                objectName: "useCurrentStartFolder"
                text: qsTr("Use current folder")
                enabled: !!sheet.targetPane && sheet.targetPane.paneBackend.path.startsWith("/")
                onClicked: sheet.saveStartFolder(sheet.targetPane.paneBackend.path)
            }
            PlainButton {
                width: Math.min(implicitWidth, parent.width)
                objectName: "resetStartFolder"
                text: qsTr("Use Home")
                onClicked: sheet.saveStartFolder("")
            }
        }
        Note { text: qsTr("Applies when Files is launched without a path. If the folder is unavailable, Files opens Home."); size: 12 }
        Note { text: qsTr("New window view") }
        PlainButton {
            id: newWindowViewButton
            objectName: "newWindowView"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            readonly property string choiceLabel: sheet.viewChoices.find(choice => choice.value === GeneralSettings.newWindowView).label
            text: choiceLabel + "  ▾"
            Accessible.name: qsTr("New window view: %1").arg(choiceLabel)
            onClicked: viewMenu.popup(newWindowViewButton, 0, newWindowViewButton.height + 4)
            FolioMenu {
                id: viewMenu
                objectName: "newWindowViewMenu"
                onClosed: newWindowViewButton.forceActiveFocus(Qt.OtherFocusReason)
                Repeater {
                    model: sheet.viewChoices
                    FolioMenuItem {
                        required property var modelData
                        text: modelData.label
                        checked: GeneralSettings.newWindowView === modelData.value
                        onTriggered: sheet.errorMessage = GeneralSettings.setNewWindowView(modelData.value)
                    }
                }
            }
        }

        GeneralLabel { text: qsTr("Display") }
        SettingToggle {
            objectName: "fileThumbnails"
            text: qsTr("File thumbnails")
            explanation: qsTr("Show thumbnails instead of icons while browsing. Space still opens a preview when thumbnails are off.")
            checked: GeneralSettings.fileThumbnails
            onChangeRequested: value => sheet.errorMessage = GeneralSettings.setFileThumbnails(value)
        }
        SettingToggle {
            objectName: "showHiddenFiles"
            text: qsTr("Show hidden files")
            explanation: qsTr("Show hidden files in this pane. Other panes keep their own setting.")
            enabled: !!sheet.folder
            checked: !!sheet.folder && sheet.folder.showHidden
            onChangeRequested: value => sheet.folder.showHidden = value
        }
        PlainButton {
            objectName: "resetGridZoom"
            Layout.fillWidth: true
            text: qsTr("Reset grid zoom")
            enabled: !!sheet.targetPane
            onClicked: sheet.targetPane.zoom = 1
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        visible: sheet.section === "privacy"
        spacing: 7
        SettingToggle {
            objectName: "showRecents"
            text: Privacy.finishingRecents ? qsTr("Finishing Recents…")
                : Privacy.desktopAllowsRecents ? qsTr("Show recent files") : qsTr("Recents disabled by desktop settings")
            explanation: qsTr("Show Folio's recent-file list without changing what's recorded.")
            enabled: Privacy.desktopAllowsRecents && !Privacy.finishingRecents
            checked: Privacy.desktopAllowsRecents && Privacy.showRecents
            onChangeRequested: value => Privacy.setShowRecents(value, sheet.hostWindow)
        }
        SettingToggle {
            objectName: "recordRecents"
            text: qsTr("Record opened files in Folio")
            explanation: qsTr("Save files opened from Folio to its own Recents list. This does not change shared desktop recording.")
            enabled: Privacy.desktopAllowsRecents && !Privacy.finishingRecents && !Privacy.clearingRecents
            checked: Privacy.desktopAllowsRecents && Privacy.recordRecents
            onChangeRequested: value => Privacy.setRecordRecents(value, sheet.hostWindow)
        }
        SettingToggle {
            objectName: "reuseThumbnails"
            text: Privacy.finishingCache ? qsTr("Finishing cache work…") : qsTr("Reuse previews from disk")
            explanation: qsTr("Read existing thumbnails and previews. Turning this off leaves the cached files alone.")
            enabled: !Privacy.finishingCache
            checked: Privacy.reuseThumbnails
            onChangeRequested: value => Privacy.setReuseThumbnails(value, sheet.hostWindow)
        }
        SettingToggle {
            objectName: "saveThumbnails"
            text: qsTr("Save previews to disk")
            explanation: qsTr("Write thumbnails, previews and failure markers. You can still preview files with this off.")
            enabled: !Privacy.finishingCache
            checked: Privacy.saveThumbnails
            onChangeRequested: value => Privacy.setSaveThumbnails(value, sheet.hostWindow)
        }
        SettingToggle {
            objectName: "rememberFolderSorts"
            text: qsTr("Remember folder sort orders")
            explanation: qsTr("Save folder-specific sort orders. You can still change the sort for this visit.")
            checked: Privacy.rememberFolderSorts
            onChangeRequested: value => Privacy.setRememberFolderSorts(value, sheet.hostWindow)
        }
        SettingToggle {
            objectName: "rememberPluginItems"
            text: qsTr("Remember opened plugin items")
            explanation: qsTr("Save recently opened plugin items, like Tailnet machines, for the sidebar.")
            checked: Privacy.rememberPluginItems
            onChangeRequested: value => Privacy.setRememberPluginItems(value, sheet.hostWindow)
        }
        PlainButton {
            id: clearRecentsButton
            objectName: "clearRecentsButton"
            Layout.fillWidth: true
            text: qsTr("Clear Recents and stop recording…")
            Accessible.description: qsTr("Clear Folio and shared history and stop both recorders. Requires supported desktop settings.")
            enabled: Privacy.canClearRecents
            onClicked: sheet.clearRecentsRequested()
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        visible: sheet.section === "plugins"
        spacing: 7
        Note {
            text: Privacy.pluginChangesPending
                ? qsTr("Current options differ from the ones used at launch. Saved changes apply to new processes.")
                : qsTr("Changes apply when Files and the file chooser start as new processes. Running transfers aren't interrupted.")
        }
        PluginToggle {
            setting: "loadPlugins"
            enabled: true
            text: qsTr("Allow Folio plugins")
            explanation: qsTr("Plugins run commands as you, with access to your files and network. These controls are not a sandbox.")
        }
        PluginToggle {
            setting: "dropboxPlugin"
            text: qsTr("Dropbox")
            explanation: qsTr("Checks Dropbox's sync status. Dropbox Link asks Dropbox for a share link and copies it to your clipboard.")
        }
        PluginToggle {
            setting: "localSendPlugin"
            text: qsTr("LocalSend")
            explanation: qsTr("Starts LocalSend only when you choose its Share action, to send the selected files over the local network.")
        }
        PluginToggle {
            setting: "tailscalePlugin"
            text: qsTr("Tailscale")
            explanation: qsTr("Lists online Tailnet machines. Opening one browses it over SFTP; Taildrop sends the files you choose.")
        }
        PluginToggle {
            setting: "transcodePlugin"
            text: qsTr("Transcode")
            explanation: qsTr("Convert selected images and videos into new files only when you choose a Transcode action.")
        }
        PluginToggle {
            setting: "customPlugins"
            text: qsTr("Custom plugins")
            explanation: qsTr("Allow plugins from your data folder and development overrides. These can replace bundled plugins.")
        }
        PluginToggle {
            setting: "pollPlugins"
            text: qsTr("Background plugin checks")
            explanation: qsTr("Run checks at start, on a timer and on refresh. Dropbox Link and Tailnet need these checks; LocalSend and Transcode do not.")
        }
        PluginToggle {
            setting: "pluginFileDetails"
            text: qsTr("Plugin checks for selected files")
            explanation: qsTr("Let a plugin receive the selected file or folder path to show details, such as Dropbox sync status.")
        }
    }

    actions: PlainButton {
        objectName: "settingsDone"
        width: Math.min(implicitWidth, sheet.actionsWidth)
        text: qsTr("Done")
        onClicked: sheet.closeRequested()
    }
}
