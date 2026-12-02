import QtQuick
import QtQuick.Pdf
import "Format.js" as Format

// Every page, scrolling, fitted to a comfortable reading width. Loaded on
// its own so a missing Qt PDF module only costs PDF previews.
Item {
    id: pdf

    // ↑ and ↓ move between the pages, or with only one, to the next item.
    readonly property bool scrolls: doc.pageCount > 1

    function fit() { view.scaleToWidth(Math.min(width - 48, 960), height) }
    function zoomBy(factor) { view.renderScale = Math.max(0.1, Math.min(10, view.renderScale * factor)) }
    function scroll(direction) { page(direction) }
    function page(direction) {
        view.goToPage(Math.max(0, Math.min(doc.pageCount - 1, view.currentPage + direction)))
    }

    PdfDocument {
        id: doc
        source: previewer.url
        onStatusChanged: if (doc.status === PdfDocument.Ready) Qt.callLater(pdf.fit)
    }

    PdfMultiPageView {
        id: view
        anchors.fill: parent
        document: doc
        visible: doc.status === PdfDocument.Ready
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
