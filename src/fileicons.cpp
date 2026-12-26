#include "fileicons.h"
#include "fileicons_data.h"

#include <QColor>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QSvgRenderer>
#include <QUrl>
#include <array>
#include <initializer_list>

namespace {

bool isOneOf(const QString &value, std::initializer_list<const char *> choices) {
    for (const char *choice : choices)
        if (value == QLatin1String(choice))
            return true;
    return false;
}

QString extensionOf(const QString &lowerName) {
    const qsizetype dot = lowerName.lastIndexOf(QLatin1Char('.'));
    return dot >= 0 ? lowerName.mid(dot + 1) : QString();
}

// Categories Strata keeps outside Catppuccin because the upstream files render
// badly or use colors outside its palette. These are Folio's own line icons.
QString categoryIcon(const QString &ext, const QString &mime, const QString &kind) {
    // Plain, the user's programming language, uses its project logo.
    if (ext == QLatin1String("plain"))
        return QStringLiteral("folio-plain");
    if (isOneOf(ext, {"png", "jpg", "jpeg", "gif", "webp", "svg", "bmp", "avif", "heic", "heif",
                      "jxl", "tif", "tiff", "3fr", "arw", "cr2", "cr3", "dcr", "dng", "erf", "kdc",
                      "mef", "mos", "mrw", "nef", "nrw", "orf", "pef", "raf", "raw", "rw2", "rwl",
                      "sr2", "srf", "srw", "x3f"}))
        return QStringLiteral("folio-image");
    if (isOneOf(ext, {"mp4", "mkv", "webm", "mov", "avi", "m4v", "mpeg", "mpg", "ogv", "3gp", "3g2",
                      "flv", "wmv", "asf", "m2ts", "vob", "h264", "264", "h265", "265", "hevc"}))
        return QStringLiteral("folio-video");
    if (isOneOf(ext, {"mp3", "wav", "flac", "ogg", "m4a", "aac", "opus", "wma", "aiff"}))
        return QStringLiteral("folio-audio");
    if (isOneOf(ext, {"zip", "skill", "7z", "tar", "gz", "tgz", "tbz", "tbz2", "txz", "tzst", "bz2",
                      "xz", "zst", "rar", "lz", "lzma", "lzo", "rz", "sz", "cab", "arj", "cpio"}))
        return QStringLiteral("folio-archive");
    if (isOneOf(ext, {"deb", "rpm", "pkg", "appimage", "msi", "exe", "apk", "jar", "war", "ear",
                      "whl", "egg", "gem", "nupkg", "crate", "vsix", "xpi", "o", "obj", "so", "dll",
                      "dylib"}))
        return QStringLiteral("folio-package");
    if (isOneOf(ext, {"pem", "crt", "cer", "key", "der", "csr", "pub", "p12", "pfx", "jks"}))
        return QStringLiteral("folio-key");
    if (isOneOf(ext, {"iso", "img", "dmg", "vhd", "vhdx", "vdi", "qcow"}))
        return QStringLiteral("folio-disc");
    // CSV and TSV are left out: they are text, and Folio shows their rows as
    // a page, as it does for other text without a type icon.
    if (isOneOf(ext, {"xls", "xlsx", "ods"}))
        return QStringLiteral("folio-spreadsheet");
    if (isOneOf(ext, {"ppt", "pptx", "pps", "ppsx", "odp"}))
        return QStringLiteral("folio-presentation");
    if (isOneOf(ext, {"ttf", "otf", "woff", "woff2", "eot", "ttc", "otc"}))
        return QStringLiteral("folio-font");
    if (isOneOf(ext, {"qml", "qrc", "ui", "m", "v", "mm", "tcl", "tk", "exp", "awk", "sed", "el",
                      "elc", "lisp", "lsp", "asd", "scm", "ss", "pas", "pp", "lpr", "dpr", "adb",
                      "ads", "ada", "f", "for", "f90", "f95", "cob", "cbl", "bas", "purs", "idr",
                      "lidr", "agda", "lean", "rego"}))
        return QStringLiteral("folio-code");

    if (mime.startsWith(QLatin1String("image/")))
        return QStringLiteral("folio-image");
    if (mime.startsWith(QLatin1String("video/")))
        return QStringLiteral("folio-video");
    if (mime.startsWith(QLatin1String("audio/")))
        return QStringLiteral("folio-audio");
    if (mime.startsWith(QLatin1String("font/")) || mime == QLatin1String("application/font-woff"))
        return QStringLiteral("folio-font");
    if (kind == QLatin1String("archive"))
        return QStringLiteral("folio-archive");
    return {};
}

std::array<std::pair<const char *, const char *>, 16> paletteFor(const QString &flavor) {
    if (flavor == QLatin1String("latte")) {
        return {{{"rosewater", "#dc8a78"}, {"flamingo", "#dd7878"}, {"pink", "#ea76cb"},
                 {"mauve", "#8839ef"}, {"red", "#d20f39"}, {"maroon", "#e64553"},
                 {"peach", "#fe640b"}, {"yellow", "#df8e1d"}, {"green", "#40a02b"},
                 {"teal", "#179299"}, {"sky", "#04a5e5"}, {"sapphire", "#209fb5"},
                 {"blue", "#1e66f5"}, {"lavender", "#7287fd"}, {"text", "#4c4f69"},
                 {"overlay1", "#8c8fa1"}}};
    }
    return {{{"rosewater", "#f5e0dc"}, {"flamingo", "#f2cdcd"}, {"pink", "#f5c2e7"},
             {"mauve", "#cba6f7"}, {"red", "#f38ba8"}, {"maroon", "#eba0ac"},
             {"peach", "#fab387"}, {"yellow", "#f9e2af"}, {"green", "#a6e3a1"},
             {"teal", "#94e2d5"}, {"sky", "#89dceb"}, {"sapphire", "#74c7ec"},
             {"blue", "#89b4fa"}, {"lavender", "#b4befe"}, {"text", "#cdd6f4"},
             {"overlay1", "#7f849c"}}};
}

QImage transparentImage(const QSize &size) {
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    return image;
}

} // namespace

