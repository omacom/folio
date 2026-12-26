#pragma once

#include <QStringList>
#include <cstdio>

namespace RestoreCli {

inline constexpr const char *synopsis = "folio restore [--all | ITEM...]";

void printUsage(FILE *out);

// All top-level trashed item paths across `trashDirs` (`<dir>/files/*`).
QStringList listTrashedItems(const QStringList &trashDirs);

// Resolves a CLI item argument (a full/relative path inside a trash `files/`
// directory, a trash entry filename, or a `trash:///<name>` URI) against
// `trashDirs`. Returns empty and sets `error` when missing, invalid, or
// ambiguous across multiple trash directories.
QString resolveItem(const QString &spec, const QStringList &trashDirs, QString *error);

// Returns `trashedPaths` ordered by their `.trashinfo` original path depth
// ascending (parent directories before children), with deterministic tie-breaks.
QStringList sortParentBeforeChild(const QStringList &trashedPaths);

// Executes `folio restore` for the arguments following `"restore"`, writing
// restored paths to `out` and diagnostics to `err`. Uses `FileOps::trashDirs()`
// when `trashDirs` is empty. Returns 0 on success, 1 if any item failed, or 2
// on usage/option errors.
int run(const QStringList &args, FILE *out = stdout, FILE *err = stderr,
        const QStringList &trashDirs = {});

} // namespace RestoreCli
