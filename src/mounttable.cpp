#include "mounttable.h"

#include <QFile>
#include <QHash>

namespace {

// The table writes a space, a tab, a newline and a backslash as \NNN.
QByteArray unescape(const QByteArray &field) {
    QByteArray text;
    for (qsizetype i = 0; i < field.size(); ++i) {
        if (field[i] == '\\' && i + 3 < field.size()) {
            bool ok = false;
            const int code = field.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                text += char(code);
                i += 3;
                continue;
            }
        }
        text += field[i];
    }
    return text;
}

} // namespace

QList<MountEntry> mountTable(bool topmost, const QString &table) {
    QList<MountEntry> entries;
    QFile file(table);
    if (!file.open(QIODevice::ReadOnly))
        return entries;
    // Read whole: a file in /proc says it's empty, so atEnd() would be true
    // before the first line. Each line: its own fields, the mount point the
    // fifth, then " - ", the type and what's mounted.
    for (const QByteArray &line : file.readAll().split('\n')) {
        const QList<QByteArray> fields = line.split(' ');
        const qsizetype dash = fields.indexOf("-");
        if (fields.size() < 5 || dash < 5 || dash + 2 >= fields.size())
            continue;
        entries << MountEntry{QString::fromUtf8(unescape(fields.at(4))), unescape(fields.at(dash + 2)),
                              fields.at(dash + 1)};
    }
    if (!topmost)
        return entries;
    QHash<QString, qsizetype> last;
    for (qsizetype i = 0; i < entries.size(); ++i)
        last.insert(entries.at(i).root, i);
    QList<MountEntry> top;
    for (qsizetype i = 0; i < entries.size(); ++i)
        if (last.value(entries.at(i).root) == i)
            top << entries.at(i);
    return top;
}
