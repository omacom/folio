#pragma once

#include <QHash>
#include <QObject>
#include <QStringList>
#include <QVariantList>

// The keys for Folio's actions: the built-in ones, or those in the
// [shortcuts] section of folio.conf, read once when Folio starts. Folio
// never writes that section, so what's there is always the user's own.
class Shortcuts : public QObject {
    Q_OBJECT

public:
    // `settingsFile` empty means the default, ~/.config/folio/folio.conf.
    explicit Shortcuts(const QString &settingsFile = {}, QObject *parent = nullptr);

    // For a Shortcut's `sequences`: the user's keys, or the built-in ones
    // (standard keys among them, as ints).
    Q_INVOKABLE QVariantList sequences(const QString &action) const;
    // Whether the user set keys of their own for `action`.
    Q_INVOKABLE bool isCustom(const QString &action) const;
    // For the shortcuts overlay: each way to do it, as the keys pressed
    // together ([["Ctrl", "L"], ["Alt", "D"]]).
    Q_INVOKABLE QVariantList keycaps(const QString &action) const;
    // For a menu: the first way to do it ("Ctrl+C").
    Q_INVOKABLE QString label(const QString &action) const;

    // "Ctrl + R" as ["Ctrl", "R"]; a last "+" is the plus key ("Ctrl++").
    static QStringList keysOf(const QString &chord);

private:
    QHash<QString, QList<QStringList>> m_custom;
};
