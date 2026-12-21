#ifndef SIMILARITY_H
#define SIMILARITY_H

#include <QString>

// Similarity scoring for typo-tolerant name matching. Short words use
// Damerau-Levenshtein/OSA edit distance; longer words use trigram cosine
// similarity. Both ignore case, and edit distance is measured against the
// best substring of the name so extensions and prefixes do not matter.
namespace similarity {

// Smallest OSA edit distance between `pattern` and any substring of `text`
// (the empty substring included), counting a transposition as one edit.
// When `cap` is not negative and the best distance is greater than it,
// returns `cap + 1` instead.
int osaDistance(const QString &pattern, const QString &text, int cap = -1);

// Cosine similarity between the trigram sets of two case-folded strings.
// Returns 0 when either string has fewer than three characters.
double trigramCosine(const QString &a, const QString &b);

// Fallback score for a plain-word `pattern` against a `name`: higher is
// better, -1 when the name is outside the match threshold. Words up to
// seven characters use OSA with a third-of-length edit budget; longer
// words use trigram cosine with a 0.4 threshold.
double score(const QString &pattern, const QString &name);

} // namespace similarity

#endif // SIMILARITY_H
