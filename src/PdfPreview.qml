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
    property bool fitted: false
    readonly property bool hasFitSize: width > 48 && height > 0

    function innerTableView() {
        function walk(item) {
            if (!item)
                return null
            if (typeof item.forceLayout === "function" && item.originX !== undefined)
                return item
            const children = item.children || []
            for (let i = 0; i < children.length; ++i) {
                const found = walk(children[i])
                if (found)
                    return found
            }
            return null
        }
        return walk(view)
    }
    // PdfMultiPageView calls tableView.forceLayout() inside onRenderScaleChanged
    // before its bound pageHolderWidth updates, leaving wide pages stuck in an
    // oversized column until a window resize forces another layout.
    function relayout(resetHorizontal) {
        if (!view)
            return
        const table = innerTableView()
        if (!table)
            return
        table.forceLayout()
        if (resetHorizontal) {
            table.contentX = table.originX
        } else {
            const maxX = table.originX + Math.max(0, table.contentWidth - table.width)
            if (table.contentX > maxX)
                table.contentX = maxX
            else if (table.contentX < table.originX)
                table.contentX = table.originX
        }
    }
    function onDocumentReady() {
        if (!pdf || !view || !doc || doc.status !== PdfDocument.Ready)
            return
        fit()
        trackSelections()
    }
    function fit() {
        if (!view || !doc || doc.status !== PdfDocument.Ready || !hasFitSize)
            return
        fitted = true
        view.scaleToWidth(Math.min(width - 48, 960), height)
        relayout(true)
    }
    function zoomBy(factor) {
        if (!view || !doc || doc.status !== PdfDocument.Ready)
            return
        view.renderScale = Math.max(0.1, Math.min(10, view.renderScale * factor))
        relayout(false)
    }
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

    onHasFitSizeChanged: if (hasFitSize && !fitted && doc && doc.status === PdfDocument.Ready) Qt.callLater(pdf.onDocumentReady)

    PdfDocument {
        id: doc
        source: previewer.url
        onSourceChanged: {
            pdf.fitted = false
            pdf.activeSelection = null
            pdf.activeSelectionPage = -1
            view.selectedText = ""
        }
        onStatusChanged: if (doc.status === PdfDocument.Ready) Qt.callLater(pdf.onDocumentReady)
    }

    PdfMultiPageView {
        id: view
        anchors.fill: parent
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
        visible: doc.pageCount > 1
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
}
