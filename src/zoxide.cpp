#include "zoxide.h"
#include "backend.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <optional>

// Unset, zoxide is looked for on PATH; the tests set it.
static std::optional<QString> s_program;

Zoxide::Zoxide(QObject *parent) : QObject(parent) {}

Zoxide::~Zoxide() {
    // Lookups still running (or still being ended) are of no use to anyone
    // now, and a QProcess must be done before it goes.
    for (QProcess *process : findChildren<QProcess *>()) {
        process->disconnect(this);
        process->kill();
        process->waitForFinished(1000);
    }
}

QString Zoxide::program() {
    if (s_program)
        return *s_program;
    return QStandardPaths::findExecutable(QStringLiteral("zoxide"));
}

void Zoxide::setProgram(const QString &program) { s_program = program; }

void Zoxide::resetProgram() { s_program.reset(); }

bool Zoxide::looksLikePath(const QString &text) {
    const QString t = text.trimmed();
    return t.startsWith('/') || t.startsWith('~') || t.contains(QStringLiteral("://"))
        || t.startsWith(QStringLiteral("file:"));
}

QVariantMap Zoxide::match(const QString &path, const QString &home) {
    QString name = QFileInfo(path).fileName();
    QString typed = path;
    if (path == home) {
        name = typed = QStringLiteral("~");
    } else if (path.startsWith(home + '/')) {
        typed = '~' + path.mid(home.size());
    } else if (path == QStringLiteral("/")) {
        name = path;
    }
    return {{QStringLiteral("path"), path}, {QStringLiteral("name"), name}, {QStringLiteral("typed"), typed},
            {QStringLiteral("folder"), QFileInfo(path).isDir()}};
}

void Zoxide::setMatches(const QVariantList &matches, const QString &text) {
    if (matches == m_matches && text == m_text)
        return;
    m_matches = matches;
    m_text = text;
    emit matchesChanged();
}

void Zoxide::answer(const QVariantList &matches, const QString &text) {
    // The lookup is over, which is news even when it found what was there
    // already (the same text looked up again): `pending` changes.
    m_running = nullptr;
    m_matches = matches;
    m_text = text;
    emit matchesChanged();
}

void Zoxide::stop() {
    if (!m_running)
        return;
    // Ended, it goes once it's finished: a QProcess deleted while its
    // process still runs complains, and leaves it to linger.
    QProcess *process = m_running;
    m_running = nullptr;
    emit matchesChanged();
    process->disconnect(this);
    if (process->state() == QProcess::NotRunning) {
        process->deleteLater();
        return;
    }
    connect(process, &QProcess::finished, process, &QObject::deleteLater);
    process->kill();
}

void Zoxide::clear() {
    stop();
    setMatches({}, {});
}

void Zoxide::query(const QString &text, const QString &current, const QString &home) {
    // The matches shown stay until the new ones are known, so they don't
    // flicker away at every key.
    stop();
    if (looksLikePath(text)) {
        setMatches({}, text);
        return;
    }

    // What's typed may name a folder (or a file) from here, as the path bar
    // always took it; that comes before anything zoxide remembers.
    QVariantList found;
    QStringList seen{current};
    const QString typed = text.trimmed();
    if (!typed.isEmpty()) {
        const QString target = QDir::cleanPath(Backend::expandTyped(typed, home, current));
        const QFileInfo info(target);
        if (target != current && (info.exists() || info.isSymLink())) {
            found << match(target, home);
            seen << target;
        }
    }

    const QString zoxide = program();
    if (zoxide.isEmpty()) {
        setMatches(found, text);
        return;
    }
    QStringList args{QStringLiteral("query"), QStringLiteral("--list")};
    if (QFileInfo(current).isDir())
        args << QStringLiteral("--exclude") << current;
    args << QStringLiteral("--");
    args += typed.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);

    auto *process = new QProcess(this);
    m_running = process;
    emit matchesChanged();
    process->setProgram(zoxide);
    process->setArguments(args);
    // zoxide says nothing useful on its standard error when nothing
    // matches (and exits 1); it's left out of the window.
    process->setStandardErrorFile(QProcess::nullDevice());
    connect(process, &QProcess::finished, this, [this, process, found, seen, home, text]() mutable {
        const QStringList lines = QString::fromUtf8(process->readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
        for (const QString &line : lines) {
            if (found.size() >= Limit)
                break;
            const QString path = QDir::cleanPath(line);
            if (path.isEmpty() || seen.contains(path))
                continue;
            seen << path;
            found << match(path, home);
        }
        process->deleteLater();
        answer(found, text);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process, found, text](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        process->deleteLater();
        answer(found, text);
    });
    // The path bar waits for the answer to what's typed before ⏎ goes
    // anywhere, so a lookup that hangs mustn't hold it up for long.
    QTimer::singleShot(Timeout, process, [process] { process->kill(); });
    process->start();
}

void Zoxide::add(const QString &folder) {
    const QString zoxide = program();
    if (zoxide.isEmpty())
        return;
    QProcess::startDetached(zoxide, {QStringLiteral("add"), QStringLiteral("--"), folder});
}
