import QtQuick
import Folio 1.0

// A 3D model to turn around with the mouse. One that can't be drawn, or any
// in a Folio built without F3D, is left to its thumbnail (see PreviewWindow).
Item {
    id: preview

    readonly property bool failed: model.status === ModelView.Error

    function zoomBy(factor) { model.zoomBy(factor) }
    function fit() { model.reset() }

    ModelView {
        id: model
        objectName: "modelView"
        anchors.fill: parent
        path: previewer.item.path || ""
        background: theme.darkBackground
    }

    FolioText {
        anchors.centerIn: parent
        visible: model.status === ModelView.Loading && slow.waited
        text: qsTr("Making a preview…")
        color: theme.secondaryForeground
    }
    // Most models are there at once; a flash of text would only distract.
    Timer {
        id: slow
        property bool waited: false
        interval: 300
        running: model.status === ModelView.Loading
        onRunningChanged: if (running) waited = false
        onTriggered: waited = true
    }
}
