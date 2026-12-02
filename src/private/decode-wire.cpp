// SPDX-License-Identifier: LGPL-3.0-only
#include "decode-wire.h"

#include <QtEndian>
#include <bit>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace Imv {
namespace {
constexpr int ReportHeader = 56;
constexpr int MaxDetail = 1024;
} // namespace

bool DecodeSpec::valid() const {
    if (mode == Inspect)
        return bounds == QSize(0, 0) && scale == Contain && page == 0 && position == 0;
    return mode >= Pixels && mode <= FrameAt && rgbaBytes(bounds) > 0 && scale >= Contain &&
           scale <= Stretch && page >= 0 && (mode == FrameAt || page == 0) &&
           validPosition(position);
}

bool DecodeSpec::validPosition(double position) {
    return std::isfinite(position) && position >= 0 && position <= 1;
}

bool SourceInfo::valid() const {
    return !format.isEmpty() && format.size() <= 16 && size.width() > 0 && size.height() > 0 &&
           qint64(size.width()) * size.height() <= MaxSourcePixels && frames >= 1 && loop >= 0 &&
           coverage.width() > 0 && coverage.width() <= 1 && coverage.height() > 0 &&
           coverage.height() <= 1;
}

qint64 rgbaBytes(QSize size) {
    if (size.width() < 1 || size.height() < 1 || size.width() > MaxEdge || size.height() > MaxEdge)
        return 0;
    return qint64(size.width()) * size.height() * 4;
}

QByteArray encode(const DecodeSpec &spec) {
    QByteArray output(28, Qt::Uninitialized);
    qToLittleEndian(qint32(spec.mode), output.data());
    qToLittleEndian(qint32(spec.bounds.width()), output.data() + 4);
    qToLittleEndian(qint32(spec.bounds.height()), output.data() + 8);
    qToLittleEndian(qint32(spec.scale), output.data() + 12);
    qToLittleEndian(qint32(spec.page), output.data() + 16);
    qToLittleEndian(std::bit_cast<quint64>(spec.position == 0 ? 0.0 : spec.position),
                    output.data() + 20);
    return output;
}

bool decode(QByteArrayView bytes, DecodeSpec &spec) {
    if (bytes.size() != 28)
        return false;
    auto *p = bytes.data();
    spec = {DecodeSpec::Mode(qFromLittleEndian<qint32>(p)),
            QSize(qFromLittleEndian<qint32>(p + 4), qFromLittleEndian<qint32>(p + 8)),
            DecodeSpec::Scale(qFromLittleEndian<qint32>(p + 12)), qFromLittleEndian<qint32>(p + 16),
            std::bit_cast<double>(qFromLittleEndian<quint64>(p + 20))};
    return spec.valid();
}

QByteArray encode(const DecodeReport &report) {
    const auto format = report.source.format.toLatin1();
    const qint32 fields[]{qint32(report.code),         report.source.size.width(),
                          report.source.size.height(), report.source.frames,
                          report.source.loop,          report.output.width(),
                          report.output.height(),      qint32(format.size()),
                          qint32(report.layout),       report.delay};
    QByteArray output(ReportHeader, Qt::Uninitialized);
    qToLittleEndian<qint32>(fields, std::size(fields), output.data());
    qToLittleEndian(std::bit_cast<quint64>(double(report.source.coverage.width())),
                    output.data() + 40);
    qToLittleEndian(std::bit_cast<quint64>(double(report.source.coverage.height())),
                    output.data() + 48);
    output.append(format);
    output.append(report.detail.toUtf8().left(MaxDetail));
    return output;
}

bool decode(QByteArrayView bytes, DecodeReport &report) {
    if (bytes.size() < ReportHeader || bytes.size() > ReportHeader + 16 + MaxDetail)
        return false;
    qint32 fields[10];
    qFromLittleEndian<qint32>(bytes.data(), std::size(fields), fields);
    const auto [code, sw, sh, frames, loop, ow, oh, nameSize, layout, delay] = fields;
    if (code < 0 || code > int(DecodeCode::Output) || nameSize < 0 || nameSize > 16 ||
        ReportHeader + nameSize > bytes.size() ||
        bytes.size() - ReportHeader - nameSize > MaxDetail || layout < DecodeReport::Single ||
        layout > DecodeReport::Stream || delay < 0)
        return false;
    report = {DecodeCode(code),
              {QString::fromLatin1(bytes.sliced(ReportHeader, nameSize)), QSize(sw, sh), frames,
               loop,
               QSizeF(std::bit_cast<double>(qFromLittleEndian<quint64>(bytes.data() + 40)),
                      std::bit_cast<double>(qFromLittleEndian<quint64>(bytes.data() + 48)))},
              QSize(ow, oh),
              QString::fromUtf8(bytes.sliced(ReportHeader + nameSize)),
              DecodeReport::Layout(layout),
              delay};
    if (report.code != DecodeCode::Ok)
        return !report.detail.isEmpty() && report.source.format.isEmpty() &&
               report.output == QSize(0, 0) && layout == DecodeReport::Single && delay == 0;
    if (layout != DecodeReport::Single && (frames < 2 || report.outputBytes() == 0))
        return false;
    if (layout == DecodeReport::Batch && delay != 0)
        return false;
    return report.detail.isEmpty() && report.source.valid() &&
           (report.output == QSize(0, 0) || rgbaBytes(report.output) > 0);
}

qint64 DecodeReport::outputBytes() const {
    const auto frame = rgbaBytes(output);
    if (layout != Batch)
        return frame;
    // Each frame is a LE int32 delay followed by its packed RGBA8 bytes.
    if (!frame || source.frames < 2 || source.frames > AnimationBudget / (frame + 4))
        return 0;
    return source.frames * (frame + 4);
}

Fd newMemfd(const char *name) {
    static_assert(MemfdSeals == (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
    return Fd(::memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING));
}

Fd newPixelOutput(const DecodeSpec &spec) {
    if (!spec.valid() || spec.mode == DecodeSpec::Inspect)
        return {};
    auto fd = newMemfd("imvqml-pixels");
    const auto frame = rgbaBytes(spec.bounds);
    // An animation may return a batch or one full-size streamed frame.
    // ftruncate reserves logical size, not physical pages.
    const auto capacity = spec.mode == DecodeSpec::Animation ? qMax(frame, AnimationBudget) : frame;
    if (!fd || ::ftruncate(fd.get(), capacity) || ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_GROW) < 0)
        return {};
    return fd;
}

bool sealPixelOutput(int fd, qint64 bytes) {
    const auto seals = ::fcntl(fd, F_GET_SEALS);
    return bytes > 0 && seals >= 0 && (seals & F_SEAL_GROW) && !::ftruncate(fd, bytes) &&
           ::fcntl(fd, F_ADD_SEALS, MemfdSeals) >= 0;
}

bool writeAll(int fd, const char *data, qint64 size, qint64 offset) {
    qint64 position = 0;
    while (position < size) {
        const auto wrote = ::pwrite(fd, data + position, size - position, offset + position);
        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote <= 0)
            return false;
        position += wrote;
    }
    return true;
}

} // namespace Imv
