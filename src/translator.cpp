#include "translator.h"

#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QStandardPaths>
#include <cstring>

namespace {

// Strings Qt translates with tr() of its own, which reach this translator
// because it ignores the context. Marked here so that they're in the
// catalog, with where they show.
[[maybe_unused]] const char *const qtStrings[] = {
    // The text fields' right-click menu (PlainField, from Qt Quick
    // Controls); its Cut, Copy, Paste and Delete are the file menu's.
    QT_TR_NOOP("Undo"), QT_TR_NOOP("Redo"), QT_TR_NOOP("Select All"),
    // Qt PDF's errors, in lowercase after "Couldn't open this PDF: %1".
    QT_TR_NOOP("file not found"), QT_TR_NOOP("invalid file format"), QT_TR_NOOP("incorrect password"),
    QT_TR_NOOP("unsupported security scheme"), QT_TR_NOOP("data not yet available"), QT_TR_NOOP("unknown error"),
    // Qt Multimedia's player errors (its FFmpeg backend), after "Couldn't
    // play this file: %1".
    QT_TR_NOOP("Could not open file"), QT_TR_NOOP("Could not find stream information for media file"),
};

// One registry code on the first line; anything else, or no file, is English.
QString readLanguage(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return "en";
    const QString code = QString::fromUtf8(file.readLine()).trimmed();
    static const QRegularExpression valid("^[a-z]{2,3}(-[A-Za-z]{2})?$");
    return valid.match(code).hasMatch() ? code : "en";
}

// The locale Omarchy formats this language with, from its registry, so the
// app's numbers and dates match the desktop's (Arabic there uses Western
// digits); without Omarchy, Qt's own locale for the code.
QLocale formatLocale(const QString &language) {
    const QString omarchyPath = qEnvironmentVariable("OMARCHY_PATH");
    if (!omarchyPath.isEmpty()) {
        QFile registry(omarchyPath + "/default/i18n/locales.json");
        if (registry.open(QIODevice::ReadOnly)) {
            const QString name = QJsonDocument::fromJson(registry.readAll()).object()
                                     .value(language).toObject().value("formatLocale").toString();
            if (!name.isEmpty())
                return QLocale(name);
        }
    }
    return QLocale(language);
}

// Only an explicit date/time override breaks the UI-language default.
// Qt accepts POSIX locale names with codesets/modifiers. Unknown names
// resolve to C; ignore those, but honor an explicitly requested C/POSIX.
QLocale dateLocale(const QLocale &fallback) {
    QString name = qEnvironmentVariable("LC_ALL");
    if (name.isEmpty())
        name = qEnvironmentVariable("LC_TIME");
    if (name.isEmpty())
        return fallback;
    const QString base = name.section('.', 0, 0).section('@', 0, 0);
    if (base == "C" || base == "POSIX")
        return QLocale::c();
    const QLocale locale(name);
    return locale.language() == QLocale::C ? fallback : locale;
}

} // namespace

// CLDR cardinal plural categories for whole counts, for Omarchy's languages
// (the same rules as Omarchy's shell/Commons/Plural.js).
QString Translator::pluralCategory(const QString &code, long long count) {
    const long long n = count < 0 ? -count : count, n10 = n % 10, n100 = n % 100;
    const bool millions = n != 0 && n % 1000000 == 0;
    const bool teens = n100 >= 12 && n100 <= 14;
    auto in = [&](std::initializer_list<const char *> codes) {
        for (const char *c : codes) if (code == QLatin1String(c)) return true;
        return false;
    };
    if (in({"ja", "ko", "zh-CN", "zh-TW", "th", "vi", "id", "ms"})) return "other";
    if (in({"hi", "bn", "fa", "si"})) return n <= 1 ? "one" : "other";
    if (in({"fr", "pt-BR"})) return n <= 1 ? "one" : millions ? "many" : "other";
    if (in({"ca", "es-MX", "it", "pt"})) return n == 1 ? "one" : millions ? "many" : "other";
    if (code == "fil") return (n10 == 4 || n10 == 6 || n10 == 9) ? "other" : "one";
    if (code == "is") return n10 == 1 && n100 != 11 ? "one" : "other";
    if (in({"cs", "sk"})) return n == 1 ? "one" : n >= 2 && n <= 4 ? "few" : "other";
    if (code == "pl") return n == 1 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "many";
    if (in({"ru", "uk"})) return n10 == 1 && n100 != 11 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "many";
    if (in({"hr", "sr"})) return n10 == 1 && n100 != 11 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "other";
    if (code == "sl") return n100 == 1 ? "one" : n100 == 2 ? "two" : n100 >= 3 && n100 <= 4 ? "few" : "other";
    if (code == "lt") return n100 >= 11 && n100 <= 19 ? "other" : n10 == 1 ? "one" : n10 >= 2 ? "few" : "other";
    if (code == "lv") return n10 == 0 || (n100 >= 11 && n100 <= 19) ? "zero" : n10 == 1 ? "one" : "other";
    if (code == "ro") return n == 1 ? "one" : n == 0 || (n100 >= 1 && n100 <= 19) ? "few" : "other";
    if (code == "ar") {
        if (n <= 2) return n == 0 ? "zero" : n == 1 ? "one" : "two";
        return n100 >= 3 && n100 <= 10 ? "few" : n100 >= 11 ? "many" : "other";
    }
    if (code == "he") return n == 1 ? "one" : n == 2 ? "two" : "other";
    if (code == "ga") return n == 1 ? "one" : n == 2 ? "two" : n >= 3 && n <= 6 ? "few" : n >= 7 && n <= 10 ? "many" : "other";
    return n == 1 ? "one" : "other";
}

