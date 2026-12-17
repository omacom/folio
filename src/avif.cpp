#include "avif.h"

#include <QByteArray>
#include <QColorSpace>
#include <QFile>
#include <QScopeGuard>
#include <QTransform>

#include <algorithm>
#include <cmath>

#ifdef FOLIO_AVIF
#include <avif/avif.h>
#endif

namespace {

#ifdef FOLIO_AVIF

// libavif won't spend the reader on a picture bigger than this, nor on one
// whose header claims dimensions past it: a small file can name a huge frame.
// 100 megapixels covers an 8K picture and every camera, and holds the YUV to
// at most a few hundred megabytes.
constexpr uint32_t kPixelLimit = 100'000'000;
constexpr uint32_t kDimensionLimit = 32768;

// Opens the file and reads its container, leaving the first frame to be
// decoded by the caller. Returns null when it isn't an AVIF libavif reads.
avifDecoder *openDecoder(const QString &path) {
    avifDecoder *decoder = avifDecoderCreate();
    if (!decoder)
        return nullptr;
    decoder->imageSizeLimit = kPixelLimit;
    decoder->imageDimensionLimit = kDimensionLimit;
    if (avifDecoderSetIOFile(decoder, QFile::encodeName(path).constData()) != AVIF_RESULT_OK
        || avifDecoderParse(decoder) != AVIF_RESULT_OK) {
        avifDecoderDestroy(decoder);
        return nullptr;
    }
    return decoder;
}

// The way the container says it's stored: the irot and imir boxes turn the
// picture for display. Most pictures carry neither.
QImage oriented(QImage image, const avifImage *source) {
    if (source->transformFlags & AVIF_TRANSFORM_IROT) {
        switch (source->irot.angle) {
        case 1: image = image.transformed(QTransform().rotate(-90)); break;
        case 2: image = image.transformed(QTransform().rotate(180)); break;
        case 3: image = image.transformed(QTransform().rotate(90)); break;
        }
    }
    if (source->transformFlags & AVIF_TRANSFORM_IMIR) {
        // Axis 0 exchanges the top and bottom, axis 1 the left and right.
        image = source->imir.axis == 0 ? image.transformed(QTransform().scale(1, -1))
                                       : image.transformed(QTransform().scale(-1, 1));
    }
    return image;
}

#endif

} // namespace

namespace Avif {

bool available() {
#ifdef FOLIO_AVIF
    return true;
#else
    return false;
#endif
}

QSize size(const QString &path) {
#ifdef FOLIO_AVIF
    avifDecoder *decoder = openDecoder(path);
    if (!decoder)
        return {};
    const auto cleanup = qScopeGuard([decoder] { avifDecoderDestroy(decoder); });
    const avifImage *image = decoder->image;
    if (!image || image->width == 0 || image->height == 0)
        return {};
    QSize result(image->width, image->height);
    // A picture stored turned by a quarter shows its sides swapped.
    if (image->transformFlags & AVIF_TRANSFORM_IROT
        && (image->irot.angle == 1 || image->irot.angle == 3))
        result.transpose();
    return result;
#else
    Q_UNUSED(path);
    return {};
#endif
}

QImage decode(const QString &path, int pixels) {
#ifdef FOLIO_AVIF
    avifDecoder *decoder = openDecoder(path);
    if (!decoder)
        return {};
    const auto cleanup = qScopeGuard([decoder] { avifDecoderDestroy(decoder); });
    if (avifDecoderNextImage(decoder) != AVIF_RESULT_OK || !decoder->image)
        return {};
    avifImage *image = decoder->image;

    // Scale the YUV planes before converting: a large picture fills the
    // window no better than a smaller one, and the conversion is where the
    // memory would go. Never up, as a thumbnail isn't made larger than the
    // picture itself. A libavif built without the scaler is scaled after
    // conversion instead, below.
    bool scaled = false;
    if (pixels > 0) {
        const uint32_t longest = std::max(image->width, image->height);
        if (longest > uint32_t(pixels)) {
            const double scale = double(pixels) / double(longest);
            const uint32_t width = std::max(1u, uint32_t(std::lround(image->width * scale)));
            const uint32_t height = std::max(1u, uint32_t(std::lround(image->height * scale)));
            avifDiagnostics diagnostics{};
            scaled = avifImageScale(image, width, height, &diagnostics) == AVIF_RESULT_OK;
        }
    }

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = decoder->alphaPresent ? AVIF_RGB_FORMAT_RGBA : AVIF_RGB_FORMAT_RGB;
    rgb.depth = 8;
    rgb.ignoreAlpha = decoder->alphaPresent ? AVIF_FALSE : AVIF_TRUE;
    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK)
        return {};
    const auto freeRgb = qScopeGuard([&rgb] { avifRGBImageFreePixels(&rgb); });
    if (avifImageYUVToRGB(image, &rgb) != AVIF_RESULT_OK)
        return {};

    // Copy the pixels out of libavif's buffer before it's freed. Its RGB and
    // RGBA byte orders are the ones QImage reads, and a picture without alpha
    // stays three bytes a pixel so it's kept as a JPEG rather than a PNG.
    const QImage::Format format = decoder->alphaPresent ? QImage::Format_RGBA8888 : QImage::Format_RGB888;
    QImage result(rgb.pixels, int(rgb.width), int(rgb.height), int(rgb.rowBytes), format);
    if (result.isNull())
        return {};
    result = oriented(result.copy(), image);
    if (!scaled && pixels > 0 && (result.width() > pixels || result.height() > pixels))
        result = result.scaled(pixels, pixels, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (image->icc.size > 0) {
        const QColorSpace space = QColorSpace::fromIccProfile(
            QByteArray::fromRawData(reinterpret_cast<const char *>(image->icc.data), int(image->icc.size)));
        if (space.isValid())
            result.setColorSpace(space);
    }
    return result;
#else
    Q_UNUSED(path);
    Q_UNUSED(pixels);
    return {};
#endif
}

} // namespace Avif
