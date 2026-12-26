#include "spellcheck.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QVariantMap>

#ifdef FOLIO_HUNSPELL
#include <hunspell.hxx>
#endif

SpellCheck::SpellCheck(QObject *parent) : QObject(parent)
{
    loadFileTypes();
    loadCustomWords();
    loadHunspell();
}

SpellCheck::~SpellCheck()
{
#ifdef FOLIO_HUNSPELL
    delete m_hunspell;
#endif
}

bool SpellCheck::available() const
{
    return m_hunspell != nullptr;
}

void SpellCheck::loadFileTypes()
{
    // Bundled from dyne/file-extension-list (CC0), see src/filetypes.json.
    QFile file(QStringLiteral(":/filetypes.json"));
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const QJsonArray extensions = root.value(QStringLiteral("extensions")).toArray();
    for (const QJsonValue &value : extensions)
        m_fileTypes.insert(value.toString().toCaseFolded());
}

void SpellCheck::loadCustomWords()
{
    QString path = QString::fromUtf8(qgetenv("FOLIO_CUSTOM_DICTIONARY"));
    if (path.isEmpty())
        path = QDir::home().filePath(QStringLiteral(".config/folio/custom-dictionary.txt"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (!line.isEmpty() && !line.startsWith(QLatin1Char('#')))
            m_customWords.insert(line.toCaseFolded());
    }
}

void SpellCheck::loadHunspell()
{
#ifdef FOLIO_HUNSPELL
    // Tests point FOLIO_HUNSPELL_DICTIONARY at a temporary .dic; normal use
    // finds the system dictionary for the chosen language.
    QString dic = QString::fromUtf8(qgetenv("FOLIO_HUNSPELL_DICTIONARY"));
    if (dic.isEmpty()) {
        const QString lang = qEnvironmentVariableIsSet("FOLIO_SPELL_LANGUAGE")
                                 ? QString::fromUtf8(qgetenv("FOLIO_SPELL_LANGUAGE"))
                                 : QStringLiteral("en_US");
        for (const QString &dir : {QStringLiteral("/usr/share/hunspell"), QStringLiteral("/usr/share/myspell/dicts"),
                                   QStringLiteral("/usr/share/myspell")}) {
            const QString candidate = QDir(dir).filePath(lang + QStringLiteral(".dic"));
            if (QFileInfo::exists(candidate)) {
                dic = candidate;
                break;
            }
        }
    }
    if (dic.isEmpty() || !QFileInfo::exists(dic)) {
        qWarning() << "Spell check unavailable: no Hunspell dictionary (install hunspell-en_US).";
        return;
    }
    QString aff = dic;
    if (aff.endsWith(QLatin1String(".dic")))
        aff.chop(4);
    aff += QLatin1String(".aff");
    if (!QFileInfo::exists(aff)) {
        qWarning() << "Spell check unavailable: missing Hunspell affix file" << aff;
        return;
    }
    m_hunspell = new Hunspell(aff.toUtf8().constData(), dic.toUtf8().constData());
#else
    qWarning() << "Spell check unavailable: built without Hunspell.";
#endif
}

QVariantList SpellCheck::check(const QString &text) const
{
    QVariantList misses;
    if (!m_hunspell || text.isEmpty())
        return misses;
    // A common file extension after a dot is data, not a misspelling. Match
    // the full extension (letters and digits, e.g. ".mp4", ".7z", ".ps1xml")
    // before splitting words, so a digit inside the extension doesn't split
    // it and leak a fragment to Hunspell.
    static const QRegularExpression extRe(QStringLiteral("\\.([\\p{L}\\p{N}]+)"));
    QVector<QPair<qsizetype, qsizetype>> extRanges;
    auto extIt = extRe.globalMatch(text);
    while (extIt.hasNext()) {
        const QRegularExpressionMatch match = extIt.next();
        if (m_fileTypes.contains(match.captured(1).toCaseFolded()))
            extRanges.append({match.capturedStart(), match.capturedEnd()});
    }
    static const QRegularExpression wordRe(QStringLiteral("[\\p{L}\\p{M}]+(?:['’][\\p{L}\\p{M}]+)?"));
    auto it = wordRe.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const QString word = match.captured();
        const qsizetype start = match.capturedStart();
        const qsizetype end = match.capturedEnd();
        // Skip words inside a whitelisted extension.
        bool inExtension = false;
        for (const auto &range : extRanges) {
            if (start >= range.first && end <= range.second) {
                inExtension = true;
                break;
            }
        }
        if (inExtension)
            continue;
        if (m_customWords.contains(word.toCaseFolded()))
            continue;
#ifdef FOLIO_HUNSPELL
        const std::string utf8 = word.toUtf8().toStdString();
        if (m_hunspell->spell(utf8))
            continue;
#endif
        misses.append(QVariantMap{{QStringLiteral("word"), word},
                                  {QStringLiteral("start"), start},
                                  {QStringLiteral("length"), word.size()}});
    }
    return misses;
}
