#pragma once

#include <QImage>
#include <QSize>
#include <QString>

// AVIF pictures, read with libavif where Qt has no decoder for them (it
// ships none on most systems). A build without libavif leaves the format to
// ffmpeg, avifdec or the installed thumbnailers, as before.
namespace Avif {

// Whether this build can read AVIF pictures in-process.
bool available();

// The picture's size from its header, turned the way it's stored, or an
// invalid size when it isn't an AVIF this build can read.
QSize size(const QString &path);

// The first frame, scaled down to `pixels` on its longest side (never up).
QImage decode(const QString &path, int pixels);

} // namespace Avif
