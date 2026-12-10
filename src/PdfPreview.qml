import QtQuick
import QtQuick.Pdf
import "Format.js" as Format

// Every page, scrolling, fitted to a comfortable reading width. Loaded on
// its own so a missing Qt PDF module only costs PDF previews.
Item {
    id: pdf

    // ↑ and ↓ move between the pages, or with only one, to the next item.
    readonly property bool scrolls: doc.pageCount > 1

    property var activeSelection: null
    property int activeSelectionPage: -1
    readonly property var tracked: new WeakSet()

    // A spreadsheet's PDF has one sheet to a page, each named in its outline:
    // the sheets are offered as tabs along the bottom, as in a spreadsheet.
    readonly property bool sheets: previewer.sheets && sheetTabs.count > 0
    // A sheet is as wide as its columns, so it gets the whole width.
    function fit() { view.scaleToWidth(previewer.sheets ? width - 48 : Math.min(width - 48, 960), height) }
    function zoomBy(factor) { view.renderScale = Math.max(0.1, Math.min(10, view.renderScale * factor)) }
    function scroll(direction) { page(direction) }
    function page(direction) {
        view.goToPage(Math.max(0, Math.min(doc.pageCount - 1, view.currentPage + direction)))
    }
    function isVisibleInView(item) {
        if (!item || !item.visible)
            return false
        const bounds = item.mapToItem(view, 0, 0, item.width, item.height)
        return bounds.y + bounds.height > 0 && bounds.y < view.height
            && bounds.x + bounds.width > 0 && bounds.x < view.width
    }
    function trackSelections() {
        function walk(item) {
            if (!item)
                return
            if (item.contentItem && !pdf.tracked.has(item.contentItem)) {
                pdf.tracked.add(item.contentItem)
                item.contentItem.childrenChanged.connect(pdf.trackSelections)
            }
            if (typeof item.copyToClipboard === "function" && !pdf.tracked.has(item)) {
                pdf.tracked.add(item)
                item.textChanged.connect(() => {
                    if (item.text.length > 0) {
                        const previous = pdf.activeSelection
                        pdf.activeSelection = item
                        pdf.activeSelectionPage = item.page
                        if (previous && previous !== item)
                            previous.clear()
                    } else if (pdf.activeSelection === item) {
                        pdf.activeSelection = null
                        pdf.activeSelectionPage = -1
                    }
                })
            }
            const children = item.children || []
            for (let i = 0; i < children.length; ++i)
                walk(children[i])
        }
        walk(view)
    }
    function copy() {
        previewer.suppressCopyRelease(pdf.Window.window)
        const selection = pdf.activeSelection
        if (selection && selection.page === pdf.activeSelectionPage
                && selection.text.length > 0 && pdf.isVisibleInView(selection))
            selection.copyToClipboard()
    }

    PdfDocument {
        id: doc
        source: previewer.url
        onSourceChanged: {
            pdf.activeSelection = null
            pdf.activeSelectionPage = -1
            view.selectedText = ""
        }
        onStatusChanged: if (doc.status === PdfDocument.Ready) Qt.callLater(() => { pdf.fit(); pdf.trackSelections() })
    }

    PdfMultiPageView {
        id: view
        anchors.fill: parent
        anchors.bottomMargin: pdf.sheets ? sheetBar.height : 0
        document: doc
        visible: doc.status === PdfDocument.Ready
        Component.onCompleted: pdf.trackSelections()
    }

    FolioText {
        anchors.centerIn: parent
        visible: doc.status === PdfDocument.Error
        text: qsTr("Couldn't open this PDF: %1").arg(doc.error)
        color: theme.foreground
    }

    Rectangle {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 16
        visible: doc.pageCount > 1 && !pdf.sheets
        width: pageLabel.implicitWidth + 20
        height: pageLabel.implicitHeight + 10
        radius: Math.min(4, theme.radius)
        color: theme.background
        FolioText {
            id: pageLabel
            anchors.centerIn: parent
            text: {
                translator.language
                return qsTr("Page %1 of %2").arg(Format.integer(view.currentPage + 1))
                                            .arg(Format.integer(doc.pageCount))
            }
            color: theme.secondaryForeground
            size: 12
        }
    }

    Rectangle {
        id: sheetBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: pdf.sheets
        height: Math.round(38 * theme.textScale)
        color: theme.background
        Rectangle { width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }

        ListView {
            id: sheetList
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            orientation: ListView.Horizontal
            spacing: 2
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            currentIndex: view.currentPage
            model: PdfBookmarkModel { id: sheetModel; document: doc }
            delegate: Item {
                id: tab
                required property string title
                required property int page
                readonly property bool current: view.currentPage === page
                width: Math.min(260, label.implicitWidth + 28)
                height: sheetList.height
                Rectangle {
                    anchors.fill: parent
                    anchors.topMargin: 5
                    anchors.bottomMargin: 5
                    radius: Math.min(6, theme.radius)
                    color: tab.current ? Qt.alpha(theme.accent, 0.18)
                         : hover.hovered ? Qt.alpha(theme.foreground, 0.07) : "transparent"
                }
                FolioText {
                    id: label
                    anchors.centerIn: parent
                    width: Math.min(implicitWidth, 232)
                    elide: Text.ElideRight
                    text: tab.title
                    size: 13
                    color: tab.current ? theme.foreground : theme.secondaryForeground
                    font.weight: tab.current ? Font.DemiBold : Font.Normal
                }
                HoverHandler { id: hover }
                TapHandler { onTapped: view.goToPage(tab.page) }
            }
        }
        // Counted apart from the list, which makes its tabs only once shown.
        Repeater { id: sheetTabs; model: sheetModel; Item {} }
    }
}
