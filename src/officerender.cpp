#include "officerender.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <memory>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace {
const QSet<QString> &sheetExtensions() {
    static const QSet<QString> set{"xls", "xlsx", "xlsm", "xlsb", "xlt", "xltx", "ods", "ots", "fods"};
    return set;
}
const QSet<QString> &otherExtensions() {
    static const QSet<QString> set{"doc", "docx", "docm", "dot", "dotx", "rtf", "odt", "ott", "fodt",
                                   "ppt", "pptx", "pptm", "pps", "ppsx", "pot", "potx", "odp", "otp", "fodp"};
    return set;
}
}

OfficeRender::OfficeRender(QObject *parent) : QObject(parent) {}

OfficeRender::~OfficeRender() { cancel(); }

bool OfficeRender::isSheet(const QString &mime, const QString &extension) {
    return mime.contains("spreadsheet") || mime == "application/vnd.ms-excel"
        || mime.startsWith("application/vnd.ms-excel.") || sheetExtensions().contains(extension.toLower());
}

bool OfficeRender::handles(const QString &mime, const QString &extension) {
    if (isSheet(mime, extension))
        return true;
    return mime == "application/msword" || mime == "application/rtf" || mime == "text/rtf"
        || mime == "application/vnd.ms-powerpoint" || mime.startsWith("application/vnd.ms-word")
        || mime.startsWith("application/vnd.ms-powerpoint")
        || mime.startsWith("application/vnd.openxmlformats-officedocument.")
        || mime.startsWith("application/vnd.oasis.opendocument.text")
        || mime.startsWith("application/vnd.oasis.opendocument.presentation")
        || otherExtensions().contains(extension.toLower());
}

QString OfficeRender::cacheDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/folio/previews";
}

QString OfficeRender::cachePath(const QString &path) {
    const QFileInfo info(path);
    const QByteArray key = info.absoluteFilePath().toUtf8() + '\n' + QByteArray::number(info.size()) + '\n'
                         + QByteArray::number(info.lastModified().toMSecsSinceEpoch());
    return cacheDir() + '/' + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha1).toHex())
         + ".pdf";
}

QString OfficeRender::cached(const QString &path) {
    const QString pdf = cachePath(path);
    return QFileInfo(pdf).size() > 0 ? pdf : QString();
}

void OfficeRender::trim(qint64 limit, const QString &keep) {
    QFileInfoList files = QDir(cacheDir()).entryInfoList({"*.pdf"}, QDir::Files, QDir::Time); // newest first
    qint64 total = 0;
    for (const QFileInfo &file : files) {
        total += file.size();
        // The one just made is about to be shown, however big it is.
        if (total > limit && file.absoluteFilePath() != keep)
            QFile::remove(file.absoluteFilePath());
    }
}

// LibreOffice itself rather than the script that starts it, where it's found
// beside it: the script leaves soffice.bin running as a grandchild.
static QString converter() {
    const QString soffice = QStandardPaths::findExecutable("soffice");
    if (soffice.isEmpty())
        return {};
    const QString binary = QFileInfo(QFileInfo(soffice).canonicalFilePath()).absolutePath() + "/soffice.bin";
    return QFileInfo(binary).isExecutable() ? binary : soffice;
}

// The conversion and whatever it started: it runs as a process group of its own.
static void stop(QProcess *process) {
    const qint64 pid = process->processId();
    if (pid > 0)
        ::kill(-pid_t(pid), SIGKILL);
    process->kill();
}

void OfficeRender::cancel() {
    if (m_process) {
        m_process->disconnect(this);
        QProcess *process = m_process;
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        stop(process);
        m_process = nullptr;
    }
    m_path.clear();
}

