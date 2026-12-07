// SPDX-License-Identifier: LGPL-3.0-only
#include "decode-client.h"
#include "video-signature.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QThreadPool>
#include <QtEndian>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace Imv {
class SourceWorker : public QObject {
    Q_OBJECT
public:
    explicit SourceWorker(QObject *parent) : QObject(parent) { pool.setMaxThreadCount(2); }
    int outstanding = 0;
    QThreadPool pool;

signals:
    void capacityReleased();
};

namespace {
OpenedSource fail(QString stage, QString code, QString detail) {
    return {{}, {}, {std::move(stage), std::move(code), std::move(detail)}};
}

using Mapping = std::shared_ptr<const uchar>;
struct SourceTask {
    StagingInput input;
    SourceReady ready;
    std::atomic_bool live{true};
};

SourceWorker &sourceWorker() {
    static QPointer<SourceWorker> service;
    if (!service)
        service = new SourceWorker(QCoreApplication::instance());
    return *service;
}
QImage imageView(const Mapping &mapping, QSize size, qint64 offset) {
    return QImage(
        mapping.get() + offset, size.width(), size.height(), size.width() * 4,
        QImage::Format_RGBA8888, [](void *ptr) { delete static_cast<Mapping *>(ptr); },
        new Mapping(mapping));
}

bool sealedOutput(int fd, qint64 bytes) {
    struct stat info{};
    const int seals = ::fcntl(fd, F_GET_SEALS);
    return bytes > 0 && seals >= 0 && (seals & MemfdSeals) == MemfdSeals && !::fstat(fd, &info) &&
           S_ISREG(info.st_mode) && info.st_size == bytes;
}

OpenedSource openData(const QUrl &url, SourceLimit limit) {
    if (!url.isValid() || url.hasFragment() || !url.authority().isEmpty())
        return fail("admission", "invalid-source", "Malformed data URL");
    // QUrl already owns its encoded text. Materialize only one normalized
    // representation; decode it into the sealed file in bounded blocks.
    const auto text = url.toString(QUrl::RemoveScheme | QUrl::FullyEncoded);
    const auto comma = text.indexOf(',');
    if (comma < 0 || comma > 1024)
        return fail("admission", "invalid-source", "Data URL lacks a bounded metadata field");
    const bool base64 = QStringView(text).first(comma).endsWith(u";base64");
    const auto hex = [](ushort c) {
        return c >= '0' && c <= '9'   ? int(c - '0')
               : c >= 'A' && c <= 'F' ? int(c - 'A' + 10)
               : c >= 'a' && c <= 'f' ? int(c - 'a' + 10)
                                      : -1;
    };
    auto fd = newMemfd("imvqml-data-source");
    if (!fd)
        return fail("open", "unreadable", "Could not allocate the byte descriptor");
    QByteArray block;
    constexpr qsizetype BlockSize = 64 * 1024;
    block.reserve(BlockSize);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 size = 0;
    bool padded = false;
    bool video = false;
    for (qsizetype i = comma + 1; i <= text.size();) {
        if (i < text.size()) {
            auto c = text[i++].unicode();
            if (c == '%' && i + 1 < text.size()) {
                const int high = hex(text[i].unicode()), low = hex(text[i + 1].unicode());
                if (high >= 0 && low >= 0) {
                    c = ushort((high << 4) | low);
                    i += 2;
                }
            }
            if (padded || c > 255)
                return fail("admission", "invalid-source", "Malformed data URL payload");
            block.append(char(c));
            if (block.size() != BlockSize)
                continue;
        } else {
            ++i;
            if (block.isEmpty())
                break;
        }
        if (base64) {
            padded = block.contains('=');
            auto decoded = QByteArray::fromBase64Encoding(std::move(block),
                                                          QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded)
                return fail("admission", "invalid-source", "Malformed base64 data URL");
            block = std::move(decoded.decoded);
        }
        if (!size && limit == SourceLimit::Decode)
            video = videoDemuxer(QByteArrayView(block).left(VideoSignatureBytes));
        if (!video && block.size() > MaxSourceBytes - size)
            return fail("admission", "too-large", "Source exceeds 256 MiB");
        if (!writeAll(fd.get(), block.constData(), block.size(), size))
            return fail("open", "unreadable", "Could not write the byte descriptor");
        size += block.size();
        hash.addData(block);
        block.clear();
    }
    if (::fcntl(fd.get(), F_ADD_SEALS, MemfdSeals) < 0)
        return fail("open", "unreadable", "Could not seal the byte descriptor");
    return {std::move(fd), "bytes/" + hash.result().toHex(), {}};
}

Failure translate(DecodeCode code, QString detail) {
    switch (code) {
    case DecodeCode::Unreadable:
        return {"open", "unreadable", detail};
    case DecodeCode::Unsupported:
        return {"inspect", "unsupported-format", detail};
    case DecodeCode::InvalidHeader:
        return {"inspect", "invalid-image", detail};
    case DecodeCode::SourceLimit:
        return {"admission", "too-large", detail};
    case DecodeCode::PixelLimit:
        return {"inspect", "too-large", detail};
    case DecodeCode::Decode:
        return {"decode", "invalid-image", detail};
    case DecodeCode::Output:
        return {"decode", "output-failed", detail};
    case DecodeCode::Ok:
        return {};
    }
    Q_UNREACHABLE();
}
} // namespace

