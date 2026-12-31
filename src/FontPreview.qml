import QtQuick
import QtQuick.Layouts
import "Format.js" as Format

// A font sample sheet: the face at several sizes, a pangram, digits and
// punctuation, so a preview of a font file shows what it looks like.
Item {
    id: sheet

    property string path: previewer.item.path

    // The family name resolved from the font file itself (not its suffix),
    // falling back to the file's base name when the file isn't installed.
    readonly property string family: {
        if (fontLoader.status === FontLoader.Ready && fontLoader.name !== "")
            return fontLoader.name;
        const base = path.split("/").pop();
        return base.lastIndexOf(".") > 0 ? base.slice(0, base.lastIndexOf(".")) : base;
    }
    property string sample: {
        translator.language
        return qsTr("The quick brown fox jumps over the lazy dog")
    }
    property string digits: qsTr("0123456789")
    property string punctuation: qsTr("!@#$%^&*()_+-=[]{}|;:,.<>?/~`")

    // Register the font file so uninstalled families and different styles of
    // an installed family resolve to their real names instead of falling back.
    FontLoader {
        id: fontLoader
        source: path
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 28
        spacing: 18
        Item { Layout.fillHeight: true }

        // The face's own name, set in it.
        FolioText {
            Layout.alignment: Qt.AlignHCenter
            text: sample
            color: theme.brightForeground
            size: 30
            font.family: family
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
        }

        // Sizes, each set in the face, smallest to largest (one per line so
        // none is cut off by a narrow pane).
        Column {
            spacing: 6
            Repeater {
                model: [8, 10, 12, 14, 16, 20, 24, 28, 32, 40]
                FolioText {
                    text: sample
                    size: modelData
                    font.family: family
                    color: theme.foreground
                    wrapMode: Text.NoWrap
                }
            }
        }

        FolioText {
            Layout.alignment: Qt.AlignHCenter
            text: digits
            size: 16
            font.family: family
            color: theme.secondaryForeground
        }
        FolioText {
            Layout.alignment: Qt.AlignHCenter
            text: punctuation
            size: 14
            font.family: family
            color: theme.secondaryForeground
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
        }

        Item { Layout.fillHeight: true }
    }
}
