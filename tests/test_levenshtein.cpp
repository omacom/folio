#include "test_helpers.h"

#include "levenshtein.h"

class LevenshteinTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void distancesAreAgainstTheBestSubstring()
    {
        QCOMPARE(levenshtein::substringDistance("beach", "beach-photo.jpg"), 0);
        QCOMPARE(levenshtein::substringDistance("BEECH", "beach.jpg"), 1);
        QCOMPARE(levenshtein::substringDistance("abcd", "abxd"), 1);
        QCOMPARE(levenshtein::substringDistance("abcd", "abd"), 1);
        QCOMPARE(levenshtein::substringDistance("abcd", "acd"), 1);
        QCOMPARE(levenshtein::substringDistance("abcd", "wxyz"), 4);
        QCOMPARE(levenshtein::substringDistance("", "anything"), 0);
        QCOMPARE(levenshtein::substringDistance("abc", ""), 3);
    }

    void aCapReportsOnlyWhenTheBudgetIsBlown()
    {
        QCOMPARE(levenshtein::substringDistance("abcd", "abxd", 1), 1);
        QCOMPARE(levenshtein::substringDistance("abcd", "wxyz", 1), 2);
        QCOMPARE(levenshtein::substringDistance("abc", "", 2), 3);
    }

    void aThirdOfTheLengthIsTheTypoBudget()
    {
        // Five letters allow one edit, wherever in the name it lands.
        QVERIFY(levenshtein::matches("beech", "beach.jpg"));
        QVERIFY(levenshtein::matches("BEECH", "Beaches/Beach.jpg"));
        QVERIFY(!levenshtein::matches("beech", "city.jpg"));
        QVERIFY(!levenshtein::matches("beech", "bixx.jpg"));
        // Under three letters there is no budget, but a plain substring
        // still matches.
        QVERIFY(levenshtein::matches("be", "beach.jpg"));
        QVERIFY(!levenshtein::matches("bx", "beach.jpg"));
        // Six letters allow two edits.
        QVERIFY(levenshtein::matches("beechh", "beach.jpg"));
    }
};

QTEST_MAIN(LevenshteinTests)
#include "test_levenshtein.moc"
