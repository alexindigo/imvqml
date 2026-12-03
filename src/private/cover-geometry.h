// SPDX-License-Identifier: LGPL-3.0-only
#pragma once

#include <QRectF>
#include <QtMath>

namespace Imv {

inline QSizeF coverExtent(QSizeF source, QSizeF viewport) {
    return viewport.scaled(source, Qt::KeepAspectRatio);
}

inline QSizeF coverRequestExtent(QSize source, QSize bounds) {
    // The display request rounds physical edges up. Keep all source pixels
    // that any logical viewport in this bucket could need.
    const auto width =
        bounds.height() > 1
            ? coverExtent(source, QSizeF(bounds.width(), bounds.height() - 1)).width()
            : source.width();
    const auto height =
        bounds.width() > 1
            ? coverExtent(source, QSizeF(bounds.width() - 1, bounds.height())).height()
            : source.height();
    return {width, height};
}

// Retain equal whole-texel margins, including a neighbor for sampling the
// fractional boundary. This is a decode region, not the presentation crop.
inline QRect coverRegion(QSize samples, QSize source, QSize bounds) {
    const auto extent = coverRequestExtent(source, bounds);
    const auto inset = [](int samples, qreal fraction) {
        return qMax(0, qFloor(samples * (1 - fraction) / 2) - 1);
    };
    const auto x = inset(samples.width(), extent.width() / source.width());
    const auto y = inset(samples.height(), extent.height() / source.height());
    return QRect(x, y, samples.width() - 2 * x, samples.height() - 2 * y);
}

inline QSizeF coverCoverage(QSize region, QSize samples) {
    return {qreal(region.width()) / samples.width(), qreal(region.height()) / samples.height()};
}

inline QSizeF coveredExtent(QSize source, QSizeF coverage) {
    return {source.width() * coverage.width(), source.height() * coverage.height()};
}

} // namespace Imv
