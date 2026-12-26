#include "test_helpers.h"

#include "spellcheck.h"

class SpellCheckTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void realDictionaryFlagsMisses()
    {
        // Isolate from the user's real custom dictionary.
        QTemporaryDir dir;
        const auto guard = envGuard("FOLIO_CUSTOM_DICTIONARY", dir.filePath("empty-dict.txt"));
        SpellCheck spell;
        QVERIFY2(spell.available(), "hunspell-en_US dictionary is required for spell check tests");
        const QVariantList misses = spell.check("beechh photos");
        QCOMPARE(misses.size(), 1);
        QCOMPARE(misses.first().toMap().value(QStringLiteral("word")).toString(), QStringLiteral("beechh"));
    }

    void fileTypesAreNotFlagged()
    {
        // Isolate from the user's real custom dictionary.
        QTemporaryDir dir;
        const auto guard = envGuard("FOLIO_CUSTOM_DICTIONARY", dir.filePath("empty-dict.txt"));
        SpellCheck spell;
        QVERIFY(spell.available());
        // Common extensions after a dot are whitelisted, not typos.
        QCOMPARE(spell.check("beach.jpg").size(), 0);
        QCOMPARE(spell.check("beach.png").size(), 0);
        QCOMPARE(spell.check("beach.pdf").size(), 0);
        // Extensions with digits are whitelisted too.
        QCOMPARE(spell.check("beach.mp4").size(), 0);
        QCOMPARE(spell.check("beach.7z").size(), 0);
        QCOMPARE(spell.check("beach.ps1xml").size(), 0);
        // An extension outside the whitelist is still checked.
        const QVariantList misses = spell.check("beach.xyz");
        QCOMPARE(misses.size(), 1);
        QCOMPARE(misses.first().toMap().value(QStringLiteral("word")).toString(), QStringLiteral("xyz"));
    }

    void customDictionaryAcceptsWords()
    {
        QTemporaryDir dir;
        const QString custom = dir.filePath("custom-dictionary.txt");
        QFile file(custom);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write("beechh\n");
        file.close();
        const auto guard = envGuard("FOLIO_CUSTOM_DICTIONARY", custom);
        SpellCheck spell;
        QVERIFY(spell.available());
        QCOMPARE(spell.check("beechh").size(), 0);
    }
};

QTEST_MAIN(SpellCheckTests)
#include "test_spellcheck.moc"