Translator::Translator(const QString &languageFile, const QString &catalogDirectory, QObject *parent)
    : QTranslator(parent),
      m_languageFile(languageFile.isEmpty()
                         ? QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/omarchy/language"
                         : languageFile),
      m_catalogDirectory(catalogDirectory) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Translator::reload);
    reload();
}

// ~QTranslator unregisters only after the catalog and its lock are gone, while
// a worker thread may still be translating through the application.
Translator::~Translator() {
    if (QCoreApplication::instance())
        QCoreApplication::removeTranslator(this);
}

QString Translator::language() const {
    QReadLocker locker(&m_lock);
    return m_language;
}

QString Translator::dateLocale() const {
    QReadLocker locker(&m_lock);
    return m_dateLocale;
}

bool Translator::isEmpty() const {
    QReadLocker locker(&m_lock);
    return m_strings.isEmpty();
}

QString Translator::translate(const char *, const char *sourceText, const char *, int n) const {
    if (!sourceText)
        return {};
    QReadLocker locker(&m_lock);
    // A null string tells Qt there is no translation, so it shows the English.
    const auto it = m_strings.constFind(QByteArray::fromRawData(sourceText, qsizetype(std::strlen(sourceText))));
    if (it == m_strings.cend())
        return {};
    const auto &[code, value] = it.value();
    if (value.isString())
        return value.toString();
    if (value.isObject()) {
        const QJsonObject forms = value.toObject();
        const QString form = forms.value(n < 0 ? "other" : pluralCategory(code, n)).toString();
        return form.isEmpty() ? forms.value("other").toString() : form;
    }
    return {};
}

QHash<QString, QPair<QString, QJsonValue>> Translator::catalog(const QString &directory,
                                                                const QString &language) {
    QHash<QString, QPair<QString, QJsonValue>> strings;
    QStringList codes{"en", language.section('-', 0, 0), language};
    codes.removeDuplicates();
    for (const auto &code : codes) {
        QFile catalog(directory + "/" + code + ".json");
        if (!catalog.open(QIODevice::ReadOnly))
            continue;
        const QJsonObject object = QJsonDocument::fromJson(catalog.readAll()).object();
        for (auto it = object.begin(); it != object.end(); ++it)
            if ((it.value().isString() && !it.value().toString().isEmpty()) || it.value().isObject())
                strings.insert(it.key(), {code, it.value()});
    }
    return strings;
}

void Translator::reload() {
    const QString directory = QFileInfo(m_languageFile).absolutePath();
    const auto nearestAncestor = [&]() {
        QString ancestor = directory;
        while (!QFileInfo::exists(ancestor)) {
            const QString parent = QFileInfo(ancestor).absolutePath();
            if (parent == ancestor)
                break;
            ancestor = parent;
        }
        return ancestor;
    };

    // omarchy-language replaces the file, which drops it from the watch, and a
    // first pick creates it; watch its nearest existing ancestor too and re-arm
    // every time so creating ~/.config/omarchy later works without restarting.
    // Re-check after arming watches in case a deeper ancestor or the file was
    // created in the window between the existence walk and addPath().
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto paths = m_watcher.files() + m_watcher.directories();
        if (!paths.isEmpty())
            m_watcher.removePaths(paths);

        const QString ancestor = nearestAncestor();
        const bool hadFile = QFileInfo::exists(m_languageFile);
        QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), directory, m_languageFile};
        candidates.removeDuplicates();
        for (const auto &path : candidates)
            if (QFileInfo::exists(path))
                m_watcher.addPath(path);

        if (nearestAncestor() == ancestor && QFileInfo::exists(m_languageFile) == hadFile)
            break;
    }

    // Catalogs are compiled in, so only a different language needs a reload.
    const QString language = readLanguage(m_languageFile);
    if (language == this->language())
        return;

    const auto strings = catalog(m_catalogDirectory, language);
    QHash<QByteArray, QPair<QString, QJsonValue>> utf8Strings;
    utf8Strings.reserve(strings.size());
    for (auto it = strings.cbegin(); it != strings.cend(); ++it)
        utf8Strings.insert(it.key().toUtf8(), it.value());
    QLocale locale = formatLocale(language);
    const QLocale dates = ::dateLocale(locale);
    // name() drops nondefault scripts (sr_Latn_RS becomes sr_RS). Keep the
    // script when QML reparses it, and preserve the explicit C locale.
    const QString dateName = dates.language() == QLocale::C ? QString("C") : dates.bcp47Name();
    {
        QWriteLocker locker(&m_lock);
        m_language = language;
        m_dateLocale = dateName;
        m_strings = std::move(utf8Strings);
    }
    // Numbers and sorting still follow the UI language, as does mirroring.
    // Dates use their separate locale without changing those defaults.
    // Numbers aren't grouped, as in Omarchy.
    locale.setNumberOptions(QLocale::OmitGroupSeparator);
    QLocale::setDefault(locale);
    QGuiApplication::setLayoutDirection(locale.textDirection());
    emit changed();
}
