import QtQuick
import QtQuick.Templates as T

// Opens a context menu: on a right-click, or by holding a finger on a
// touchscreen. Touches have no buttons, so `acceptedButtons` alone would let
// every quick tap through as well.
TapHandler {
    id: handler
    signal opened(var point)
    acceptedButtons: Qt.RightButton
    onTapped: (point, button) => { if (button === Qt.RightButton) opened(point) }
    onLongPressed: {
        if (handler.point.device.type !== PointerDevice.TouchScreen)
            return
        opened(handler.point)
        // A button under the finger lets go of it, or it would click on release.
        letGo.when = handler.parent instanceof T.AbstractButton
        letGo.when = false
    }
    readonly property Binding letGo: Binding { target: handler.parent; property: "enabled"; value: false; when: false }
}
