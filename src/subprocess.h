#pragma once

#include <QProcess>
#include <functional>

namespace Subprocess {
bool run(QProcess &process, const QString &program, const QStringList &args, int patience,
         const std::function<bool()> &stop = {});
}
