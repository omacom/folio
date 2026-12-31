#pragma once

#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QVariantList>

// The folders you go to most, from the database zoxide keeps for the
// shell's `z`. Typed in the path bar, a word that isn't a path is looked up
// there, best match first; and every local folder Folio goes to is added
// to it, so `z` in a terminal knows the folders browsed here too. Without
// zoxide installed, there's nothing to suggest and nothing is added.
class Zoxide : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList matches READ matches NOTIFY matchesChanged)
    // The text the matches answer. While it isn't what's typed, a lookup for
    // what's typed is under way, and the matches are an earlier text's.
    Q_PROPERTY(QString text READ text NOTIFY matchesChanged)
    // Whether a lookup is under way.
    Q_PROPERTY(bool pending READ pending NOTIFY matchesChanged)
    // Whether zoxide is there to ask, as Folio starts.
    Q_PROPERTY(bool available READ available CONSTANT)

public:
    explicit Zoxide(QObject *parent = nullptr);
    ~Zoxide() override;

    // At most this many matches are shown.
    static constexpr int Limit = 8;
    // A lookup taking longer than this is ended with what it found so far.
    static constexpr int Timeout = 2000;

    // Each match is {path, name, typed, folder}: where it is, its last
    // part, the path as the path bar writes it (~ for home), and whether
    // it's a folder (what's typed can name a file).
    QVariantList matches() const { return m_matches; }
    bool available() const { return m_available; }
    QString text() const { return m_text; }
    bool pending() const { return m_running; }
    // Looks up `text`'s words (all of them, in order, as `z` takes them).
    // The folder `text` names from `current`, when there is one, comes
    // first; `current` itself is left out. The matches change when zoxide
    // answers; a newer lookup replaces one still running.
    void query(const QString &text, const QString &current, const QString &home);
    void clear();

    // Counts a visit to `folder` in zoxide's database, without waiting.
    static void add(const QString &folder);
    // Whether `text` reads as a path (or an address) rather than words to
    // look up.
    static bool looksLikePath(const QString &text);
    // The zoxide run: found on PATH unless set, and "" for none at all, as
    // the tests have it so they never touch the real database.
    static QString program();
    static void setProgram(const QString &program);
    static void resetProgram();

signals:
    void matchesChanged();

private:
    // Ends the lookup running, leaving the matches as they are.
    void stop();
    // The lookup running answers `text` with `matches`.
    void answer(const QVariantList &matches, const QString &text);
    void setMatches(const QVariantList &matches, const QString &text);
    static QVariantMap match(const QString &path, const QString &home);

    QVariantList m_matches;
    QString m_text;
    bool m_available = !program().isEmpty();
    QPointer<QProcess> m_running;
};
