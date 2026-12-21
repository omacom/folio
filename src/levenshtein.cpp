#include "levenshtein.h"

#include <algorithm>
#include <vector>

// Sellers' dynamic program for approximate substring matching: the first
// row is zero, so a match may start at any position of `text`, and the answer
// is the smallest value in the last row. Two rows are enough, and case is
// folded once up front rather than per comparison.
int levenshtein::substringDistance(const QString &pattern, const QString &text, int cap)
{
    const QString p = pattern.toCaseFolded();
    const QString t = text.toCaseFolded();
    const int n = static_cast<int>(p.size());
    const int m = static_cast<int>(t.size());
    if (n == 0)
        return 0;
    if (m == 0)
        return cap >= 0 && n > cap ? cap + 1 : n;

    std::vector<int> prev(m + 1, 0), cur(m + 1, 0);
    for (int i = 1; i <= n; ++i) {
        cur[0] = i;
        for (int j = 1; j <= m; ++j) {
            const int cost = p[i - 1] == t[j - 1] ? 0 : 1;
            cur[j] = std::min({prev[j - 1] + cost, cur[j - 1] + 1, prev[j] + 1});
        }
        prev.swap(cur);
    }
    const int best = *std::min_element(prev.begin(), prev.end());
    return cap >= 0 && best > cap ? cap + 1 : best;
}

bool levenshtein::matches(const QString &pattern, const QString &text)
{
    const int allowed = static_cast<int>(pattern.size() / 3);
    // A substring can be no longer than `text`, so a pattern this much
    // longer can never come within the budget; skip the dynamic program.
    if (pattern.size() > text.size() + allowed)
        return false;
    return substringDistance(pattern, text, allowed) <= allowed;
}
