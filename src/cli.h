#pragma once

#include <QStringList>
// Headless commands for scripts and agents: folio list, info, thumbnail, trash, restore.
bool isCliCommand(const QString &word);
QString cliSummary();
int runCli(const QStringList &arguments);