QString fileIconFor(const QString &fileName, const QString &mime, const QString &kind) {
    const QString lower = fileName.toLower();
    // The compiled Plain compiler/driver, alongside .plain source files.
    if (lower == QLatin1String("plain"))
        return QStringLiteral("folio-plain");
    if (const QString icon = fileIconForGeneratedName(lower); !icon.isEmpty())
        return icon;
    if (const QString icon = fileIconForGeneratedExtension(lower); !icon.isEmpty())
        return icon;
    return categoryIcon(extensionOf(lower), mime, kind);
}

QImage FileIconProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    const QStringList parts = id.split(QLatin1Char('/'));
    const QString flavor = parts.value(0);
    const QColor accent(QLatin1Char('#') + parts.value(1));
    const QString name = QUrl::fromPercentEncoding(parts.mid(2).join(QLatin1Char('/')).toUtf8());
    const bool catppuccin = name.startsWith(QLatin1String("folio-ctp-"));
    const QString path = catppuccin ? QStringLiteral(":/icons/catppuccin/") + name + QStringLiteral(".svg")
                                    : QStringLiteral(":/icons/filetypes/") + name + QStringLiteral(".svg");

    const QSize want = requestedSize.isValid() && !requestedSize.isEmpty() ? requestedSize : QSize(48, 48);
    if (size)
        *size = want;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return transparentImage(want);
    QString svg = QString::fromUtf8(file.readAll());
    if (catppuccin) {
        for (const auto &[variable, hex] : paletteFor(flavor))
            svg.replace(QLatin1String("var(--vscode-ctp-") + QLatin1String(variable) + QLatin1Char(')'),
                        QLatin1String(hex));
    } else if (accent.isValid()) {
        svg.replace(QLatin1String("#8bc9eb"), accent.name());
    }

    QSvgRenderer renderer(svg.toUtf8());
    if (!renderer.isValid())
        return transparentImage(want);
    QImage image = transparentImage(want);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    renderer.render(&painter, QRectF(QPointF(0, 0), QSizeF(want)));
    return image;
}
