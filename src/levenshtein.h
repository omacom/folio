#ifndef LEVENSHTEIN_H
#define LEVENSHTEIN_H

#include <QString>

// Typo-tolerant name matching for searches and filters. The distance is
// Levenshtein (insert, delete, substitute), computed against the best
// substring of the name, so a misspelling inside a longer file name still
// matches. Both directions ignore case.
namespace levenshtein {

// The smallest edit distance between `pattern` and any substring of `text`
// (the empty substring included), ignoring case. When `cap` is not negative
// and the best distance is greater than it, returns `cap + 1` instead.
int substringDistance(const QString &pattern, const QString &text, int cap = -1);

// Whether `pattern` matches `text` within its typo budget: a third of the
// pattern's length, so "beech" finds "beach.jpg" but "beechh" needs two
// edits against a six-letter query's budget of two. A pattern under three
// characters has no budget and matches only as a plain substring.
bool matches(const QString &pattern, const QString &text);

} // namespace levenshtein

#endif // LEVENSHTEIN_H
