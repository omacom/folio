#pragma once

#include <QImage>
#include <functional>

namespace ThreeMf {
// Reads the package's static cover and fits it within `pixels`.
QImage thumbnail(const QString &path, int pixels, const std::function<bool()> &stop);
}
