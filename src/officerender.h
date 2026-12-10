#pragma once

#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>

// Word, Excel and PowerPoint files (and their OpenDocument cousins) have no
// viewer of their own: LibreOffice renders them to a PDF in the background,
// as Sushi does for Nautilus, and the PDF viewer shows that. The PDFs are
// kept in ~/.cache/folio/previews, named by the file's path, size and time,
// so looking at a document again is instant.
class OfficeRender : public QObject {
    Q_OBJECT

public:
    explicit OfficeRender(QObject *parent = nullptr);
    ~OfficeRender() override;

    // Whether LibreOffice is asked to render this type.
    static bool handles(const QString &mime, const QString &extension = {});
    // A spreadsheet: rendered one sheet to a page, each named in the PDF's outline.
    static bool isSheet(const QString &mime, const QString &extension = {});
    // The rendered PDF for the file as it is now, or nothing if it has none yet.
    static QString cached(const QString &path);
    // Where the file's PDF is kept, rendered or not.
    static QString cachePath(const QString &path);
    static QString cacheDir();
    // Drops the PDFs used longest ago once the cache passes `limit` bytes.
    // `keep` stays whatever its size: the PDF about to be shown.
    static void trim(qint64 limit = 500ll * 1024 * 1024, const QString &keep = {});

    // Renders `path`, dropping whatever was being rendered before. Answers
    // with done(): the PDF, or a sentence saying what went wrong.
    void render(const QString &path, const QString &mime, const QString &extension, int attempt = 0);
    void cancel();
    QString rendering() const { return m_path; }

signals:
    void done(const QString &path, const QString &pdf, const QString &error);

private:
    QPointer<QProcess> m_process;
    QString m_path;
};
