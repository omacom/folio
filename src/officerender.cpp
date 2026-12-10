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

void OfficeRender::trim(qint64 limit) {
    QFileInfoList files = QDir(cacheDir()).entryInfoList({"*.pdf"}, QDir::Files, QDir::Time); // newest first
    qint64 total = 0;
    for (const QFileInfo &file : files) {
        total += file.size();
        if (total > limit)
            QFile::remove(file.absoluteFilePath());
    }
}

void OfficeRender::cancel() {
    if (m_process) {
        m_process->disconnect(this);
        m_process->kill();
        m_process->deleteLater();
        m_process = nullptr;
    }
    m_path.clear();
}

void OfficeRender::render(const QString &path, const QString &mime, const QString &extension) {
    cancel();
    m_path = path;

    const QString soffice = QStandardPaths::findExecutable("soffice");
    if (soffice.isEmpty()) {
        m_path.clear();
        emit done(path, {}, tr("Previewing documents needs LibreOffice."));
        return;
    }

    QDir().mkpath(cacheDir());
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
    process->setProgram(soffice);
    process->setArguments({"-env:UserInstallation=" + QUrl::fromLocalFile(profile).toString(), "--headless",
                           "--norestore", "--nolockcheck", "--convert-to", filter, "--outdir", out->path(), path});
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());

    const auto finish = [this, process, out, path](bool ok) {
        if (process != m_process)
            return;
        m_process = nullptr;
        m_path.clear();
        process->deleteLater();
        QString pdf;
        if (ok) {
            const QFileInfoList made = QDir(out->path()).entryInfoList({"*.pdf"}, QDir::Files);
            if (!made.isEmpty() && made.first().size() > 0) {
                pdf = cachePath(path);
                QFile::remove(pdf);
                if (!QFile::rename(made.first().absoluteFilePath(), pdf))
                    pdf.clear();
            }
        }
        if (pdf.isEmpty()) {
            emit done(path, {}, tr("Couldn't make a preview of this document."));
            return;
        }
        trim();
        emit done(path, pdf, {});
    };
    connect(process, &QProcess::finished, this,
            [finish](int code, QProcess::ExitStatus status) { finish(status == QProcess::NormalExit && code == 0); });
    connect(process, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish(false);
    });
    // A document LibreOffice can't get through is given up on.
    QTimer::singleShot(90 * 1000, process, [process] { process->kill(); });
    process->start();
}
