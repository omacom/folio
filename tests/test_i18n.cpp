#include "test_helpers.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

// Omarchy's 49 language codes (matching scripts/i18n-sync.py).
static const QStringList &omarchyLanguageCodes()
{
    static const QStringList codes{"ar", "bg", "bn", "ca", "cs", "da", "de", "el", "es-MX", "et", "fa", "fi", "fil",
                                   "fr", "ga", "he", "hi", "hr", "hu", "id", "is", "it", "ja", "ko", "lt", "lv", "ms",
                                   "nl", "no", "pl", "pt", "pt-BR", "ro", "ru", "si", "sk", "sl", "sr", "sv", "sw",
                                   "ta", "th", "tr", "uk", "ur", "uz", "vi", "zh-CN", "zh-TW"};
    return codes;
}

// A source file with its comments left out (their examples aren't calls)
// and its strings kept whole, so neither hides the other.
static QString withoutComments(const QString &text, bool cpp)
{
    QString out;
    for (qsizetype i = 0; i < text.size();) {
        const QChar c = text.at(i);
        if (text.mid(i, 2) == "//") {
            const qsizetype end = text.indexOf('\n', i);
            i = end < 0 ? text.size() : end;
        } else if (text.mid(i, 2) == "/*") {
            const qsizetype end = text.indexOf("*/", i + 2);
            i = end < 0 ? text.size() : end + 2;
        } else if (cpp && c == '"' && i > 0 && text.at(i - 1) == 'R') {
            // A raw string (a pattern) holds quotes of its own; it's no
            // translation, so it's left out whole.
            const qsizetype open = text.indexOf('(', i);
            const QString close = ')' + text.mid(i + 1, open - i - 1) + '"';
            out += "\"\"";
            i = text.indexOf(close, open) + close.size();
        } else if (c == '"' || c == '\'' || c == '`') {
            qsizetype end = i + 1;
            while (end < text.size() && text.at(end) != c)
                end += text.at(end) == '\\' ? 2 : 1;
            out += text.mid(i, end + 1 - i);
            i = end + 1;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

// A literal's text as the language reads it.
static QString unescaped(const QString &literal)
{
    QString out;
    for (qsizetype i = 0; i < literal.size(); ++i) {
        QChar c = literal.at(i);
        if (c == '\\' && i + 1 < literal.size()) {
            c = literal.at(++i);
            c = c == 'n' ? QChar('\n') : c == 't' ? QChar('\t') : c;
        }
        out += c;
    }
    return out;
}

// Every text Folio's sources hand to qsTr(), tr() or QT_TR_NOOP(), and
// whether any call also passes it a count (its third argument). C++'s
// adjacent literals are one text. A call whose text isn't a literal can't
// be in a catalog, and is reported in `problems`.
static QMap<QString, bool> translatables(const QString &folder, QStringList *problems)
{
    static const QRegularExpression call(R"(\b(qsTr|tr|QT_TR_NOOP)\s*\()");
    static const QRegularExpression literal(R"(^\s*(["'])((?:\\.|(?!\1).)*)\1)",
                                            QRegularExpression::DotMatchesEverythingOption);
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const bool cpp = info.suffix() == "cpp" || info.suffix() == "h";
        const QString code = withoutComments(QString::fromUtf8(file.readAll()), cpp);
        for (auto calls = call.globalMatch(code); calls.hasNext();) {
            const auto match = calls.next();
            qsizetype at = match.capturedEnd();
            QString text;
            bool isLiteral = false;
            for (auto part = literal.match(code.mid(at)); part.hasMatch(); part = literal.match(code.mid(at))) {
                text += unescaped(part.captured(2));
                at += part.capturedEnd();
                isLiteral = true;
                if (!cpp)
                    break;
            }
            if (!isLiteral) {
                *problems << info.fileName() + ": not a literal: " + code.mid(match.capturedStart(), 60);
                continue;
            }
            // The arguments after the text, up to the call's closing parenthesis.
            int depth = 0, commas = 0;
            for (; at < code.size(); ++at) {
                const QChar c = code.at(at);
                if (c == '"' || c == '\'') {
                    for (++at; at < code.size() && code.at(at) != c; at += code.at(at) == '\\' ? 2 : 1) { }
                } else if (c == '(' || c == '[' || c == '{') {
                    ++depth;
                } else if (c == ')' || c == ']' || c == '}') {
                    if (depth-- == 0)
                        break;
                } else if (c == ',' && depth == 0) {
                    ++commas;
                }
            }
            found[text] = found.value(text) || commas >= 2;
        }
    }
    return found;
}

static QJsonObject readCatalog(const QString &path, QStringList *problems)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *problems << path + ": can't be read";
        return {};
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (!document.isObject())
        *problems << path + ": not a JSON object: " + error.errorString();
    return document.object();
}

// The placeholders in a text, in order: %1 to %9, and the count (%n, %Ln).
static QStringList placeholders(const QString &text)
{
    static const QRegularExpression placeholder("%L?[1-9n]");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// What's wrong with the translations in `folder`, measured against its
// en.json: an unknown language, empty or broken translations, and plural
// forms that don't fit the language's rule. A string a catalog lacks, or
// one en.json no longer has, is work for the translation sync
// (scripts/i18n-sync.py), not a problem: the app shows the English
// meanwhile, so a change to the English never waits on 49 languages.
static QStringList catalogProblems(const QString &folder)
{
    const QStringList &codes = omarchyLanguageCodes();
    QStringList problems;
    const QJsonObject english = readCatalog(folder + "/en.json", &problems);
    for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
        const QString code = file.completeBaseName();
        if (code == "en")
            continue;
        if (!codes.contains(code)) {
            problems << file.fileName() + ": not one of Omarchy's language codes";
            continue;
        }
        const QJsonObject catalog = readCatalog(file.filePath(), &problems);

        // The categories the language's rule reaches, and "other" always.
        QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
        for (long long n = 0; n <= 1000; ++n)
            categories << Translator::pluralCategory(code, n);

        for (auto it = english.begin(); it != english.end(); ++it) {
            const QJsonValue translated = catalog.value(it.key());
            const QString where = code + ": " + it.key() + ": ";
            if (translated.isUndefined())
                continue;
            if (it.value().isString()) {
                if (!translated.isString() || translated.toString().trimmed().isEmpty())
                    problems << where + "needs a translation";
                else if (placeholders(translated.toString()) != placeholders(it.key()))
                    problems << where + "has other placeholders than the English";
                continue;
            }
            const QJsonObject forms = translated.toObject();
            const QStringList given = forms.keys();
            if (!translated.isObject() || QSet<QString>(given.begin(), given.end()) != categories) {
                QStringList wanted(categories.begin(), categories.end());
                wanted.sort();
                problems << where + "needs exactly the plural forms " + wanted.join(", ");
                continue;
            }
            // Every form says every placeholder; one that isn't "other" may
            // say the number in words instead of the count.
            const QStringList all = placeholders(it.value().toObject().value("other").toString());
            const QSet<QString> needed(all.begin(), all.end());
            QSet<QString> fixed = needed;
            fixed.remove("%n");
            fixed.remove("%Ln");
            for (auto form = forms.begin(); form != forms.end(); ++form) {
                const QStringList has = placeholders(form.value().toString());
                const QSet<QString> present(has.begin(), has.end());
                if (!form.value().isString() || form.value().toString().trimmed().isEmpty())
                    problems << where + form.key() + " needs a translation";
                else if (!(form.key() == "other" ? present == needed : present.contains(fixed) && needed.contains(present)))
                    problems << where + form.key() + " has other placeholders than the English";
            }
        }
    }
    return problems;
}

class I18nTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void translatorFallsBackToEnglish()
    {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Open").isNull());
    }

    void translatorPicksPluralForms()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        write(dir.path() + "/ru.json", R"({"%Ln items": {"one": "%Ln элемент", "few": "%Ln элемента", "many": "%Ln элементов", "other": "%Ln элемента"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%Ln items", nullptr, 21), QString("%Ln элемент"));
        QCOMPARE(translator.translate("Main", "%Ln items", nullptr, 25), QString("%Ln элементов"));
    }

    void translatorCountsEnglishFormsTheEnglishWay()
    {
        // A string no catalog has translated yet falls back to English, and
        // its English forms follow English's rule, not the language's:
        // Russian's "one" for 21 and Japanese's lone "other" would read
        // "21 item" and "1 items".
        QTemporaryDir dir;
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        write(dir.path() + "/language", "ru\n");
        Translator russian(dir.path() + "/language", dir.path());
        QCOMPARE(russian.translate("Main", "%Ln items", nullptr, 21), QString("%Ln items"));
        write(dir.path() + "/language", "ja\n");
        Translator japanese(dir.path() + "/language", dir.path());
        QCOMPARE(japanese.translate("Main", "%Ln items", nullptr, 1), QString("%Ln item"));
    }

    void translatorWritesCountsInTheLanguagesDigits()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "fa\n");
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCoreApplication::installTranslator(&translator);
        const QString text = QCoreApplication::translate("Main", "%Ln items", nullptr, 1200);
        QCoreApplication::removeTranslator(&translator);
        QCOMPARE(text, QString("۱۲۰۰ items"));
    }

    void formatLeavesUnitsAndSeparatorsToTheLanguage()
    {
        // A size is one string with its number, and a file's summary keeps
        // the separator in the catalog, as a folder's already does.
        QTemporaryDir dir;
        write(dir.path() + "/language", "fr\n");
        write(dir.path() + "/fr.json", R"({"%1 · %2": "%1 ・ %2", "%1 KB": "%1\u00a0Ko"})");
        Translator translator(dir.path() + "/language", dir.path());
        QCoreApplication::installTranslator(&translator);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                          "QtObject { property string summary: Format.summary({ path: \"/x\", size: 1500 }, \"Texte\") }",
                          QUrl::fromLocalFile(QFINDTESTDATA("../src/Format.js")));
        std::unique_ptr<QObject> object(component.create());
        QCoreApplication::removeTranslator(&translator);
        QVERIFY2(object, qPrintable(component.errorString()));
        QCOMPARE(object->property("summary").toString(), QString("Texte ・ 1,5\u00a0Ko"));
    }

    void formatStampHandlesInvalidDatesAndLocales()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import "Format.js" as Format
            QtObject {
                property var invalidQtDate
                readonly property var sample: new Date(2025, 0, 15, 14, 30)
                readonly property var today: new Date()
                readonly property string fromNull: Format.stamp(null, "en_US")
                readonly property string fromUndefined: Format.stamp(undefined, "en_US")
                readonly property string fromInvalid: Format.stamp(new Date(NaN), "en_US")
                readonly property string fromEmpty: Format.stamp("", "en_US")
                readonly property string fromInvalidQtDate: Format.stamp(invalidQtDate, "en_US")
                readonly property string usStamp: Format.stamp(sample, "en_US")
                readonly property string usWhen: Format.when(sample, "en_US")
                readonly property string deStamp: Format.stamp(sample, "de_DE")
                readonly property string todayStamp: Format.stamp(today, "en_US")
                readonly property string todayWhen: Format.when(today, "en_US")
            }
        )", QUrl::fromLocalFile(QFINDTESTDATA("../src/Format.js")));
        std::unique_ptr<QObject> object(component.createWithInitialProperties({{"invalidQtDate", QDateTime()}}));
        QVERIFY2(object, qPrintable(component.errorString()));

        QCOMPARE(object->property("fromNull").toString(), QString());
        QCOMPARE(object->property("fromUndefined").toString(), QString());
        QCOMPARE(object->property("fromInvalid").toString(), QString());
        QCOMPARE(object->property("fromEmpty").toString(), QString());
        QCOMPARE(object->property("fromInvalidQtDate").toString(), QString());

        const auto spaced = [](QString text) {
            return text.replace(QChar(0x00a0), QChar(' ')).replace(QChar(0x202f), QChar(' '));
        };
        const QDateTime sample(QDate(2025, 1, 15), QTime(14, 30));
        const QString expectedUs = spaced(QLocale(QStringLiteral("en_US")).toString(sample, QLocale::ShortFormat));
        const QString expectedDe = spaced(QLocale(QStringLiteral("de_DE")).toString(sample, QLocale::ShortFormat));

        const QString usStamp = object->property("usStamp").toString();
        const QString usWhen = object->property("usWhen").toString();
        QCOMPARE(usStamp, expectedUs);
        QVERIFY(!usStamp.contains(QChar(0x00a0)) && !usStamp.contains(QChar(0x202f)));
        QVERIFY(usStamp.size() > usWhen.size());
        QCOMPARE(object->property("deStamp").toString(), expectedDe);

        // Today's stamp includes both date and time, whereas compact `when` shows only the time.
        const QString todayStamp = object->property("todayStamp").toString();
        const QString todayWhen = object->property("todayWhen").toString();
        QVERIFY(!todayStamp.isEmpty());
        QVERIFY(todayStamp.size() > todayWhen.size());
        QVERIFY(todayStamp.contains(todayWhen));
    }

    void englishCatalogMatchesTheSources()
    {
        // en.json is the source translators work from: every text the
        // sources translate is in it, as itself or (when a count is
        // passed) as its English plural forms, and nothing else is.
        QStringList problems;
        const QMap<QString, bool> used = translatables(sourceFolder(), &problems);
        QVERIFY(used.size() > 100);
        QVERIFY(used.value("%Ln items"));
        const QJsonObject english = readCatalog(sourceFolder() + "/i18n/en.json", &problems);
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne()
    {
        const QStringList problems = catalogProblems(sourceFolder() + "/i18n");
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void bundledPluginsCatalogTheirText()
    {
        // Each plugin that comes with Folio has an en.json for translators
        // to work from: its manifest's text is in it, everything in it shows
        // somewhere in the plugin (a script's printf writes %1 as %%1), and
        // its other catalogs match it, as Folio's own do.
        QStringList problems;
        for (const QString &id : QDir(bundled()).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString dir = bundled() + "/" + id;
            const QJsonObject english = readCatalog(dir + "/i18n/en.json", &problems);
            QString files;
            for (const QFileInfo &info : QDir(dir).entryInfoList(QDir::Files)) {
                QFile file(info.filePath());
                if (file.open(QIODevice::ReadOnly))
                    files += QString::fromUtf8(file.readAll()).replace("%%", "%").replace("'\\''", "'");
            }
            const QJsonObject manifest = readCatalog(dir + "/manifest.json", &problems);
            const QJsonObject view = manifest.value("view").toObject();
            QStringList shown{manifest.value("section").toObject().value("title").toString(),
                              view.value("title").toString(), view.value("label").toString(),
                              view.value("empty").toString()};
            for (const QJsonValue &action : manifest.value("actions").toArray()) {
                const QJsonObject obj = action.toObject();
                shown << obj.value("label").toString() << obj.value("busy").toString();
                for (const QJsonValue &target : obj.value("targets").toArray())
                    shown << target.toObject().value("name").toString();
            }
            for (const QString &text : std::as_const(shown))
                if (!text.isEmpty() && !english.contains(text))
                    problems << id + ": missing from en.json: " + text;
            for (auto it = english.begin(); it != english.end(); ++it) {
                if (it.value().toString() != it.key())
                    problems << id + ": should be itself: " + it.key();
                if (!files.contains(it.key()))
                    problems << id + ": in en.json but the plugin never shows it: " + it.key();
            }
            problems << catalogProblems(dir + "/i18n");
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogChecksCatchBrokenTranslations()
    {
        QTemporaryDir dir;
        write(dir.filePath("en.json"), R"({"Open": "Open", "Open %1": "Open %1",
                                          "%Ln items": {"one": "%Ln item", "other": "%Ln items"},
                                          "%Ln items in %1": {"one": "%Ln item in %1", "other": "%Ln items in %1"}})");
        // Polish needs one, few, many and other; a form may say "one" in
        // words, but not drop the folder.
        write(dir.filePath("pl.json"), R"({"Open": "Otwórz", "Open %1": "Otwórz",
                                          "%Ln items": {"one": "jeden element", "few": "%Ln elementy", "other": "%Ln elementu"},
                                          "%Ln items in %1": {"one": "jeden element", "few": "%Ln elementy w %1",
                                                              "many": "%Ln elementów w %1", "other": "%Ln elementu w %1"}})");
        write(dir.filePath("da.json"), R"({"Open": "Åbn", "Open %1": "Åbn %1",
                                          "%Ln items": {"one": "ét element", "other": "%Ln elementer"},
                                          "%Ln items in %1": {"one": "%Ln element i %1", "other": "%Ln elementer i %1"}})");
        // German hasn't caught up yet: one string still to translate and
        // one the English has since dropped.
        write(dir.filePath("de.json"), R"({"Open": "Öffnen", "Opened": "Geöffnet"})");
        write(dir.filePath("fr.json"), R"({"Open": "   "})");
        write(dir.filePath("xx.json"), "{}");
        QStringList problems = catalogProblems(dir.path());
        problems.sort();
        QCOMPARE(problems, QStringList({"fr: Open: needs a translation",
                                        "pl: %Ln items in %1: one has other placeholders than the English",
                                        "pl: %Ln items: needs exactly the plural forms few, many, one, other",
                                        "pl: Open %1: has other placeholders than the English",
                                        "xx.json: not one of Omarchy's language codes"}));
    }

    void everyCatalogIsCompiledIn()
    {
        QVERIFY2(QFile::exists(":/omarchy.svg"), ":/omarchy.svg not compiled in");
        QStringList left;
        for (const QString &name : QDir(sourceFolder() + "/i18n").entryList({"*.json"}, QDir::Files))
            if (!QFile::exists(":/i18n/" + name))
                left << name;
        QStringList expected = omarchyLanguageCodes();
        expected.prepend(QStringLiteral("en"));
        for (const QString &code : std::as_const(expected))
            if (!QFile::exists(":/i18n/" + code + ".json"))
                left << code + ".json";
        left.removeDuplicates();
        QVERIFY2(left.isEmpty(), qPrintable("not compiled into :/i18n/: " + left.join(", ")));
    }

    void syncScriptMatchesCompiledCatalogsAndPluralRules()
    {
        const QString python = QStandardPaths::findExecutable("python3");
        if (python.isEmpty())
            QSKIP("python3 not installed");

        const QString scriptPath = QFileInfo(sourceFolder() + "/../scripts/i18n-sync.py").absoluteFilePath();
        QVERIFY2(QFile::exists(scriptPath), qPrintable(scriptPath));

        QProcess proc;
        proc.start(python, {
            "-c",
            "import importlib.util, json, sys; "
            "spec = importlib.util.spec_from_file_location('i18n_sync', sys.argv[1]); "
            "mod = importlib.util.module_from_spec(spec); "
            "spec.loader.exec_module(mod); "
            "print(json.dumps({"
            "  'languages': sorted(mod.LANGUAGES.keys()),"
            "  'plural_keys': sorted(mod.PLURALS.keys()),"
            "  'plurals': {k: sorted(mod.PLURALS.get(k, ['one', 'other'])) for k in mod.LANGUAGES}"
            "}))",
            scriptPath,
        });
        QVERIFY(proc.waitForFinished(10000));
        QVERIFY2(proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
                 qPrintable(QString::fromUtf8(proc.readAllStandardError())));

        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput(), &err);
        QVERIFY2(doc.isObject(), qPrintable(err.errorString()));
        const QJsonObject obj = doc.object();

        QStringList pyLanguages;
        for (const QJsonValue &v : obj.value("languages").toArray())
            pyLanguages << v.toString();

        QStringList compiled;
        for (const QString &name : QDir(":/i18n").entryList({"*.json"}, QDir::Files)) {
            const QString code = name.chopped(5);
            if (code != "en")
                compiled << code;
        }
        compiled.sort();

        QStringList cppCodes = omarchyLanguageCodes();
        cppCodes.sort();

        QCOMPARE(pyLanguages, compiled);
        QCOMPARE(pyLanguages, cppCodes);

        // Every key in PLURALS must be a known language in LANGUAGES.
        const QSet<QString> langSet(pyLanguages.begin(), pyLanguages.end());
        for (const QJsonValue &v : obj.value("plural_keys").toArray())
            QVERIFY2(langSet.contains(v.toString()),
                     qPrintable("PLURALS has unknown language: " + v.toString()));

        // Every language's plural categories in scripts/i18n-sync.py must match
        // Translator::pluralCategory(code, n).
        const QJsonObject pyPlurals = obj.value("plurals").toObject();
        for (const QString &code : std::as_const(pyLanguages)) {
            QSet<QString> cppCategories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                cppCategories << Translator::pluralCategory(code, n);
            QStringList cppSorted(cppCategories.begin(), cppCategories.end());
            cppSorted.sort();

            QStringList pySorted;
            for (const QJsonValue &v : pyPlurals.value(code).toArray())
                pySorted << v.toString();

            QVERIFY2(pySorted == cppSorted,
                     qPrintable(QString("%1: Python PLURALS [%2] != C++ Translator::pluralCategory [%3]")
                                    .arg(code, pySorted.join(", "), cppSorted.join(", "))));
        }
    }

    void translatorTakesDatesFromAnExplicitTimeLocale()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "en\n");
        const auto allGuard = envGuard("LC_ALL", QByteArray(""));
        const auto timeGuard = envGuard("LC_TIME", QByteArray(""));
        const auto dates = [&](const char *lcAll, const char *lcTime) {
            qputenv("LC_ALL", lcAll);
            qputenv("LC_TIME", lcTime);
            return Translator(dir.path() + "/language", dir.path()).dateLocale();
        };
        // Without either, dates follow the language.
        const QString language = dates("", "");
        QCOMPARE(language, QLocale().bcp47Name());
        // LC_TIME sets them apart from it (#72), LC_ALL over that, and a script is kept.
        QCOMPARE(dates("", "pt_PT.UTF-8"), QLocale("pt_PT").bcp47Name());
        QCOMPARE(dates("de_DE.UTF-8", "pt_PT.UTF-8"), QLocale("de_DE").bcp47Name());
        QCOMPARE(QLocale(dates("", "sr_Latn_RS")).script(), QLocale::LatinScript);
        QCOMPARE(dates("", "C.UTF-8"), QString("C"));
        // One Qt doesn't know is no override, and LC_ALL still comes first.
        QCOMPARE(dates("not_a_locale", "pt_PT.UTF-8"), language);
        // Numbers still follow the language.
        QCOMPARE(QLocale().toString(1.5, 'f', 1), QString("1.5"));
    }

    void translatorLeavesNumbersUngrouped()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "de\n");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(QLocale().toString(12345), QString("12345"));
        QCOMPARE(QLocale().toString(1.5, 'f', 1), QString("1,5"));
    }

    void translatorWatchesMissingParentDirectoryOnFreshInstall()
    {
        QTemporaryDir dir;
        write(dir.filePath("da.json"), R"({"Open": "Åbn"})");

        // Fresh install: neither .config nor .config/omarchy exists at startup.
        const QString omarchyDir = dir.filePath("home/.config/omarchy");
        const QString languageFile = omarchyDir + "/language";
        Translator translator(languageFile, dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Open").isNull());

        QSignalSpy changed(&translator, &Translator::changed);
        // Create ancestor dirs in stages so the watcher has to advance down the tree.
        QVERIFY(QDir().mkpath(dir.filePath("home/.config")));
        QTest::qWait(150);
        QVERIFY(QDir().mkpath(omarchyDir));
        write(languageFile, "da\n");
        QTRY_COMPARE(translator.language(), QString("da"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Åbn"));
        QVERIFY(changed.count() >= 1);

        // Subsequent updates continue to reload live.
        write(languageFile, "en\n");
        QTRY_COMPARE(translator.language(), QString("en"));
    }
};

QTEST_MAIN(I18nTests)
#include "test_i18n.moc"
