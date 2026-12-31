#include "test_helpers.h"

#include "similarity.h"

class SimilarityTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void osaCountsATranspositionAsOneEdit()
    {
        QCOMPARE(similarity::osaDistance("baech", "beach"), 1);
        QCOMPARE(similarity::osaDistance("baech", "beach-photo.jpg"), 1);
        QCOMPARE(similarity::osaDistance("beech", "beach.jpg"), 1);
        QCOMPARE(similarity::osaDistance("abcd", "abxd"), 1);
        QCOMPARE(similarity::osaDistance("abcd", "wxyz"), 4);
        QCOMPARE(similarity::osaDistance("abcd", "wxyz", 1), 2);
    }

    void trigramsRewardLongerOverlapNotShortTypos()
    {
        QVERIFY(similarity::trigramCosine("international", "interantional") > 0.6);
        // One substitution rewrites every trigram of a five-letter word;
        // that is why short words use OSA instead.
        QCOMPARE(similarity::trigramCosine("beech", "beach"), 0.0);
        QCOMPARE(similarity::trigramCosine("ab", "ab"), 0.0);
        QCOMPARE(similarity::trigramCosine("abc", "abc"), 1.0);
    }

    void scoresChooseTheModelByWordLength()
    {
        QVERIFY(similarity::score("baech", "beach.jpg") > 0.0);
        QVERIFY(similarity::score("beech", "beach.jpg") > 0.0);
        QCOMPARE(similarity::score("bx", "beach.jpg"), -1.0);
        QVERIFY(similarity::score("interantional", "international-report.txt") > 0.0);
        QCOMPARE(similarity::score("vacation", "vacashon.jpg"), -1.0);
    }
};

QTEST_MAIN(SimilarityTests)
#include "test_similarity.moc"