QImage AnimationFrames::frame(int index) const {
    if (!mapping || index < 0 || index >= count)
        return {};
    return imageView(mapping, size, index * (rgbaBytes(size) + 4) + 4);
}

int AnimationFrames::delay(int index) const {
    if (!mapping || index < 0 || index >= count)
        return 0;
    return qMax(1, qFromLittleEndian<qint32>(mapping.get() + index * (rgbaBytes(size) + 4)));
}

Fd duplicateSource(const Fd &fd) { return Fd(::fcntl(fd.get(), F_DUPFD_CLOEXEC, 0)); }

QString localPath(const QUrl &url) {
    if (!url.isValid() || !url.host().isEmpty() || url.hasQuery() || url.hasFragment())
        return {};
    const auto path = url.isLocalFile()        ? url.toLocalFile()
                      : url.scheme().isEmpty() ? url.path()
                                               : QString{};
    return path.contains(QChar::Null) ? QString{} : path;
}

namespace {
constexpr int OpenFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;

Failure unreadable(QString action, int error) {
    return {"open", "unreadable",
            action + QStringLiteral(": ") +
                QString::fromStdString(std::error_code(error, std::generic_category()).message())};
}

Failure invalidSource() {
    return {"admission", "invalid-source",
            "Only local paths, file URLs and data URLs are supported here"};
}

Failure notRegular() { return {"open", "unreadable", "Source is not a regular file"}; }
} // namespace

CaptureResult captureSource(const QUrl &url) {
    if (url.scheme() == "data")
        return CapturedSource{url};
    auto path = localPath(url);
    if (path.isEmpty())
        return invalidSource();
    // Freeze the working directory, but let the kernel resolve symlinks and
    // `..` in their original order both here and when staging opens the path.
    if (!path.startsWith('/'))
        path = QDir::currentPath() + '/' + path;
    auto name = QFile::encodeName(path);
    struct stat info{};
    if (::stat(name.constData(), &info) != 0)
        return unreadable("Cannot stat source", errno);
    if (!S_ISREG(info.st_mode))
        return notRegular();
    if (::faccessat(AT_FDCWD, name.constData(), R_OK, AT_EACCESS) != 0)
        return unreadable("Cannot read source", errno);
    return CapturedSource{{}, std::move(name), info};
}

std::variant<OwnedSource, Failure> captureOwnedSource(const QUrl &url, SourceLimit limit) {
    if (url.scheme() == "data")
        return OwnedSource{url, {}, {}, limit};
    const auto path = localPath(url);
    if (path.isEmpty())
        return invalidSource();
    Fd fd(::open(QFile::encodeName(path).constData(), OpenFlags));
    if (!fd)
        return unreadable("Cannot open source", errno);
    struct stat info{};
    if (::fstat(fd.get(), &info) != 0)
        return unreadable("Cannot stat source", errno);
    if (!S_ISREG(info.st_mode))
        return notRegular();
    if (limit == SourceLimit::Strict && info.st_size > MaxSourceBytes)
        return Failure{"admission", "too-large", "Source exceeds 256 MiB"};
    return OwnedSource{{}, std::move(fd), info, limit};
}

