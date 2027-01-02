import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import "Format.js" as Format

// A larger look at the selected file and the facts about it, with the one
// action that matters: open it. The last of the columns, after the file.
Rectangle {
    id: pane

    // The pane whose selected item this shows, and whose backend and file
    // work the button acts through.
    property var folderPane: null
    readonly property bool inChooser: typeof chooser !== "undefined" && !!chooser
    // Hidden, it shows nothing, so moving through files doesn't read them,
    // look for their trash notes or make large thumbnails for nobody.
    readonly property var item: visible && folderPane ? folderPane.current : ({})
    readonly property bool hasItem: item !== undefined && item.path !== undefined
    // An item in the trash shows where it came from and when it was
    // deleted, and offers Restore rather than Open. Its note is read in the
    // background; until it's in, the item looks trashed, as nearly all there
    // are, but Restore waits. What's inside a trashed folder has no note.
    readonly property bool noting: hasItem && folderPane.inTrash && info.origin === undefined
    readonly property string origin: info.origin || ""
    readonly property bool trashed: hasItem && origin.length > 0
    // A plugin's item shows its subtitle and its own details, and has no
    // date.
    readonly property bool pluginItem: hasItem && item.kind === "item"
    // The drive whose top folder is selected or shown, for its free space.
    readonly property var drive: {
        const shown = folderPane ? folderPane.paneBackend.path : ""
        for (const d of places.devices)
            if (d.free >= 0 && ((hasItem && d.path === item.path) || d.path === shown))
                return d
        return null
    }
    // Tab reaches the details after the panes while there's an app to pick
    // for the file, and Escape hands the keyboard back to the files.
    readonly property bool takesKeyboard: opensWith.visible
    readonly property bool hasKeyboard: opensWith.activeFocus
    function focusKeyboard() { opensWith.forceActiveFocus(Qt.TabFocusReason) }
    signal finished()
    function homeless(path) { return Format.homeless(path, places.home) }
    // A picture's size or a text's opening lines once they've been read off
    // the UI thread.
    readonly property var info: backend.details
    // The item's type and kind: its name's, or the one read off the UI thread, never one read for another item.
    readonly property string type: (info.path === item.path && info.mime) || item.mime || ""
    readonly property string kind: (info.path === item.path && info.kind) || item.kind || ""
    readonly property bool invalidLink: hasItem && (kind === "broken" || kind === "loop" || kind === "unreadable")
    readonly property bool isDir: hasItem && (kind === "folder" || (!kind && !!item.isDir))
    // Text files show their opening lines in a frame, archives the names inside.
    readonly property bool listed: hasItem && !invalidLink && (backend.readsAsText(kind, type) || backend.listsArchive(type))
    // A font shows a specimen of its own letters where a picture would be.
    readonly property bool fontItem: hasItem && !isDir && !invalidLink && !pluginItem && kind === "font"
    // Described once the folder's loaded has put the cursor back on its
    // item: a re-read leaves another item on the cursor's row for a moment,
    // and describing that would drop what's been read of this one.
    onItemChanged: Qt.callLater(describe)
    function describe() { backend.describe(item, !!folderPane && folderPane.inTrash) }
    // Gone (a folder selected, or another view), it describes nothing, so
    // plugins stop being asked about the file it showed last.
    Component.onDestruction: backend.describe({}, false)
    // Made executable or not from the menu: the item looks the same in the
    // folder, so its permissions are read again here.
    Connections {
        target: pane.folderPane ? pane.folderPane.paneFileOps : null
        function onModesChanged(paths) { if (pane.hasItem && paths.includes(pane.item.path)) pane.describe() }
    }

    // It sits on the columns' background, and their separator marks its
    // edge.
    color: "transparent"
    // It takes all the room right of the columns. The facts and the button
    // keep to a width that still reads as one block, centered under the
    // picture.
    readonly property int textWidth: Math.round(480 * theme.textScale)

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 28
        spacing: 22
        visible: pane.hasItem

        // The picture grows with the room, short of crowding out the facts
        // or pushing the Open button past the bottom of the pane.
        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 120
            Layout.preferredHeight: Math.round(Math.min(width * 0.75, pane.height * 0.55))
            Layout.maximumHeight: Math.round(Math.min(width * 0.75, pane.height * 0.55))

            // Moving quickly through files, each shows at once the small
            // thumbnail its row has already made (soft, but instant), and
            // the sharp picture once the cursor rests on it, or at once when
            // it was read ahead: resting on a file reads the ones beside it
            // too, so stepping through a folder finds each one ready. The
            // slow work (a large picture read, a video's frame made) is never
            // started for files only passed over.
            Image {
                id: quick
                anchors.fill: parent
                asynchronous: true
                fillMode: Image.PreserveAspectFit
                source: big.shown ? Format.thumb(pane.item.path, pane.type, 128, pane.item.modified) : ""
                visible: status === Image.Ready && !big.showing
            }
            Timer {
                id: rest
                interval: 120
                onTriggered: {
                    big.rest()
                    // A font is read once the cursor rests on it, as a sharp
                    // picture is.
                    if (pane.fontItem)
                        fontLoader.load(pane.item.path)
                }
            }
            // Keeps the previously displayed sharp picture visible briefly
            // while the next ready picture decodes into the back buffer, so
            // stepping between images never flashes blank or blurry.
            Timer {
                id: holdTimer
                interval: 60
                onTriggered: big.holdingOld = false
            }
            Connections {
                target: pane
                // The same file again (its folder re-read) stays as it is.
                function onItemChanged() { if (!pane.hasItem || pane.item.path !== big.rested) rest.restart() }
                // A font its name didn't name (an .otf, told from a formula
                // template by what it holds) is known once it's described:
                // read it if the cursor has already come to rest on it.
                function onFontItemChanged() {
                    if (pane.fontItem && big.rested === pane.item.path)
                        fontLoader.load(pane.item.path)
                }
            }
            // The files beside the one rested on, read ahead out of sight.
            Repeater {
                model: big.ahead
                Image {
                    required property var modelData
                    visible: false
                    asynchronous: true
                    source: big.sourceFor(modelData)
                }
            }
            Item {
                id: big
                anchors.fill: parent
                // As many pixels as it's drawn with, in steps, so resizing
                // the window doesn't read it again at every width.
                readonly property int pixels: Math.min(8192, Math.ceil(Math.max(width, height) * Screen.devicePixelRatio / 512) * 512)
                readonly property bool shown: pane.hasItem && !pane.isDir && !pane.listed && !pane.fontItem && !pane.pluginItem && !pane.invalidLink
                // The file the cursor last rested on, and those read ahead.
                property string rested: ""
                property var ahead: []
                function rest() {
                    rested = pane.hasItem ? pane.item.path : ""
                    const folder = pane.folderPane ? pane.folderPane.paneBackend.folder : null
                    const at = pane.folderPane ? pane.folderPane.currentIndex : -1
                    const near = []
                    if (folder && at >= 0)
                        for (const index of [at + 1, at - 1])
                            if (index >= 0 && index < folder.count) {
                                const item = folder.get(index)
                                if (!item.isDir && (item.kind === "image" || item.kind === "video" || item.kind === "pdf"))
                                    near.push(item)
                            }
                    ahead = near
                }
                readonly property url wantedSource: shown ? sourceFor(pane.item, pane.kind, pane.type) : ""
                readonly property bool alreadyLoaded: wantedSource != ""
                    && ((slot0.source == wantedSource && slot0.status === Image.Ready)
                        || (slot1.source == wantedSource && slot1.status === Image.Ready))
                readonly property bool ready: shown && (alreadyLoaded || rested === pane.item.path || ahead.some(item => item.path === pane.item.path))
                // A picture as sharp as the column is wide (one Qt can't
                // read, HEIC, gets the largest thumbnail); anything else the
                // largest thumbnail there is (1024 pixels: a video's frame, a
                // PDF's first page).
                function sourceFor(item, kind, mime) {
                    const k = kind || item.kind
                    const m = mime || item.mime
                    return k === "image" ? Format.sharp(item.path, m, pixels, item.modified)
                                         : Format.thumb(item.path, m, 1024, item.modified)
                }
                readonly property url targetSource: ready ? wantedSource : ""
                property int shownSlot: 0
                property bool holdingOld: false
                readonly property Image frontImage: shownSlot === 0 ? slot0 : slot1
                readonly property Image backImage: shownSlot === 0 ? slot1 : slot0
                readonly property bool showing: slot0.visible || slot1.visible
                // Gave up: no picture of it to be had.
                readonly property bool failed: ready && targetSource != ""
                    && ((frontImage.source == targetSource && frontImage.status === Image.Error)
                        || (backImage.source == targetSource && backImage.status === Image.Error))

                function clearHold() {
                    holdTimer.stop()
                    holdingOld = false
                }

                function syncTarget() {
                    if (!shown) {
                        clearHold()
                        slot0.source = ""
                        slot1.source = ""
                        return
                    }
                    if (targetSource == "") {
                        clearHold()
                        return
                    }
                    if (frontImage.source == targetSource && frontImage.status === Image.Ready) {
                        clearHold()
                        return
                    }
                    if (backImage.source == targetSource && backImage.status === Image.Ready) {
                        clearHold()
                        shownSlot = 1 - shownSlot
                        return
                    }
                    if (backImage.source == targetSource && backImage.status === Image.Error) {
                        clearHold()
                        return
                    }
                    holdingOld = frontImage.status === Image.Ready && frontImage.source != ""
                    if (holdingOld)
                        holdTimer.restart()
                    else
                        holdTimer.stop()
                    backImage.source = targetSource
                }
                Component.onCompleted: syncTarget()
                onTargetSourceChanged: syncTarget()
                onShownChanged: if (!shown) syncTarget()

                component ImageSlot: Image {
                    required property int slot
                    anchors.fill: parent
                    asynchronous: true
                    fillMode: Image.PreserveAspectFit
                    visible: big.shown && big.ready && big.shownSlot === slot && status === Image.Ready
                             && (source == big.targetSource || big.holdingOld)
                    onStatusChanged: {
                        if (big.shownSlot !== slot && source == big.targetSource) {
                            if (status === Image.Ready) {
                                big.clearHold()
                                big.shownSlot = slot
                            } else if (status === Image.Error) {
                                big.clearHold()
                            }
                        }
                    }
                }
                ImageSlot { id: slot0; slot: 0 }
                ImageSlot { id: slot1; slot: 1 }
            }

            // Text files show their opening lines instead of a picture, archives the names inside.
            Rectangle {
                anchors.fill: parent
                visible: pane.listed
                color: theme.background
                border.width: 1
                border.color: Qt.alpha(theme.foreground, 0.12)
                clip: true
                FolioText {
                    anchors.fill: parent
                    anchors.margins: 14
                    text: pane.info.text || ""
                    color: theme.foreground
                    size: 10
                    wrapMode: Text.WrapAnywhere
                    elide: Text.ElideRight
                }
            }

            // A font shows its own letters: a specimen drawn in the file's
            // own face. FontLoader keeps the last font it was given, so the
            // specimen shows only once the font in it is the one selected,
            // and a font it can't read falls back to the glyph below.
            Rectangle {
                id: specimen
                objectName: "fontSpecimen"
                anchors.fill: parent
                visible: pane.fontItem && fontLoader.asked === pane.item.path && fontLoader.status === FontLoader.Ready
                color: theme.background
                border.width: 1
                border.color: Qt.alpha(theme.foreground, 0.12)
                clip: true
                // The specimen fills a wide pane as a picture does, up to twice its size.
                readonly property real zoom: Math.max(1, Math.min(2, width / 480))

                FontLoader {
                    id: fontLoader
                    objectName: "fontLoader"
                    // The font file the loader was last given.
                    property string asked: ""
                    function load(path) {
                        asked = path
                        source = Format.fileUrl(path)
                    }
                }

                // A line of the specimen, drawn in the font as FontLoader read
                // it from the file, style and all: the family name alone would
                // pick an installed face of the same family over the file's.
                component SpecimenLine: Text {
                    property real size: 13
                    textFormat: Text.PlainText
                    font.family: fontLoader.font.family
                    font.styleName: fontLoader.font.styleName
                    font.weight: fontLoader.font.weight
                    font.pixelSize: Math.round(size * theme.textScale)
                    color: theme.foreground
                }

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 14
                    spacing: 8

                    // The lines sit in the middle of the frame, the big
                    // letters taking the room the lines below leave them, as
                    // large as fits without outgrowing the frame: Text.Fit
                    // only ever shrinks from the size it is given.
                    Item { Layout.fillHeight: true }
                    SpecimenLine {
                        objectName: "fontSample"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: Math.round(44 * specimen.zoom * theme.textScale)
                        Layout.maximumHeight: Math.round(160 * specimen.zoom * theme.textScale)
                        text: "Aa"
                        fontSizeMode: Text.Fit
                        size: 160 * specimen.zoom
                        minimumPixelSize: Math.round(24 * specimen.zoom * theme.textScale)
                        color: theme.brightForeground
                    }
                    SpecimenLine {
                        Layout.fillWidth: true
                        text: "The quick brown fox jumps over the lazy dog"
                        size: 15 * specimen.zoom
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    SpecimenLine {
                        Layout.fillWidth: true
                        text: "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                        size: 12 * specimen.zoom
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    SpecimenLine {
                        Layout.fillWidth: true
                        text: "abcdefghijklmnopqrstuvwxyz"
                        size: 12 * specimen.zoom
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    // The least telling line goes first in a short pane,
                    // where the rest would otherwise be cut off.
                    SpecimenLine {
                        Layout.fillWidth: true
                        visible: specimen.height >= Math.round(178 * specimen.zoom * theme.textScale)
                        text: "0123456789 !?&@#%()[]{}"
                        size: 12 * specimen.zoom
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    Item { Layout.fillHeight: true }
                }
            }

            // Only for what has no picture: while one's on its way (moving
            // quickly through files) the space stays empty rather than
            // flashing the icon. A font's glyph waits for the specimen, and
            // comes back for a font that can't be read.
            Glyph {
                objectName: "heroGlyph"
                anchors.centerIn: parent
                visible: pane.hasItem && !pane.listed
                         && (pane.fontItem ? fontLoader.asked === pane.item.path && fontLoader.status === FontLoader.Error
                                           : !big.shown || (big.failed && quick.status !== Image.Ready))
                name: Format.itemGlyph(pane.item, pane.kind)
                size: 72
                scaled: false
                stroke: 1.2
                color: pane.isDir ? theme.accent : theme.secondaryForeground
            }
        }

        ColumnLayout {
            spacing: 4
            Layout.fillWidth: true
            Layout.maximumWidth: pane.textWidth
            Layout.alignment: Qt.AlignHCenter
            // Aligned explicitly, so that they're mirrored: left as they
            // are, a Latin name would stay on the left.
            FolioText {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                text: pane.item.name || ""
                color: theme.brightForeground
                size: 15
                font.weight: Font.DemiBold
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                maximumLineCount: 3
                elide: Text.ElideRight
            }
            FolioText {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                text: {
                    translator.language // The type's name comes from the system, in the language of the moment.
                    return Format.summary(pane.item, backend.typeName(pane.type), pane.kind)
                }
                color: theme.secondaryForeground
                size: 12
                elide: Text.ElideRight
            }
        }

        component FactLabel: FolioText {
            color: theme.secondaryForeground
            size: 12
        }
        component FactValue: FolioText {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignRight
            color: theme.foreground
            size: 12
        }

        GridLayout {
            id: facts
            Layout.fillWidth: true
            Layout.maximumWidth: pane.textWidth
            Layout.alignment: Qt.AlignHCenter
            columns: 2
            rowSpacing: 12
            columnSpacing: 16

            FactLabel { visible: pane.trashed; text: qsTr("Original location") }
            FactValue {
                visible: pane.trashed
                text: pane.trashed ? pane.homeless(pane.origin.replace(/\/[^\/]*$/, "") || "/") : ""
                elide: Text.ElideMiddle
            }
            readonly property string linkTarget: pane.info.path === pane.item.path && pane.info.linkTarget ? pane.info.linkTarget : ""
            //: Where a symbolic link points.
            FactLabel { visible: facts.linkTarget.length > 0; text: qsTr("Target") }
            FactValue {
                visible: facts.linkTarget.length > 0
                text: facts.linkTarget ? pane.homeless(facts.linkTarget) : ""
                elide: Text.ElideMiddle
            }
            // When it was made, where the filesystem keeps that. Keep the row's
            // place while reading a local file so rows below don't jump.
            readonly property bool localFile: pane.hasItem && !(pane.folderPane && pane.folderPane.inTrash) && !pane.pluginItem
                                              && pane.item.path.startsWith("/")
            readonly property bool createdShown: !!pane.info.created || (backend.describing && localFile)
            FactLabel { visible: facts.createdShown; text: qsTr("Created") }
            FactValue {
                visible: facts.createdShown
                text: pane.info.created ? Format.stamp(pane.info.created, translator.dateLocale) : ""
            }
            FactLabel { visible: !pane.pluginItem; text: pane.trashed || pane.noting ? qsTr("Deleted") : qsTr("Modified") }
            FactValue {
                visible: !pane.pluginItem
                text: {
                    const when = pane.trashed ? pane.info.deleted : pane.noting ? null : pane.item.modified
                    return pane.hasItem && when ? Format.stamp(when, translator.dateLocale) : ""
                }
            }
            // As ls writes them; Make Executable in the menu changes them. The
            // row keeps its place while they're read, so moving through files
            // doesn't shift the rows below it. Not in the trash, where nothing
            // changes them.
            readonly property bool permissionsShown: localFile && !pane.invalidLink
            FactLabel { visible: facts.permissionsShown; text: qsTr("Permissions") }
            FactValue {
                visible: facts.permissionsShown
                text: pane.info.permissions || ""
            }
            FactLabel { visible: !!pane.drive; text: qsTr("Free space") }
            FactValue {
                visible: !!pane.drive
                text: {
                    translator.language // Re-read when the language (and so its digits) changes.
                    return pane.drive ? Format.size(pane.drive.free) : ""
                }
            }
            // What the file opens with, picked from the apps that can open
            // its type, which makes that app the type's default.
            FactLabel { visible: opensWith.visible; text: qsTr("Opens with") }
            PlainButton {
                id: opensWith
                // Read again after picking one, which changes the default.
                property int picked: 0
                readonly property var apps: {
                    picked
                    return pane.hasItem && !pane.isDir && !pane.trashed && !pane.pluginItem && !pane.invalidLink && pane.folderPane
                        ? pane.folderPane.paneFileOps.appsFor(pane.item.path, pane.type) : []
                }
                readonly property var current: apps.find(app => app.isDefault)
                // Another app's file dialog is no place to change one's apps.
                visible: apps.length > 1 && !pane.inChooser
                // Its width at most: a long app name shrinks it and loses its middle to …
                // rather than pushing the whole pane past its edge.
                Layout.alignment: Qt.AlignRight
                Layout.fillWidth: true
                Layout.maximumWidth: implicitWidth
                leftPadding: 12
                rightPadding: 12
                implicitWidth: Math.max(Math.round(88 * theme.textScale), Math.ceil(appName.implicitWidth) + Math.ceil(arrow.implicitWidth) + 6 + leftPadding + rightPadding)
                implicitHeight: Math.max(Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
                text: current ? current.name : qsTr("Choose")
                contentItem: RowLayout {
                    spacing: 6
                    FolioText { id: appName; Layout.fillWidth: true; size: 12; text: opensWith.text; elide: Text.ElideMiddle; color: theme.foreground; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    FolioText { id: arrow; size: 12; text: "▾"; color: theme.foreground; verticalAlignment: Text.AlignVCenter }
                }
                // A second click closes it again.
                onClicked: appsMenu.visible ? appsMenu.close() : appsMenu.popup(opensWith, 0, opensWith.height + 4)
                Keys.onEscapePressed: pane.finished()
                // Gone with the keyboard on it (another item selected with no
                // second app to pick), it hands the keyboard back. Unloading
                // the pane itself is handled by FolderColumns' FocusScope.
                onVisibleChanged: if (!visible && activeFocus) pane.finished()
                FolioMenu {
                    id: appsMenu
                    // A press on the button is left to its click, which closes it.
                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
                    Repeater {
                        model: opensWith.apps
                        FolioMenuItem {
                            required property var modelData
                            text: modelData.name
                            checked: modelData.isDefault
                            onTriggered: {
                                pane.folderPane.paneFileOps.setDefaultApp(pane.item.path, modelData.id)
                                opensWith.picked++
                            }
                        }
                    }
                }
            }
            readonly property bool dimensionsShown: !!pane.info.width || (backend.describing && pane.hasItem && pane.kind === "image")
            FactLabel { visible: facts.dimensionsShown; text: qsTr("Dimensions") }
            FactValue {
                visible: facts.dimensionsShown
                text: {
                    translator.language
                    return pane.info.width ? qsTr("%1 × %2").arg(Format.integer(pane.info.width))
                                                            .arg(Format.integer(pane.info.height)) : ""
                }
            }
            // A font's own names and size, read from the file itself.
            readonly property string fontFamily: pane.info.path === pane.item.path && pane.info.fontFamily ? pane.info.fontFamily : ""
            readonly property string fontStyle: pane.info.path === pane.item.path && pane.info.fontStyle ? pane.info.fontStyle : ""
            readonly property int fontGlyphs: pane.info.path === pane.item.path ? pane.info.fontGlyphs || 0 : 0
            FactLabel { visible: facts.fontFamily.length > 0; text: qsTr("Family") }
            FactValue {
                visible: facts.fontFamily.length > 0
                text: facts.fontFamily
                elide: Text.ElideMiddle
            }
            FactLabel { visible: facts.fontStyle.length > 0; text: qsTr("Style") }
            FactValue {
                visible: facts.fontStyle.length > 0
                text: facts.fontStyle
            }
            FactLabel { visible: facts.fontGlyphs > 0; text: qsTr("Glyphs") }
            FactValue {
                visible: facts.fontGlyphs > 0
                text: {
                    translator.language // Re-read when the language (and so its digits) changes.
                    return Format.integer(facts.fontGlyphs)
                }
            }
            // Plugins' rows, label and value in turn, after Folio's own: a
            // plugin's item's details, or what plugins say about a file.
            Repeater {
                model: (pane.pluginItem ? pane.item.details : pane.info.plugins || []).reduce((all, row) => all.concat([row[0], row[1]]), [])
                FolioText {
                    required property string modelData
                    required property int index
                    readonly property bool label: index % 2 === 0
                    Layout.fillWidth: !label
                    horizontalAlignment: label ? Text.AlignLeft : Text.AlignRight
                    text: modelData
                    color: label ? theme.secondaryForeground : theme.foreground
                    size: 12
                    elide: label ? Text.ElideNone : Text.ElideMiddle
                }
            }
        }

        Item { Layout.fillHeight: true }

        AbstractButton {
            id: openButton
            objectName: "openButton"
            // A file chooser answers from its own bar, not by opening.
            // An invalid link has nothing to open (unless it's in the trash,
            // where the button offers Restore).
            visible: !pane.inChooser && (pane.trashed || pane.noting || !pane.invalidLink)
            Layout.fillWidth: true
            Layout.maximumWidth: pane.textWidth
            Layout.alignment: Qt.AlignHCenter
            implicitHeight: Math.max(Math.round(40 * theme.textScale), Math.ceil(implicitContentHeight) + 12)
            focusPolicy: Qt.NoFocus
            hoverEnabled: true
            enabled: !pane.noting
            // Opening an archive extracts it (as Backend::open does), so the
            // button says Extract rather than naming an archive app. Decided off
            // the UI thread by Backend::describe() so selection changes never
            // stat the filesystem or probe mounts on the UI thread.
            readonly property bool archiveCandidate: pane.hasItem && !pane.isDir && !pane.pluginItem && !pane.invalidLink
                && !pane.trashed && !pane.noting && !pane.inChooser
            readonly property bool describedCurrent: pane.hasItem && pane.info.path === pane.item.path
            readonly property bool extractsOnOpen: archiveCandidate && describedCurrent && pane.info.extractable === true
            // While an uncached archive is still being described off-thread,
            // fall back to neutral "Open" instead of briefly advertising "Open with <app>".
            readonly property bool archivePending: archiveCandidate && !describedCurrent
                && pane.kind === "archive" && pane.item.path.startsWith("/")
            // Names the app the file opens in: "Open with Plain", read again
            // when Opens with picks another.
            readonly property string app: {
                opensWith.picked
                return pane.hasItem && !pane.isDir && !pane.invalidLink && !extractsOnOpen && !archivePending && pane.folderPane
                    ? pane.folderPane.paneFileOps.defaultAppName(pane.type) : ""
            }
            text: pane.trashed || pane.noting ? qsTr("Restore")
                : pane.isDir ? qsTr("Open folder")
                : extractsOnOpen ? qsTr("Extract")
                //: %1 is the name of the app the file opens in, like "Plain".
                : app ? qsTr("Open with %1").arg(app) : qsTr("Open")
            Accessible.name: text
            onClicked: pane.trashed ? pane.folderPane.paneFileOps.restore([pane.item.path]) : pane.folderPane.paneBackend.open(pane.item.path)
            background: Rectangle {
                radius: Math.min(4, theme.radius)
                color: openButton.hovered ? Qt.lighter(theme.accent, 1.08) : theme.accent
            }
            contentItem: RowLayout {
                // A long app name ends in … rather than running past the button.
                FolioText { Layout.leftMargin: 14; Layout.fillWidth: true; text: openButton.text; elide: Text.ElideRight; color: theme.accentForeground; font.weight: Font.DemiBold }
                FolioText { Layout.rightMargin: 14; text: "⏎"; color: theme.accentForeground }
            }
        }
    }
}
