import QtQml

// One button of a MenuButtons row: the entry it stands in for (its label
// and keys, said in its tooltip rather than drawn), the glyph drawn
// instead, and what it does.
QtObject {
    property string glyph
    property string text
    property string keys
    // Hidden buttons take no room, as hidden entries don't.
    property bool shown: true

    signal triggered()
}
