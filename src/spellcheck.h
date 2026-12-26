#ifndef SPELLCHECK_H
#define SPELLCHECK_H

#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>

class Hunspell;

// Spell checking for Folio's text fields. Words are checked against a
// Hunspell dictionary, a user's custom word list, and a whitelist of common
// file extensions: an extension after a dot is never flagged when it is in
// that whitelist, so ".jpg" or ".pdf" is not labeled a typo or an error.
class SpellCheck : public QObject {
    Q_OBJECT

public:
    explicit SpellCheck(QObject *parent = nullptr);
    ~SpellCheck() override;

    // Whether a Hunspell dictionary was found and loaded.
    Q_INVOKABLE bool available() const;
    // The misspelled words in `text`, each as {word, start, length}.
    // Whitelisted file extensions and custom-dictionary words are skipped.
    Q_INVOKABLE QVariantList check(const QString &text) const;

private:
    void loadFileTypes();
    void loadCustomWords();
    void loadHunspell();

    Hunspell *m_hunspell = nullptr;
    QSet<QString> m_customWords;
    QSet<QString> m_fileTypes;
};

#endif // SPELLCHECK_H
