#include "similarity.h"

#include <QSet>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr qsizetype shortWordMax = 7;
constexpr double trigramThreshold = 0.4;

QSet<QString> trigrams(const QString &text)
{
    const QString folded = text.toCaseFolded();
    QSet<QString> out;
    for (qsizetype i = 0; i + 3 <= folded.size(); ++i)
        out.insert(folded.mid(i, 3));
    return out;
}

} // namespace

// Optimal string alignment: Levenshtein plus a transposition operation.
// The first row is zero, so a match may start at any position of `text`.
// Patterns using this are short, so the full matrix is cheaper than
// maintaining three rolling rows with a transposition look-behind.
int similarity::osaDistance(const QString &pattern, const QString &text, int cap)
{
    const QString p = pattern.toCaseFolded();
    const QString t = text.toCaseFolded();
    const int n = static_cast<int>(p.size());
    const int m = static_cast<int>(t.size());
    if (n == 0)
        return 0;
    if (m == 0)
        return cap >= 0 && n > cap ? cap + 1 : n;

    std::vector<std::vector<int>> d(n + 1, std::vector<int>(m + 1, 0));
    for (int i = 1; i <= n; ++i)
        d[i][0] = i;
    for (int i = 1; i <= n; ++i) {
        for (int j = 1; j <= m; ++j) {
            const int cost = p[i - 1] == t[j - 1] ? 0 : 1;
            int best = std::min({d[i - 1][j - 1] + cost, d[i][j - 1] + 1, d[i - 1][j] + 1});
            if (i > 1 && j > 1 && p[i - 1] == t[j - 2] && p[i - 2] == t[j - 1])
                best = std::min(best, d[i - 2][j - 2] + 1);
            d[i][j] = best;
        }
    }
    const int best = *std::min_element(d[n].begin(), d[n].end());
    return cap >= 0 && best > cap ? cap + 1 : best;
}

double similarity::trigramCosine(const QString &a, const QString &b)
{
    const QSet<QString> left = trigrams(a);
    const QSet<QString> right = trigrams(b);
    if (left.isEmpty() || right.isEmpty())
        return 0.0;
    qsizetype shared = 0;
    for (const QString &gram : left)
        if (right.contains(gram))
            ++shared;
    return shared / std::sqrt(static_cast<double>(left.size() * right.size()));
}

double similarity::score(const QString &pattern, const QString &name)
{
    const qsizetype n = pattern.size();
    if (n <= shortWordMax) {
        const int allowed = static_cast<int>(n / 3);
        if (allowed < 1)
            return -1.0;
        // A substring can be no longer than `name`, so a pattern this much
        // longer can never come within the budget.
        if (n > name.size() + allowed)
            return -1.0;
        const int distance = osaDistance(pattern, name, allowed);
        if (distance > allowed)
            return -1.0;
        return 1.0 / (1.0 + distance);
    }
    const double cosine = trigramCosine(pattern, name);
    return cosine >= trigramThreshold ? cosine : -1.0;
}
