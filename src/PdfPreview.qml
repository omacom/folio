import QtQuick
import QtQuick.Pdf
import "Format.js" as Format

// Every page, scrolling, fitted to a comfortable reading width. Loaded on
// its own so a missing Qt PDF module only costs PDF previews.
Item {
    id: pdf

    // ↑ and ↓ move between the pages, or with only one, to the next item.
    readonly property bool scrolls: !!doc && doc.pageCount > 1

    readonly property var doc: viewLoader.item ? viewLoader.item.doc : null
    readonly property var view: viewLoader.item ? viewLoader.item.view : null
    readonly property string documentUrl: previewer.url
    property string loadedUrl: ""
    property bool componentReady: false

    property var activeSelection: null
    property int activeSelectionPage: -1
    property bool fitted: false
    readonly property bool hasFitSize: width > 48 && height > 0

    function reloadDocument() {
        const url = documentUrl
        if (url === loadedUrl && (viewLoader.item || url.length === 0))
            return
        viewLoader.sourceComponent = null
        loadedUrl = url
        fitted = false
        activeSelection = null
        activeSelectionPage = -1
        if (url.length > 0)
            viewLoader.sourceComponent = pdfDocumentView
    }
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
        const table = innerTableView()
        if (!table)
            return
        table.forceLayout()
        if (resetHorizontal) {
            table.contentX = table.originX + Math.max(0, (table.contentWidth - table.width) / 2)
        } else {
            const maxX = table.originX + Math.max(0, table.contentWidth - table.width)
            if (table.contentX > maxX)
                table.contentX = maxX
            else if (table.contentX < table.originX)
                table.contentX = table.originX
        }
    }
    function onDocumentReady() {
        if (!view || !doc || doc.status !== PdfDocument.Ready)
            return
        if (!fitted)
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
        if (!view || !doc || doc.pageCount <= 0)
            return
        view.goToPage(Math.max(0, Math.min(doc.pageCount - 1, view.currentPage + direction)))
    }
    function isVisibleInView(item) {
        if (!item || !item.visible || !view)
            return false
        const bounds = item.mapToItem(view, 0, 0, item.width, item.height)
        return bounds.y + bounds.height > 0 && bounds.y < view.height
            && bounds.x + bounds.width > 0 && bounds.x < view.width
    }
    function trackSelections() {
        const loaded = viewLoader.item
        if (!loaded)
            return
        const tracked = loaded.tracked
        function walk(item) {
            if (!item)
                return
            if (item.contentItem && !tracked.has(item.contentItem)) {
                tracked.add(item.contentItem)
                item.contentItem.childrenChanged.connect(pdf.trackSelections)
            }
            if (typeof item.copyToClipboard === "function" && !tracked.has(item)) {
                tracked.add(item)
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
        walk(loaded.view)
    }
    function copy() {
        previewer.suppressCopyRelease(pdf.Window.window)
        const selection = pdf.activeSelection
        if (selection && selection.page === pdf.activeSelectionPage
                && selection.text.length > 0 && pdf.isVisibleInView(selection))
            selection.copyToClipboard()
    }

    Component.onCompleted: {
        componentReady = true
        reloadDocument()
    }
    onDocumentUrlChanged: if (componentReady) reloadDocument()
    onHasFitSizeChanged: if (hasFitSize && !fitted && doc && doc.status === PdfDocument.Ready) Qt.callLater(pdf.onDocumentReady)

    // Recreating PdfDocument + PdfMultiPageView per document avoids Qt 6 keeping
    // the previous document's maxPageWidth and TableView scroll/layout state.
    Loader {
        id: viewLoader
        anchors.fill: parent
        onLoaded: {
            if (pdf.doc && pdf.doc.status === PdfDocument.Ready)
                pdf.onDocumentReady()
            else
                pdf.trackSelections()
        }
    }

    Component {
        id: pdfDocumentView

        Item {
            property alias doc: pdfDoc
            property alias view: pdfView
            readonly property var tracked: new WeakSet()

            PdfDocument {
                id: pdfDoc
                source: pdf.loadedUrl
                onStatusChanged: status => { if (status === PdfDocument.Ready && pdf.doc === pdfDoc) Qt.callLater(pdf.onDocumentReady) }
            }

            PdfMultiPageView {
                id: pdfView
                anchors.fill: parent
                document: pdfDoc
                visible: pdfDoc.status === PdfDocument.Ready
            }
        }
    }

    FolioText {
        anchors.centerIn: parent
        visible: !!doc && doc.status === PdfDocument.Error
        text: doc ? qsTr("Couldn't open this PDF: %1").arg(doc.error) : ""
        color: theme.foreground
    }

    Rectangle {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 16
        visible: !!doc && doc.pageCount > 1
        width: pageLabel.implicitWidth + 20
        height: pageLabel.implicitHeight + 10
        radius: Math.min(4, theme.radius)
        color: theme.background
        FolioText {
            id: pageLabel
            anchors.centerIn: parent
            text: {
                translator.language
                return doc && view
                    ? qsTr("Page %1 of %2").arg(Format.integer(view.currentPage + 1))
                                           .arg(Format.integer(doc.pageCount))
                    : ""
            }
            color: theme.secondaryForeground
            size: 12
        }
    }
}