void OfficeRender::render(const QString &path, const QString &mime, const QString &extension, int attempt) {
    cancel();
    m_path = path;

    const QString soffice = converter();
    if (soffice.isEmpty()) {
        m_path.clear();
        emit done(path, {}, tr("Previewing documents needs LibreOffice."));
        return;
    }

    // A document's pages are as private as the document: the cache is its owner's alone.
    const QString folio = QFileInfo(cacheDir()).absolutePath();
    QDir().mkpath(cacheDir());
    QFile::setPermissions(folio, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QFile::setPermissions(cacheDir(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    // The file as it is now: saved again while it converts, the PDF is of the old one.
    const QString target = cachePath(path);
    // Its own LibreOffice profile, so a LibreOffice the owner has open is neither waited on nor disturbed.
    const QString profile = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
                          + "/folio/libreoffice";
    auto out = std::make_shared<QTemporaryDir>(cacheDir() + "/render-XXXXXX");
    if (!out->isValid()) {
        m_path.clear();
        emit done(path, {}, tr("Couldn't make a preview of this document."));
        return;
    }

    // A spreadsheet goes one sheet to a page, each sheet named in the outline, so the viewer can offer them as tabs.
    const QString filter = isSheet(mime, extension)
        ? QStringLiteral("pdf:calc_pdf_Export:{\"SinglePageSheets\":{\"type\":\"boolean\",\"value\":\"true\"},"
                         "\"ExportBookmarks\":{\"type\":\"boolean\",\"value\":\"true\"}}")
        : QStringLiteral("pdf");

    auto *process = new QProcess(this);
    m_process = process;
    const QStringList arguments{"-env:UserInstallation=" + QUrl::fromLocalFile(profile).toString(), "--headless",
                                "--norestore", "--nolockcheck", "--convert-to", filter, "--outdir", out->path(), path};
    // The preview is closed by ending its process, which runs no cleanup, so
    // the kernel is asked to end the conversion with it. LibreOffice itself is
    // simply killed. The script that starts it would die alone and leave it
    // running, so a shell stands over the script and takes the whole group
    // down when it's told the preview is gone.
    const bool direct = QFileInfo(soffice).fileName() == "soffice.bin";
    if (direct) {
        process->setProgram(soffice);
        process->setArguments(arguments);
    } else {
        process->setProgram("/bin/sh");
        process->setArguments(QStringList{"-c", "trap 'kill -KILL 0' TERM; \"$@\" & wait $!", "sh", soffice} + arguments);
    }
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    process->setChildProcessModifier([direct] {
        ::setpgid(0, 0);
        ::prctl(PR_SET_PDEATHSIG, direct ? SIGKILL : SIGTERM);
    });

    const auto finish = [this, process, out, path, mime, extension, target, attempt](bool ok) {
        if (process != m_process)
            return;
        m_process = nullptr;
        m_path.clear();
        process->deleteLater();
        // Saved while it was converted: what was made may be of either
        // version, so it's made again, a couple of times at most.
        if (ok && cachePath(path) != target) {
            if (attempt < 2) {
                render(path, mime, extension, attempt + 1);
                return;
            }
            ok = false;
        }
        QString pdf;
        if (ok) {
            const QFileInfoList made = QDir(out->path()).entryInfoList({"*.pdf"}, QDir::Files);
            if (!made.isEmpty() && made.first().size() > 0) {
                pdf = target;
                QFile::remove(pdf);
                if (QFile::rename(made.first().absoluteFilePath(), pdf))
                    QFile::setPermissions(pdf, QFile::ReadOwner | QFile::WriteOwner);
                else
                    pdf.clear();
            }
        }
        if (pdf.isEmpty()) {
            emit done(path, {}, tr("Couldn't make a preview of this document."));
            return;
        }
        trim(500ll * 1024 * 1024, pdf);
        emit done(path, pdf, {});
    };
    connect(process, &QProcess::finished, this,
            [finish](int code, QProcess::ExitStatus status) { finish(status == QProcess::NormalExit && code == 0); });
    connect(process, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish(false);
    });
    // A document LibreOffice can't get through is given up on.
    QTimer::singleShot(90 * 1000, process, [process] { stop(process); });
    process->start();
}
