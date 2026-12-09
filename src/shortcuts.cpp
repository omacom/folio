#include "shortcuts.h"

#include <QFileInfo>
#include <QKeySequence>
#include <QSettings>

namespace {

struct Action {
    // What Shortcut.sequences takes: strings, or standard keys as ints.
    QVariantList sequences;
    // What the shortcuts overlay draws.
    QList<QStringList> keycaps;
};

const QHash<QString, Action> &builtIn() {
    static const QHash<QString, Action> actions = {
        // Moving around
        {"open", {{"Return", "Enter"}, {{"⏎"}}}},
        {"goUp", {{"Backspace", "Alt+Up"}, {{"Backspace"}}}},
        {"back", {{"Alt+Left", "Back"}, {{"Alt", "←"}}}},
        {"forward", {{"Alt+Right", "Forward"}, {{"Alt", "→"}}}},
        {"home", {{"Alt+Home"}, {{"Alt", "Home"}}}},
        {"editPath", {{"Ctrl+L", "Alt+D"}, {{"Ctrl", "L"}, {"Alt", "D"}}}},
        {"search", {{"/"}, {{"/"}}}},
        // Selecting
        {"selectAll", {{int(QKeySequence::SelectAll)}, {{"Ctrl", "A"}}}},
        // Files
        {"copy", {{int(QKeySequence::Copy)}, {{"Ctrl", "C"}}}},
        // Ctrl+X alone: StandardKey.Cut is Shift+Delete too on Linux, which
        // deletes for good here.
        {"cut", {{"Ctrl+X"}, {{"Ctrl", "X"}}}},
        {"paste", {{int(QKeySequence::Paste)}, {{"Ctrl", "V"}}}},
        {"copyPath", {{"Ctrl+Shift+C"}, {{"Ctrl", "Shift", "C"}}}},
        {"rename", {{"F2"}, {{"F2"}}}},
        {"duplicate", {{"Ctrl+Shift+D"}, {{"Ctrl", "Shift", "D"}}}},
        {"newFolder", {{"Ctrl+Shift+N"}, {{"Ctrl", "Shift", "N"}}}},
        {"preview", {{"Space"}, {{"Space"}}}},
        {"trash", {{"Delete"}, {{"Delete"}}}},
        {"deletePermanently", {{"Shift+Del"}, {{"Shift", "Delete"}}}},
        {"undo", {{"Ctrl+Z"}, {{"Ctrl", "Z"}}}},
        {"redo", {{"Ctrl+Shift+Z", "Ctrl+Y"}, {{"Ctrl", "Shift", "Z"}}}},
        {"pin", {{"Ctrl+P"}, {{"Ctrl", "P"}}}},
        {"contextMenu", {{"Alt+Return", "Alt+Enter", "Menu"}, {{"Alt", "⏎"}}}},
        // View
        {"viewColumns", {{"Ctrl+1"}, {{"Ctrl", "1"}}}},
        {"viewList", {{"Ctrl+2"}, {{"Ctrl", "2"}}}},
        {"viewGrid", {{"Ctrl+3"}, {{"Ctrl", "3"}}}},
        {"zoomIn", {{int(QKeySequence::ZoomIn), "Ctrl+="}, {{"Ctrl", "="}}}},
        {"zoomOut", {{int(QKeySequence::ZoomOut)}, {{"Ctrl", "-"}}}},
        {"zoomReset", {{"Ctrl+0"}, {{"Ctrl", "0"}}}},
        {"sortNext", {{"Ctrl+S"}, {{"Ctrl", "S"}}}},
        {"sortPrevious", {{"Ctrl+Shift+S"}, {{"Ctrl", "Shift", "S"}}}},
        {"foldersFirst", {{"Ctrl+Alt+S"}, {{"Ctrl", "Alt", "S"}}}},
        {"showHidden", {{"Ctrl+H"}, {{"Ctrl", "H"}}}},
        {"reload", {{"F5", "Refresh"}, {{"F5"}}}},
        {"filter", {{"Ctrl+F"}, {{"Ctrl", "F"}}}},
        // Window
        {"newWindow", {{int(QKeySequence::New)}, {{"Ctrl", "N"}}}},
        {"split", {{"Ctrl+Alt+N"}, {{"Ctrl", "Alt", "N"}}}},
        {"closeSplit", {{"Ctrl+W"}, {{"Ctrl", "W"}}}},
        {"help", {{"?"}, {{"?"}}}},
    };
    return actions;
}

// Lists of lists, which QML gets as arrays of arrays.
QVariantList toVariants(const QList<QStringList> &ways) {
    QVariantList list;
    for (const QStringList &keys : ways)
        list.append(QVariant(QVariant(keys).toList()));
    return list;
}

} // namespace

QStringList Shortcuts::keysOf(const QString &chord) {
    QString rest = chord.trimmed();
    const bool plus = rest.endsWith('+');
    if (plus)
        rest.chop(1);
    QStringList keys;
    for (const QString &part : rest.split('+')) {
        if (!part.trimmed().isEmpty())
            keys << part.trimmed();
    }
    if (plus)
        keys << QStringLiteral("+");
    return keys;
}

Shortcuts::Shortcuts(const QString &settingsFile, QObject *parent) : QObject(parent) {
    const QString file = settingsFile.isEmpty() ? QSettings().fileName() : settingsFile;
    // Opening settings that aren't there would make the file on the way out.
    if (!QFileInfo::exists(file))
        return;
    const QSettings settings(file, QSettings::IniFormat);
    for (auto it = builtIn().cbegin(); it != builtIn().cend(); ++it) {
        // Unquoted "R, F5" arrives as a list, quoted "Ctrl+," as one string.
        QList<QStringList> ways;
        for (const QString &chord : settings.value("shortcuts/" + it.key()).toStringList()) {
            const QStringList keys = keysOf(chord);
            if (!keys.isEmpty())
                ways << keys;
        }
        if (!ways.isEmpty())
            m_custom.insert(it.key(), ways);
    }
}

QVariantList Shortcuts::sequences(const QString &action) const {
    if (!m_custom.contains(action))
        return builtIn().value(action).sequences;
    QVariantList list;
    for (const QStringList &keys : m_custom.value(action))
        list << keys.join('+');
    return list;
}

bool Shortcuts::isCustom(const QString &action) const {
    return m_custom.contains(action);
}

QVariantList Shortcuts::keycaps(const QString &action) const {
    return toVariants(m_custom.contains(action) ? m_custom.value(action) : builtIn().value(action).keycaps);
}

QString Shortcuts::label(const QString &action) const {
    const QList<QStringList> ways = m_custom.contains(action) ? m_custom.value(action) : builtIn().value(action).keycaps;
    return ways.isEmpty() ? QString() : ways.first().join('+');
}
