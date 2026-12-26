#include "threemf.h"
#include "previewer.h"

#include <QBuffer>
#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QUrl>
#include <QXmlStreamReader>
#include <optional>

namespace {

constexpr int kMaxCandidates = 8;
constexpr qsizetype maxRelsBytes = 256 * 1024;
constexpr qsizetype maxImageBytes = 16 * 1024 * 1024;
constexpr int maxImageDimension = 8192;
constexpr quint64 maxImagePixels = 16ULL * 1024 * 1024;
constexpr QStringView kRelationshipsNamespace =
    u"http://schemas.openxmlformats.org/package/2006/relationships";
constexpr QStringView kThumbnailRelationType =
    u"http://schemas.openxmlformats.org/package/2006/relationships/metadata/thumbnail";

// Resolves an internal OPC relationship Target relative to the package root,
// returning a normalized archive member name (no leading '/') or empty on error.
QString resolvePackageTarget(const QString &rawTarget) {
    const QString target = rawTarget.trimmed();
    if (target.isEmpty() || target.startsWith(QLatin1String("//"))
        || target.contains(QLatin1Char('\\')) || target.contains(QLatin1Char('?'))
        || target.contains(QLatin1Char('#')) || !QUrl(target).scheme().isEmpty())
        return {};

    const QString decoded = QUrl::fromPercentEncoding(target.toUtf8());
    if (decoded.isEmpty() || decoded.contains(QChar('\0'))
        || decoded.contains(QLatin1Char('\\')) || decoded.endsWith(QLatin1Char('/')))
        return {};

    const QString member = QDir::cleanPath(decoded.startsWith('/') ? decoded.mid(1) : decoded);
    return member == "." || member == ".." || member.startsWith("../") || member.startsWith('/')
        ? QString() : member;
}

QStringList thumbnailTargets(const QByteArray &relsXml) {
    QXmlStreamReader xml(relsXml);
    xml.setEntityExpansionLimit(1);

    QStringList targets;
    int depth = 0;
    bool inRelationships = false;
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::StartElement) {
            ++depth;
            const QStringView ns = xml.namespaceUri();
            const bool validNs = ns.isEmpty() || ns == kRelationshipsNamespace;
            if (depth == 1) {
                inRelationships = validNs && xml.name() == u"Relationships";
            } else if (depth == 2 && inRelationships && validNs && xml.name() == u"Relationship") {
                const QXmlStreamAttributes attrs = xml.attributes();
                const QStringView type = attrs.value(u"Type").trimmed();
                const QStringView mode = attrs.value(u"TargetMode").trimmed();
                if (type == kThumbnailRelationType
                    && (mode.isEmpty() || mode.compare(u"Internal", Qt::CaseInsensitive) == 0)) {
                    if (const QString resolved = resolvePackageTarget(attrs.value(u"Target").toString());
                        !resolved.isEmpty() && !targets.contains(resolved)) {
                        targets.append(resolved);
                        if (targets.size() >= kMaxCandidates)
                            break;
                    }
                }
            }
        } else if (token == QXmlStreamReader::EndElement) {
            --depth;
        }
    }
    if (xml.hasError())
        return {};
    return targets;
}

QImage decodeStaticCover(QByteArray bytes, int pixels, const std::function<bool()> &stop) {
    if (bytes.isEmpty() || pixels <= 0 || (stop && stop()))
        return {};
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    // 3MF Core Spec §3.4.3 restricts thumbnails to static PNG or JPEG images.
    const QByteArray format = reader.format();
    if (format != "png" && format != "jpeg")
        return {};
    reader.setAutoTransform(true);
    const QSize full = reader.size();
    if (!full.isValid() || full.width() <= 0 || full.height() <= 0
        || full.width() > maxImageDimension || full.height() > maxImageDimension
        || quint64(full.width()) * quint64(full.height()) > maxImagePixels)
        return {};
    // Downscale large covers to fit `pixels`, never upscaling small native covers.
    if (full.width() > pixels || full.height() > pixels)
        reader.setScaledSize(full.scaled(pixels, pixels, Qt::KeepAspectRatio));
    if (stop && stop())
        return {};
    return reader.read();
}

} // namespace

QImage ThreeMf::thumbnail(const QString &path, int pixels, const std::function<bool()> &stop) {
    if (pixels <= 0 || (stop && stop()) || !QFileInfo(path).isFile())
        return {};

    const QDeadlineTimer deadline(5000);
    const auto cancelled = [&] { return deadline.hasExpired() || (stop && stop()); };
    std::optional<QStringList> names;
    const auto read = [&](const QString &member, qsizetype limit) -> QByteArray {
        if (auto bytes = Previewer::archiveMember(path, member, limit, cancelled); !bytes.isEmpty())
            return bytes;
        // OPC names compare without case. Ask for the archive's names only
        // when there was no exact match, then retry with the stored spelling.
        if (!names) {
            bool ok = false;
            const QString listed = Previewer::archiveNames(path, 8192, &ok, cancelled);
            names = ok ? listed.split('\n') : QStringList();
        }
        for (const QString &name : *names) {
            if (name != member && name.compare(member, Qt::CaseInsensitive) == 0)
                return Previewer::archiveMember(path, name, limit, cancelled);
        }
        return {};
    };

    for (const QString &target : thumbnailTargets(read("_rels/.rels", maxRelsBytes))) {
        if (cancelled())
            break;
        if (QImage cover = decodeStaticCover(read(target, maxImageBytes), pixels, cancelled); !cover.isNull())
            return cover;
    }
    return {};
}
