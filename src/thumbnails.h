#pragma once

#include "privacy.h"

#include <QCache>
#include <QHash>
#include <QDateTime>
#include <QImage>
#include <QQuickAsyncImageProvider>
#include <QStringList>
#include <QThreadPool>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

// Thumbnails per the freedesktop thumbnail spec: one shared cache under
// ~/.cache/thumbnails, keyed by the MD5 of the file's URI and invalidated by
// its modification time, so thumbnails made by any other app are reused and
// ours are useful to them. Images are scaled and text is set on a page
// in-process; everything else goes through the thumbnailers installed in
// /usr/share/thumbnailers (videos via ffmpegthumbnailer, and so on), with
// Poppler's pdftoppm drawing PDFs when no thumbnailer does. Nothing is generated until a
// tile asks for it: there is no background crawl.
class Thumbnails {
public:
    // `remoteRoot` is where GVfs mounts other machines (Mounter::root());
    // tests give their own. `patience` is how long a thumbnailer may take,
    // in milliseconds; tests shorten it.
    explicit Thumbnails(const QString &cacheDirectory = {}, const QStringList &thumbnailerDirectories = {},
                        const QString &remoteRoot = {}, int patience = 15000);

    enum class CacheLookup { Miss, Hit, Failed };

    // Returns a thumbnail no larger than `size` on its longest side, from the
    // cache when it is fresh, or a null image when none can be made.
    QImage load(const QString &path, const QString &mime, int size,
                const std::function<bool()> &stop = {}, quint64 revision = Privacy::thumbnailCacheRevision()) const;
    // Fast disk-cache probe: checks only the local cache/failure files before
    // touching the source file, so cold misses never block behind slow mounts.
    CacheLookup loadCached(const QString &path, int size, QImage *imageOut,
                           quint64 revision = Privacy::thumbnailCacheRevision()) const;
    // Like load(), but defers writing the cache or failure marker so the
    // provider can hand the pixels to QML before encoding PNG to disk.
    // Stops early (and avoids recording a failure) when `stop` returns true.
    QImage loadNow(const QString &path, const QString &mime, int size, bool *fresh, bool *failed,
                   QDateTime *modified, const std::function<bool()> &stop,
                   quint64 revision) const;
    void remember(QImage image, const QString &path, int size, const QDateTime &modified, quint64 revision) const;
    void rememberFailure(const QString &path, const QDateTime &modified,
                         quint64 revision = Privacy::thumbnailCacheRevision()) const;

    // Read a fresh thumbnail from any standard bucket, smallest first.
    QImage cached(const QString &path, quint64 revision = Privacy::thumbnailCacheRevision()) const;

    // Fast disk-cache probe for sharp previews (~/.cache/folio/sharp).
    QImage sharpCached(const QString &path, int pixels, quint64 revision = Privacy::thumbnailCacheRevision()) const;
    // A picture at `pixels` on its longest side, as sharp as the details
    // column draws it: read from the file when it's that small already,
    // otherwise from Folio's own cache (~/.cache/folio/sharp) when one's been
    // made, and made from the file when not. A picture Qt can't read gets
    // the largest thumbnail instead. `fresh` says the picture was made just
    // now, for keep() to cache, dated `modified`: the picture's time as it
    // was before its pixels were read, so one saved over meanwhile is made
    // again rather than kept old under its new time.
    QImage sharp(const QString &path, const QString &mime, int pixels, bool *fresh, QDateTime *modified,
                 const std::function<bool()> &stop = {}, quint64 revision = Privacy::thumbnailCacheRevision()) const;
    void keep(const QImage &image, const QString &path, int pixels, const QDateTime &modified,
              quint64 revision = Privacy::thumbnailCacheRevision()) const;

    static QString cacheKey(const QString &path);
    static QString bucketFor(int size);
    // A text file's first lines set on a page in the given colors. Made
    // fresh each time rather than cached, since the colors follow the theme.
    static QImage textPage(const QString &path, int pixels, const QColor &paper, const QColor &ink);
    QString thumbnailerFor(const QString &mime) const;

private:
    void ensureThumbnailers() const;
    QString cachePath(const QString &key, int size) const;
    QString failPath(const QString &key) const;
    QString sharpPath(const QString &stem, int pixels, bool alpha) const;
    CacheLookup probeCache(const QString &path, int size, bool localOnly, quint64 revision,
                           QImage *imageOut = nullptr, QDateTime *modifiedOut = nullptr) const;
    QImage sharpFromCache(const QString &path, int pixels, quint64 revision, const QDateTime &knownModified = {}) const;
    void cacheSharpInMemory(const QString &path, int pixels, const QDateTime &modified,
                            const QImage &image, std::optional<quint64> diskRevision = {}) const;
    // Sets `attempted` when Qt's reader or a thumbnailer could take the file.
    QImage generate(const QString &path, const QString &mime, int pixels, bool &attempted,
                    const std::function<bool()> &stop = {}) const;
    QImage runThumbnailer(const QString &command, const QString &path, int pixels,
                          const std::function<bool()> &stop = {}) const;
    static QImage pdfPage(const QString &path, int pixels, int patience,
                          const std::function<bool()> &stop = {});
    bool failedBefore(const QString &key, const QDateTime &modified, quint64 revision) const;
    void save(QImage image, const QString &target, const QString &path, const QDateTime &modified, quint64 revision) const;
    static bool madeFor(const QImage &image, const QDateTime &modified);

    struct SharpEntry {
        QDateTime modified;
        QImage image;
        std::optional<quint64> diskRevision;
    };

    QString m_cache;
    QString m_sharpRoot;
    QString m_remoteRoot;
    int m_patience;
    QStringList m_thumbnailerDirs;
    mutable std::once_flag m_thumbnailersOnce;
    mutable QHash<QString, QString> m_thumbnailers;
    mutable std::mutex m_sharpMemoryMutex;
    // Bounded by decoded pixel bytes (32 MB) so large HiDPI previews never grow unboundedly.
    mutable QCache<QString, SharpEntry> m_sharpMemory{32 * 1024 * 1024};
};

// Serves image://thumb/<size>/<modified>/<mime>/<path> to QML on a thread
// pool, and sharp/<pixels>/<modified>/<mime>/<path> for the details.
class ThumbnailProvider : public QQuickAsyncImageProvider {
public:
    explicit ThumbnailProvider(const Thumbnails *thumbnails);
    ~ThumbnailProvider() override;
    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

private:
    friend class PrivacyTests;
    const Thumbnails *m_thumbnails;
    // Separate small pool for reading ready disk-cache PNGs so cached tiles
    // and previews never stall behind running video/PDF/RAW generators.
    QThreadPool m_cachePool;
    QThreadPool m_pool;
    std::shared_ptr<std::atomic_bool> m_stopping = std::make_shared<std::atomic_bool>(false);
};