namespace {
bool sameContentStat(const struct stat &a, const struct stat &b) {
    return a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
           a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

bool sameCtime(const struct stat &a, const struct stat &b) {
    return a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

bool sameFileRevision(const struct stat &a, const struct stat &b) {
    return S_ISREG(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
           sameContentStat(a, b) && sameCtime(a, b);
}

QByteArray fileRevision(const struct stat &info) {
    const auto number = [](auto value) { return QByteArray::number(value); };
    return "file/" + number(info.st_dev) + '/' + number(info.st_ino) + '/' + number(info.st_size) +
           '/' + number(info.st_mtim.tv_sec) + '/' + number(info.st_mtim.tv_nsec) + '/' +
           number(info.st_ctim.tv_sec) + '/' + number(info.st_ctim.tv_nsec);
}

QByteArray byteRevision(const QByteArray &bytes) {
    return "bytes/" + QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

OpenedSource snapshotFile(Fd fd, const struct stat &info, SourceLimit limit, bool byIdentity) {
    const auto changed = byIdentity ? SourceChanged : "unreadable";
    struct stat before{};
    if (::fstat(fd.get(), &before))
        return {{}, {}, unreadable("Cannot stat opened source", errno)};
    // Rename/unlink can change ctime without changing an explicit job's
    // already-owned file. A path-based request must match its whole key.
    if (!(byIdentity ? sameFileRevision(info, before) : sameContentStat(info, before)))
        return fail("open", changed, "Source was modified before snapshot");
    auto identity = fileRevision(info);
    // A disk video can be arbitrarily large. Only the helper identifies and
    // streams over-limit files; it never sends an unsealed input to an image
    // reader. The persistent store already skips hashing over-limit inputs.
    if (info.st_size > MaxSourceBytes)
        return {std::move(fd), std::move(identity), {}, info};
    auto snapshot = newMemfd("imvqml-file-source");
    if (!snapshot)
        return fail("open", "unreadable", "Could not create a source snapshot");
    char block[64 * 1024];
    qint64 position = 0;
    for (; position < info.st_size;) {
        const auto count =
            ::pread(fd.get(), block, qMin<qint64>(sizeof block, info.st_size - position), position);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0 || !writeAll(snapshot.get(), block, count, position))
            break;
        position += count;
    }
    struct stat after{};
    // Retention permits the producer to unlink throughout the copy. That can
    // change ctime alone. In-place edits are outside the caller's contract.
    if (::fstat(fd.get(), &after))
        return {{}, {}, unreadable("Cannot stat opened source", errno)};
    if (!sameContentStat(before, after) ||
        (limit == SourceLimit::Decode && !sameCtime(before, after)))
        return fail("open", changed, "Source was modified during snapshot");
    if (position != info.st_size || ::fcntl(snapshot.get(), F_ADD_SEALS, MemfdSeals) < 0)
        return fail("open", "unreadable", "Could not seal the source snapshot");
    return {std::move(snapshot), std::move(identity), {}, info};
}

OpenedSource materialize(const SourceInput &input) {
    if (const auto *bytes = std::get_if<QByteArray>(&input))
        return openSource(*bytes);
    const auto &source = std::get<CapturedSource>(input);
    if (source.path.isEmpty())
        return openData(source.data, SourceLimit::Decode);
    Fd fd(::open(source.path.constData(), OpenFlags));
    if (!fd) {
        const int error = errno;
        struct stat current{};
        if (error == ENOENT || error == ENOTDIR || error == ELOOP ||
            (::stat(source.path.constData(), &current) == 0 &&
             !sameFileRevision(source.file, current)))
            return fail("open", SourceChanged, "Source path changed before snapshot");
        return {{}, {}, unreadable("Cannot open source", error)};
    }
    return snapshotFile(std::move(fd), source.file, SourceLimit::Decode, true);
}

OpenedSource materialize(OwnedSource source) {
    if (!source.fd)
        return openData(source.data, source.limit);
    return snapshotFile(std::move(source.fd), source.file, source.limit, false);
}
} // namespace

QByteArray sourceRevision(const SourceInput &input) {
    if (auto *bytes = std::get_if<QByteArray>(&input))
        return byteRevision(*bytes);
    const auto &captured = std::get<CapturedSource>(input);
    if (captured.path.isEmpty()) {
        // Identify the immutable encoded input, not a decoded byte snapshot.
        // Differently encoded URLs can still share the content-based disk cache.
        return "data/" +
               QCryptographicHash::hash(captured.data.toEncoded(), QCryptographicHash::Sha256)
                   .toHex();
    }
    return fileRevision(captured.file);
}

OpenedSource openSource(const QUrl &url) {
    auto source = captureOwnedSource(url);
    if (const auto *error = std::get_if<Failure>(&source))
        return {{}, {}, *error};
    return materialize(std::get<OwnedSource>(std::move(source)));
}

OpenedSource openSource(const QByteArray &bytes) {
    if (bytes.size() > MaxSourceBytes &&
        !videoDemuxer(QByteArrayView(bytes).left(VideoSignatureBytes)))
        return fail("admission", "too-large", "Source exceeds 256 MiB");
    auto fd = newMemfd("imvqml-source");
    if (!fd || !writeAll(fd.get(), bytes.constData(), bytes.size()) ||
        ::fcntl(fd.get(), F_ADD_SEALS, MemfdSeals) < 0)
        return fail("open", "unreadable", "Could not materialize the immutable byte source");
    return {std::move(fd), byteRevision(bytes), {}};
}

std::shared_ptr<void> prepareSource(StagingInput &input, SourceReady ready) {
    auto &service = sourceWorker();
    constexpr int SourceCapacity = 4;
    if (service.outstanding >= SourceCapacity)
        return {};
    auto task = std::shared_ptr<SourceTask>(new SourceTask{std::move(input), std::move(ready)});
    ++service.outstanding;
    service.pool.start([owner = &service, weak = std::weak_ptr(task)] {
        const auto task = weak.lock();
        OpenedSource result;
        if (task && task->live) {
            result = std::visit([](auto &&source) { return materialize(std::move(source)); },
                                std::move(task->input));
            task->input = StagingInput{};
        }
        QMetaObject::invokeMethod(
            owner,
            [owner, task, result = std::move(result)]() mutable {
                --owner->outstanding;
                if (task && task->live)
                    task->ready(std::move(result));
                emit owner->capacityReleased();
            },
            Qt::QueuedConnection);
    });
    return {task.get(), [task = std::move(task)](void *) { task->live = false; }};
}

void onSourceCapacity(QObject *receiver, std::function<void()> released) {
    QObject::connect(&sourceWorker(), &SourceWorker::capacityReleased, receiver,
                     std::move(released));
}

Pool &decoderPool() {
    static QPointer<Pool> pool;
    if (!pool)
        pool = new Pool(QCoreApplication::instance());
    return *pool;
}

Pool::Ticket submitDecode(Pool &pool, Fd input, DecodeSpec spec,
                          std::function<void(Decoded)> done) {
    if (!input || !spec.valid())
        return {Pool::Admission::Invalid};
    Frame frame{Kind::Request, 0, encode(spec), {}};
    frame.fds.emplace_back(std::move(input));
    auto output = std::make_shared<Fd>();
    if (spec.mode != DecodeSpec::Inspect) {
        *output = newPixelOutput(spec);
        if (!*output)
            return {Pool::Admission::Invalid};
        auto sendFd = duplicateSource(*output);
        if (!sendFd)
            return {Pool::Admission::Invalid};
        frame.fds.emplace_back(std::move(sendFd));
    }
    return pool.submit(
        std::move(frame),
        std::chrono::milliseconds(spec.mode >= DecodeSpec::Animation ? AnimationDeadlineMs
                                                                     : StillDeadlineMs),
        [done = std::move(done), output](JobReply reply) {
            if (reply.error) {
                done({{}, {}, std::move(reply.error)});
                return;
            }
            DecodeReport report;
            if (!decode(reply.frame.body, report)) {
                done({{}, {}, {"helper", "protocol-error", "Invalid decoder response"}});
                return;
            }
            if (report.code != DecodeCode::Ok) {
                done({{}, {}, translate(report.code, std::move(report.detail))});
                return;
            }
            Decoded result{std::move(report.source),
                           {},
                           {},
                           {},
                           report.layout == DecodeReport::Stream,
                           report.delay};
            if (*output) {
                const auto bytes = report.outputBytes();
                auto *pixels = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, output->get(), 0);
                if (pixels == MAP_FAILED) {
                    done({{}, {}, {"decode", "output-failed", "Could not map sealed pixels"}});
                    return;
                }
                Mapping mapping(static_cast<const uchar *>(pixels),
                                [pixels, bytes](const uchar *) { ::munmap(pixels, bytes); });
                if (report.layout == DecodeReport::Batch) {
                    result.animation = {mapping, report.output, result.source.frames};
                    result.pixels = result.animation.frame(0);
                } else {
                    result.pixels = imageView(mapping, report.output, 0);
                }
            }
            done(std::move(result));
        },
        [spec, output](const Frame &response) {
            DecodeReport report;
            if (!response.fds.empty() || !decode(response.body, report))
                return false;
            if (report.code != DecodeCode::Ok)
                return true;
            if (spec.mode == DecodeSpec::Inspect)
                return report.layout == DecodeReport::Single && report.output == QSize(0, 0);
            if (spec.mode != DecodeSpec::Animation && report.layout != DecodeReport::Single)
                return false;
            if (spec.mode == DecodeSpec::FrameAt &&
                (!report.delay || spec.page >= report.source.frames))
                return false;
            return report.output.width() <= spec.bounds.width() &&
                   report.output.height() <= spec.bounds.height() &&
                   sealedOutput(output->get(), report.outputBytes());
        });
}

QVariantMap asMap(const SourceInfo &source) {
    return {{"format", source.format},
            {"width", source.size.width()},
            {"height", source.size.height()},
            {"frames", source.frames},
            {"loop", source.loop}};
}

QVariantMap asMap(const Failure &failure) {
    return {{"stage", failure.stage}, {"code", failure.code}, {"detail", failure.detail}};
}
} // namespace Imv

#include "decode-client.moc"
