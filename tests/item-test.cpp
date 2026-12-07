// SPDX-License-Identifier: LGPL-3.0-only
#include "decode-client.h"
#include "image-node.h"
#include "image-pipeline.h"
#include <QBuffer>
#include <QColor>
#include <QFile>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QtTest>
#include <array>
#include <dirent.h>
#include <imvqml/imvimagejob.h>

class ItemTest : public QObject {
    Q_OBJECT
private slots:
    void display();
    void missingSource();
    void transientProvider_data();
    void transientProvider();
    void transientProviderJob();
    void transientProviderRenderUnderLoad();
    void explicitQueueFull();
    void transientAsyncProviderJob();
    void masks();
    void coverGeometry_data();
    void coverGeometry();
    void tile_data();
    void tile();
    void sharedTextureFiltering();
    void alphaTint();
    void tintGeometry();
    void firstFramePreview();
    void textureOutcome();
    void idleBatchBacking();
    void burst();
    void displayAdmission();
    void idleDescriptors();
    void replacedBeforeStaging();
    void animation();
    void cachePolicy();
};

class TestProvider : public QQuickImageProvider {
public:
    TestProvider() : QQuickImageProvider(Image) {}
    QImage requestImage(const QString &id, QSize *original, const QSize &requested) override {
        if (id != "yellow")
            return {};
        const QSize size = requested.isEmpty() ? QSize(64, 64) : requested;
        *original = size;
        QImage image(size, QImage::Format_RGBA8888);
        image.fill(Qt::yellow);
        return image;
    }
};

class BorrowingFactory : public QQuickTextureFactory {
public:
    explicit BorrowingFactory(uchar *storage) : m_storage(storage) {}
    // Return the slot to the provider when the factory's lease ends. Keep the
    // storage allocated so reading it after retirement fails deterministically.
    ~BorrowingFactory() override { std::fill_n(m_storage, textureByteCount(), uchar(0)); }
    QSGTexture *createTexture(QQuickWindow *) const override { return nullptr; }
    QSize textureSize() const override { return {64, 64}; }
    int textureByteCount() const override { return 64 * 64 * 4; }
    QImage image() const override {
        return QImage(m_storage, 64, 64, 64 * 4, QImage::Format_RGBA8888);
    }

private:
    uchar *const m_storage;
};

class TransientProvider : public QQuickImageProvider {
public:
    explicit TransientProvider(ImageType type) : QQuickImageProvider(type) { storage.fill(255); }
    void forget() {
        storage.fill(0);
        available = false;
    }
    QImage requestImage(const QString &, QSize *original, const QSize &) override {
        ++requests;
        onGuiThread = QThread::currentThread() == QCoreApplication::instance()->thread();
        *original = {64, 64};
        return available ? QImage(storage.data(), 64, 64, 64 * 4, QImage::Format_RGBA8888)
                         : QImage();
    }
    QPixmap requestPixmap(const QString &id, QSize *original, const QSize &requested) override {
        return QPixmap::fromImage(requestImage(id, original, requested));
    }
    QQuickTextureFactory *requestTexture(const QString &, QSize *original, const QSize &) override {
        ++requests;
        onGuiThread = QThread::currentThread() == QCoreApplication::instance()->thread();
        *original = {64, 64};
        if (!available)
            return nullptr;
        storage.fill(255);
        return new BorrowingFactory(storage.data());
    }
    int requests = 0;
    bool onGuiThread = false;

private:
    std::array<uchar, 64 * 64 * 4> storage;
    bool available = true;
};

class TransientResponse : public QQuickImageResponse {
public:
    explicit TransientResponse(QImage image) : m_image(std::move(image)) {}
    QQuickTextureFactory *textureFactory() const override {
        return QQuickTextureFactory::textureFactoryForImage(m_image);
    }
    void cancel() override {
        QMetaObject::invokeMethod(this, &TransientResponse::finished, Qt::QueuedConnection);
    }

private:
    QImage m_image;
};

class TransientAsyncProvider : public QQuickAsyncImageProvider {
public:
    QQuickImageResponse *requestImageResponse(const QString &, const QSize &) override {
        storage.fill(255);
        response =
            new TransientResponse(QImage(storage.data(), 16, 16, 16 * 4, QImage::Format_RGBA8888));
        return response;
    }
    void deliver() {
        response->finished();
        storage.fill(0);
    }
    QPointer<TransientResponse> response;

private:
    std::array<uchar, 16 * 16 * 4> storage;
};

void ItemTest::transientProvider_data() {
    QTest::addColumn<int>("type");
    QTest::newRow("Image") << int(QQuickImageProvider::Image);
    QTest::newRow("Pixmap") << int(QQuickImageProvider::Pixmap);
    QTest::newRow("Texture") << int(QQuickImageProvider::Texture);
}

void ItemTest::transientProvider() {
    QFETCH(int, type);
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    auto *provider = new TransientProvider(QQuickImageProvider::ImageType(type));
    engine.addImageProvider("transient", provider);
    QQmlComponent component(&engine);
    component.setData(R"(
import QtQuick
import ImvQml
Window {
    width: 128; height: 128; color: "blue"
    ImvImage { objectName: "preview" }
}
)",
                      QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> root(component.create());
    auto *window = qobject_cast<QQuickWindow *>(root.get());
    auto *item = window ? window->findChild<Imv::ImvImage *>("preview") : nullptr;
    QVERIFY(item);
    item->setSource(QUrl("image://transient/once"));
    provider->forget();
    item->setSize({32, 32});
    window->show();
    QTRY_VERIFY(window->isExposed());
    const auto pixel = [window](int x, int y) {
        const auto frame = window->grabWindow();
        const auto scale = frame.devicePixelRatio();
        return frame.isNull() ? QColor() : frame.pixelColor(qRound(x * scale), qRound(y * scale));
    };
    QTRY_COMPARE_WITH_TIMEOUT(pixel(16, 16), QColor(Qt::white), 1500);
    item->setSize({64, 64});
    item->setFillMode(Imv::ImvImage::Cover);
    QTRY_COMPARE_WITH_TIMEOUT(pixel(48, 48), QColor(Qt::white), 1500);
    QTRY_COMPARE(item->status(), Imv::ImvImage::Ready);
    QCOMPARE(provider->requests, 1);
    QVERIFY(provider->onGuiThread);
}

void ItemTest::transientProviderJob() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    auto *provider = new TransientProvider(QQuickImageProvider::Texture);
    engine.addImageProvider("transient", provider);
    QQmlComponent component(&engine);
    component.setData("import ImvQml\nImvImageJob {}", QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> root(component.create());
    auto *job = qobject_cast<Imv::ImvImageJob *>(root.get());
    QVERIFY(job);
    QSignalSpy done(job, &Imv::ImvImageJob::finished);
    const auto url = QUrl("image://transient/once");
    const int inspect = job->inspect(url);
    const int sample = job->sample(url, 8, 8);
    provider->forget();
    QVERIFY(inspect > 0 && sample > 0);
    QVERIFY(done.isEmpty());
    QTRY_COMPARE(done.size(), 2);
    QCOMPARE(done[0][0].toInt(), inspect);
    QCOMPARE(done[1][0].toInt(), sample);
    const auto info = done[0][1].toMap();
    QCOMPARE(info.value("stage").toString(), QString("complete"));
    QCOMPARE(info.value("sourceInfo").toMap().value("width").toInt(), 64);
    QCOMPARE(done[1][1].toMap().value("rgba").toByteArray(), QByteArray(8 * 8 * 4, char(255)));
    QCOMPARE(provider->requests, 2);
    QVERIFY(provider->onGuiThread);
}

void ItemTest::transientAsyncProviderJob() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    auto *provider = new TransientAsyncProvider;
    engine.addImageProvider("transient", provider);
    QQmlComponent component(&engine);
    component.setData("import ImvQml\nImvImageJob {}", QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> root(component.create());
    auto *job = qobject_cast<Imv::ImvImageJob *>(root.get());
    QVERIFY(job);
    QSignalSpy done(job, &Imv::ImvImageJob::finished);
    const auto url = QUrl("image://transient/once");
    const int id = job->sample(url, 8, 8);
    QVERIFY(id > 0 && provider->response);
    const int still = job->sample(QUrl::fromLocalFile(IMV_FIXTURES "/palette.png"), 8, 8);
    QVERIFY(still > 0);
    provider->deliver();
    QVERIFY(done.isEmpty());
    QTRY_COMPARE(done.size(), 2);
    for (const auto &reply : done) {
        const int ticket = reply[0].toInt();
        QVERIFY(ticket == id || ticket == still);
        QVERIFY(reply[1].toMap().value("code").toString().isEmpty());
        if (ticket == id)
            QCOMPARE(reply[1].toMap().value("rgba").toByteArray(),
                     QByteArray(8 * 8 * 4, char(255)));
    }
    QTRY_VERIFY(!provider->response);
    const int cancelled = job->sample(url, 8, 8);
    QVERIFY(cancelled > 0 && provider->response);
    QVERIFY(job->cancel(cancelled));
    QTRY_COMPARE(done.size(), 3);
    QCOMPARE(done[2][0].toInt(), cancelled);
    QCOMPARE(done[2][1].toMap().value("code").toString(), QString("cancelled"));
    QTRY_VERIFY(!provider->response);
}

void ItemTest::transientProviderRenderUnderLoad() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    auto *provider = new TransientProvider(QQuickImageProvider::Texture);
    engine.addImageProvider("transient", provider);
    QQmlComponent component(&engine);
    component.setData("import ImvQml\nImvImageJob {}", QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> root(component.create());
    auto *job = qobject_cast<Imv::ImvImageJob *>(root.get());
    QVERIFY(job);
    QSignalSpy done(job, &Imv::ImvImageJob::finished);
    const auto file = QUrl::fromLocalFile(IMV_FIXTURES "/palette.png");
    auto &pool = Imv::decoderPool();
    QTRY_COMPARE(pool.idleSlots(), 2);
    // Submit two jobs before occupying both actual pool slots, without
    // yielding to preparation or decode replies.
    QVERIFY(job->inspect(file) > 0);
    QVERIFY(job->sample(file, 8, 8) > 0);
    for (int i = 0; i < 2; ++i) {
        const auto blocker =
            Imv::submitDecode(pool, Imv::openSource(file).fd, {}, [](Imv::Decoded) {});
        QCOMPARE(blocker.status, Imv::Pool::Admission::Accepted);
    }
    QCOMPARE(pool.capacity(), Imv::Pool::Admission::Busy);
    QTemporaryDir outputs;
    QVERIFY(outputs.isValid());
    const auto url = QUrl("image://transient/once");
    QHash<int, QString> rendered;
    for (int i = 0; i < 9; ++i) {
        const auto path = outputs.filePath(QString::number(i) + ".png");
        const int ticket = job->render(url, 8, 8, QUrl::fromLocalFile(path));
        QVERIFY2(ticket > 0, qPrintable(QString("render returned %1").arg(ticket)));
        QVERIFY(!rendered.contains(ticket));
        rendered.insert(ticket, path);
    }
    QCOMPARE(provider->requests, 9);
    provider->forget();
    QVERIFY(done.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 11, 6000);
    for (const auto &reply : done) {
        const auto value = reply[1].toMap();
        QVERIFY2(value.value("code").toString().isEmpty(),
                 qPrintable(value.value("detail").toString()));
        if (const auto path = rendered.take(reply[0].toInt()); !path.isEmpty()) {
            const QImage image(path);
            QCOMPARE(image.size(), QSize(8, 8));
            QCOMPARE(image.pixelColor(4, 4), QColor(Qt::white));
        }
    }
    QVERIFY(rendered.isEmpty());
}

void ItemTest::explicitQueueFull() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    auto *provider = new TransientProvider(QQuickImageProvider::Texture);
    engine.addImageProvider("transient", provider);
    QQmlComponent component(&engine);
    component.setData("import ImvQml\nImvImageJob {}", QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    const std::unique_ptr<QObject> root(component.create());
    auto *job = qobject_cast<Imv::ImvImageJob *>(root.get());
    QVERIFY(job);
    QSignalSpy done(job, &Imv::ImvImageJob::finished);
    const auto url = QUrl("image://transient/once");
    QList<int> tickets;
    for (int i = 0; i < Imv::ImagePipeline::QueueLimit; ++i) {
        const int ticket = job->inspect(url);
        QVERIFY(ticket > 0);
        tickets.append(ticket);
    }
    QCOMPARE(job->inspect(url), -2);
    QCOMPARE(provider->requests, Imv::ImagePipeline::QueueLimit);
    QVERIFY(job->cancel(tickets.takeLast()));
    const int admitted = job->inspect(url);
    QVERIFY(admitted > 0);
    QCOMPARE(provider->requests, Imv::ImagePipeline::QueueLimit + 1);
    tickets.append(admitted);
    for (const int id : tickets)
        QVERIFY(job->cancel(id));
    QVERIFY(done.isEmpty());
    QTRY_COMPARE(done.size(), Imv::ImagePipeline::QueueLimit + 1);
    for (const auto &reply : done)
        QCOMPARE(reply[1].toMap().value("code").toString(), "cancelled");
}

void ItemTest::missingSource() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Imv::ImvImage item;
    QList<Imv::ImvImage::Status> states;
    connect(&item, &Imv::ImvImage::statusChanged, this, [&] { states.append(item.status()); });
    item.setSource(QUrl::fromLocalFile(dir.filePath("missing.png")));
    QCOMPARE(item.status(), Imv::ImvImage::Failed);
    QCOMPARE(item.errorStage(), "open");
    QCOMPARE(item.errorCode(), "unreadable");
    QVERIFY(!item.errorDetail().isEmpty());
    QQuickWindow window;
    item.setParentItem(window.contentItem());
    item.setSize({20, 20});
    item.setFillMode(Imv::ImvImage::Cover);
    window.show();
    QTRY_VERIFY(window.isExposed());
    QCoreApplication::processEvents();
    QCOMPARE(states, QList{Imv::ImvImage::Failed});
}

void ItemTest::display() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    engine.addImageProvider("test", new TestProvider);
    QQmlComponent component(&engine);
    component.setData(R"(
import QtQuick
import ImvQml
Window {
    width: 320; height: 200; color: "#0000ff"
    ImvImage { objectName: "first"; width: 32; height: 32; smooth: false }
    ImvImage { objectName: "second"; x: 64; width: 32; height: 32; smooth: false }
}
)",
                      QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> root(component.create());
    auto *window = qobject_cast<QQuickWindow *>(root.get());
    QVERIFY(window);
    const auto item = [&](const char *name) { return window->findChild<QQuickItem *>(name); };
    const auto first = qobject_cast<Imv::ImvImage *>(item("first"));
    const auto second = qobject_cast<Imv::ImvImage *>(item("second"));
    QVERIFY(first && second);
    const auto decoded = Imv::imagePipeline().submissions();
    const auto uploaded = Imv::textureUploads();
    QSignalSpy outcomes(first, &Imv::ImvImage::errorChanged);
    const auto source = QUrl::fromLocalFile(IMV_FIXTURES "/palette.png");
    first->setSource(QUrl::fromLocalFile(IMV_FIXTURES "/garbage"));
    first->setSource(source);
    second->setSource(source);
    window->show();
    QTRY_VERIFY(window->isExposed());
    QSignalSpy presentations(window, &QQuickWindow::frameSwapped);
    const auto pixel = [window](int x, int y) {
        const auto frame = window->grabWindow();
        if (frame.isNull())
            return QColor();
        const auto scale = frame.devicePixelRatio();
        return frame.pixelColor(qRound(x * scale), qRound(y * scale));
    };
    QTRY_COMPARE(pixel(8, 16), QColor(Qt::red));
    QCOMPARE(pixel(24, 16), QColor(Qt::green));
    QCOMPARE(pixel(72, 16), QColor(Qt::red));
    QCOMPARE(pixel(8, 4), QColor(Qt::blue));
    QTRY_COMPARE(first->status(), Imv::ImvImage::Ready);
    QTRY_COMPARE(second->status(), Imv::ImvImage::Ready);
    QTRY_VERIFY(!presentations.isEmpty());
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
    QCOMPARE(Imv::textureUploads(), uploaded + 1);
    QVERIFY(outcomes.isEmpty());

    first->setWidth(33);
    QCOMPARE(pixel(8, 16), QColor(Qt::red));
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);

    first->setWidth(64);
    first->setHeight(64);
    QTRY_COMPARE(pixel(48, 32), QColor(Qt::green));
    QTRY_COMPARE(first->status(), Imv::ImvImage::Ready);
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 2);
    QCOMPARE(Imv::textureUploads(), uploaded + 2);
    first->setMask(Imv::ImvImage::Circle);
    // (1.5, 17.5) is in the contained image but outside a radius-32 circle.
    QTRY_COMPARE(pixel(1, 17), QColor(Qt::blue));
    QCOMPARE(pixel(48, 32), QColor(Qt::green));
    first->setMask(Imv::ImvImage::Rounded);
    first->setRadius(16);
    first->setFillMode(Imv::ImvImage::Cover);
    QTRY_COMPARE(pixel(48, 4), QColor(Qt::green));
    QCOMPARE(pixel(1, 1), QColor(Qt::blue));
    first->setMask(Imv::ImvImage::NoMask);
    first->setFillMode(Imv::ImvImage::Stretch);
    QTRY_COMPARE(pixel(1, 1), QColor(Qt::red));

    QFile file(IMV_FIXTURES "/palette.svg");
    QVERIFY(file.open(QIODevice::ReadOnly));
    second->setBytes(file.readAll());
    QTRY_COMPARE(second->sourceInfo().value("format").toString(), "svg");
    QCOMPARE(pixel(72, 16), QColor(Qt::red));
    second->setSource(QUrl("image://test/yellow"));
    QTRY_COMPARE(second->status(), Imv::ImvImage::Ready);
    QCOMPARE(pixel(72, 16), QColor(Qt::yellow));
    second->setSource(QUrl("https://invalid.example/never-fetched"));
    QTRY_COMPARE(second->errorCode(), "invalid-source");
    QTRY_COMPARE(pixel(72, 16), QColor(Qt::blue));

    const auto beforeHit = Imv::imagePipeline().submissions();
    const auto beforeReuse = Imv::textureUploads();
    second->setSource(source);
    QTRY_COMPARE(second->status(), Imv::ImvImage::Ready);
    QCOMPARE(pixel(72, 16), QColor(Qt::red));
    QCOMPARE(Imv::imagePipeline().submissions(), beforeHit);
    QCOMPARE(Imv::textureUploads(), beforeReuse);
}

void ItemTest::masks() {
    QQuickWindow window;
    window.resize(128, 96);
    window.setColor(Qt::blue);
    Imv::ImvImage item(window.contentItem());
    item.setSize({96, 64});
    item.setFillMode(Imv::ImvImage::Stretch);
    item.setSmooth(false);
    QImage source(96, 64, QImage::Format_RGBA8888);
    source.fill(Qt::red);
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    item.setBytes(encoded.data());
    window.show();
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    const auto sample = [&] {
        const QImage frame = window.grabWindow();
        if (frame.isNull())
            return QString("no frame");
        const qreal dpr = frame.devicePixelRatio();
        const auto at = [&](int x, int y) {
            return frame.pixelColor(qRound(x * dpr), qRound(y * dpr));
        };
        bool blended = false;
        for (int y = 0; y < 31; ++y) {
            for (int x = 0; x < 48; ++x) {
                const auto p = at(x, y);
                blended = blended || (p.red() > 8 && p.blue() > 8 && p.green() < 8);
            }
        }
        return QString("%1 %2 %3 %4 %5 edge=%6")
            .arg(at(1, 1).name(), at(94, 1).name(), at(1, 62).name(), at(94, 62).name(),
                 at(48, 32).name(), QString::number(blended));
    };
    const QString square("#ff0000 #ff0000 #ff0000 #ff0000 #ff0000 edge=0");
    const QString clipped("#0000ff #0000ff #0000ff #0000ff #ff0000 edge=1");
    QTRY_COMPARE(sample(), square);
    item.setMask(Imv::ImvImage::Circle);
    QTest::qWait(120);
    const auto circle = sample();
    item.setMask(Imv::ImvImage::Rounded);
    item.setRadius(20);
    QTest::qWait(120);
    const auto rounded = sample();
    qInfo() << "graphics API" << window.rendererInterface()->graphicsApi() << "circle" << circle
            << "rounded" << rounded;
    QCOMPARE(circle + '|' + rounded, clipped + '|' + clipped);
    item.setRadius(0);
    QTRY_COMPARE(sample(), square);
}

void ItemTest::coverGeometry_data() {
    QTest::addColumn<bool>("panoramic");
    QTest::newRow("fractional-texel") << false;
    QTest::newRow("downscaled-panorama") << true;
}

void ItemTest::coverGeometry() {
    QFETCH(bool, panoramic);
    using Imv::ImvImage;
    QQuickWindow window;
    window.resize(480, 320);
    window.setColor(Qt::red);
    ImvImage item(window.contentItem());
    item.setFillMode(ImvImage::Cover);

    QImage source(panoramic ? QSize(2401, 253) : QSize(60, 45), QImage::Format_RGB32);
    source.fill(Qt::white);
    const int edge = panoramic ? 1311 : 20;
    for (int y = 0; y < source.height(); ++y)
        for (int x = 0; x < source.width(); ++x)
            if ((panoramic ? x : y) < edge)
                source.setPixelColor(x, y, Qt::black);
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    const QSize initial = panoramic ? QSize(480, 240) : QSize(480, 320);
    item.setSize(initial);
    item.setBytes(encoded.data());
    window.show();
    QTRY_VERIFY(window.isExposed());
    // The small image scales 8x; a 2.5-texel crop puts the unresized
    // boundary at y=140. The panorama needs downsampling but must retain
    // detail in the narrow central strip, including after an aspect resize.
    const auto resized = initial + QSize(panoramic ? 30 : 68, -12);
    for (const auto viewport : {initial, initial + QSize(2, 0), resized}) {
        QSignalSpy status(&item, &ImvImage::statusChanged);
        item.setSize(viewport);
        if (viewport == resized) {
            // Loading starts in a later polish pass. Ready may still refer
            // to the previous texture immediately after the resize.
            QTRY_VERIFY(!status.isEmpty());
        }
        QTRY_COMPARE(item.status(), ImvImage::Ready);
        const auto capture = item.grabToImage(viewport);
        QVERIFY(capture);
        QTRY_VERIFY(!capture->image().isNull());
        const auto frame = capture->image();
        QCOMPARE(frame.size(), viewport);
        const auto scale = qMax(qreal(viewport.width()) / source.width(),
                                qreal(viewport.height()) / source.height());
        const int span = panoramic ? viewport.width() : viewport.height();
        const int normal = panoramic ? viewport.height() / 2 : viewport.width() / 2;
        const qreal expected =
            span / 2.0 + (edge - (panoramic ? source.width() : source.height()) / 2.0) * scale;
        const auto sample = [&](int p) {
            return (panoramic ? frame.pixelColor(p, normal) : frame.pixelColor(normal, p)).green();
        };
        qreal crossing = -1;
        for (int p = 0; p + 1 < span; ++p) {
            const int a = sample(p), b = sample(p + 1);
            if (a <= 127 && b >= 128) {
                crossing = p + 0.5 + (127.5 - a) / (b - a);
                break;
            }
        }
        QVERIFY2(qAbs(crossing - expected) <= 0.5,
                 qPrintable(QString("Cover edge at %1x%2: observed %3, expected %4")
                                .arg(viewport.width())
                                .arg(viewport.height())
                                .arg(crossing)
                                .arg(expected)));
        // An uncropped fit into the viewport can pass the crossing check
        // but severely blur the panorama's narrow visible region.
        if (panoramic) {
            QCOMPARE(sample(qFloor(expected) - 3), 0);
            QCOMPARE(sample(qCeil(expected) + 3), 255);
        }
    }
}

void ItemTest::tile_data() {
    QTest::addColumn<QSize>("nativeSize");
    QTest::newRow("tiny") << QSize(2, 2);
    QTest::newRow("large") << QSize(301, 241);
}

void ItemTest::tile() {
    QFETCH(QSize, nativeSize);
    using Imv::ImvImage;
    QQuickWindow window;
    window.resize(600, 350);
    window.setColor(Qt::black);
    QQuickItem layer(window.contentItem());
    ImvImage first(&layer), second(window.contentItem());
    first.setSize({125, 87});
    second.setPosition({267, 0});
    second.setSize({331, 341});
    // Resolve the public enum by name so the unchanged implementation can
    // run the same pixel comparison instead of just failing to compile.
    const int tile = QMetaEnum::fromType<ImvImage::FillMode>().keyToValue("Tile");
    QImage source(nativeSize, QImage::Format_RGBA8888);
    for (int y = 0; y < source.height(); ++y) {
        for (int x = 0; x < source.width(); ++x) {
            const QColor quadrants[] = {Qt::red, Qt::green, QColor(0, 0, 255, 128),
                                        Qt::transparent};
            source.setPixelColor(
                x, y, quadrants[(x >= source.width() / 2) + 2 * (y >= source.height() / 2)]);
        }
    }
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    const auto decoded = Imv::imagePipeline().submissions();
    const auto uploaded = Imv::textureUploads();
    for (auto *item : {&first, &second}) {
        item->setAnimate(false);
        item->setSmooth(false);
        item->setFillMode(tile < 0 ? ImvImage::Stretch : ImvImage::FillMode(tile));
        item->setBytes(encoded.data());
    }
    window.show();
    QTRY_VERIFY(window.isExposed());
    QTRY_COMPARE(first.status(), ImvImage::Ready);
    QTRY_COMPARE(second.status(), ImvImage::Ready);
    const auto api = window.rendererInterface()->graphicsApi();
    qInfo() << "graphics API" << api;
    if (qEnvironmentVariable("QT_QUICK_BACKEND") == "software")
        QCOMPARE(api, QSGRendererInterface::Software);
    else
        QVERIFY(QSGRendererInterface::isApiRhiBased(api));
    const auto comparePixels = [&](const ImvImage &item) {
        const auto frame = window.grabWindow();
        if (frame.isNull())
            return QString("no frame");
        const auto dpr = qreal(frame.width()) / window.width();
        const int left = qRound(item.x() * dpr);
        const QSize size(qRound(item.width() * dpr), qRound(item.height() * dpr));
        if (!frame.rect().contains(QRect(QPoint(left, 0), size)))
            return QString("item extent is outside the captured window");
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                const auto src = source.pixelColor(int((x + 0.5) / dpr) % source.width(),
                                                   int((y + 0.5) / dpr) % source.height());
                const QColor expected(src.red() * src.alpha() / 255,
                                      src.green() * src.alpha() / 255,
                                      src.blue() * src.alpha() / 255);
                const auto actual = frame.pixelColor(left + x, y);
                if (actual != expected)
                    return QString("(%1,%2) expected %3, got %4")
                        .arg(x)
                        .arg(y)
                        .arg(expected.name(), actual.name());
            }
        }
        return QString();
    };
    QTRY_COMPARE(comparePixels(first), QString());
    QCOMPARE(comparePixels(second), QString());
    QVERIFY(tile >= 0);
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
    QCOMPARE(Imv::textureUploads(), uploaded + 1);
    first.setSize({263, 331});
    QTRY_COMPARE(comparePixels(first), QString());
    QCOMPARE(comparePixels(second), QString());
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
    QCOMPARE(Imv::textureUploads(), uploaded + 1);

    layer.setSize({1, 1});
    layer.setClip(true);
    layer.setOpacity(0.5);
    const auto composited = [&](int logicalX) {
        const auto frame = window.grabWindow();
        const auto dpr = qreal(frame.width()) / window.width();
        return frame.isNull() ? QColor() : frame.pixelColor(qRound(logicalX * dpr), 0);
    };
    QTRY_VERIFY(qAbs(composited(0).red() - 128) <= 1);
    QTRY_COMPARE(composited(2), QColor(Qt::black));
    QCOMPARE(comparePixels(second), QString());

    layer.setOpacity(1);
    layer.setClip(false);
    first.setMask(ImvImage::Rounded);
    first.setRadius(25);
    QTRY_COMPARE(composited(0), QColor(Qt::black));
    first.setMask(ImvImage::NoMask);
    QTRY_COMPARE(comparePixels(first), QString());
    QCOMPARE(Imv::textureUploads(), uploaded + 2);
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
}

void ItemTest::sharedTextureFiltering() {
    using Imv::ImvImage;
    QQuickWindow window;
    window.resize(96, 96);
    window.setColor(Qt::blue);
    ImvImage first(window.contentItem()), second(window.contentItem());
    second.setY(48);

    QImage source(2, 1, QImage::Format_RGB32);
    source.setPixelColor(0, 0, Qt::red);
    source.setPixelColor(1, 0, Qt::green);
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    const auto decoded = Imv::imagePipeline().submissions();
    const auto uploaded = Imv::textureUploads();
    for (auto *item : {&first, &second}) {
        item->setSize({64, 32});
        item->setFillMode(ImvImage::Stretch);
        item->setSmooth(false);
        item->setBytes(encoded.data());
    }
    window.show();
    QTRY_VERIFY(window.isExposed());
    QTRY_COMPARE(first.status(), ImvImage::Ready);
    QTRY_COMPARE(second.status(), ImvImage::Ready);
    const auto api = window.rendererInterface()->graphicsApi();
    qInfo() << "graphics API" << api;
    if (qEnvironmentVariable("QT_QUICK_BACKEND") == "software")
        QCOMPARE(api, QSGRendererInterface::Software);
    else
        QVERIFY(QSGRendererInterface::isApiRhiBased(api));

    const auto comparePixels = [&](bool firstSmooth, bool secondSmooth) {
        const auto frame = window.grabWindow();
        if (frame.isNull())
            return QString("no frame");
        const auto xScale = qreal(frame.width()) / window.width();
        const auto yScale = qreal(frame.height()) / window.height();
        for (const auto *item : {&first, &second}) {
            const bool smooth = item == &first ? firstSmooth : secondSmooth;
            const auto width = item->width();
            // The middle probes straddle the edge between the two texels.
            // The outside probes stay solid and check the new extent after resize.
            const qreal probes[] = {2, width * 3 / 8, width * 5 / 8, width - 2};
            const int green[] = {0, smooth ? 64 : 0, smooth ? 191 : 255, 255};
            for (int i = 0; i < 4; ++i) {
                const auto actual = frame.pixelColor(
                    qRound(probes[i] * xScale), qRound((item->y() + item->height() / 2) * yScale));
                const QColor expected(255 - green[i], green[i], 0);
                // Allow for subpixel sample placement and interpolation rounding.
                const int tolerance = smooth && i > 0 && i < 3 ? 8 : 0;
                if (qAbs(actual.red() - expected.red()) > tolerance ||
                    qAbs(actual.green() - expected.green()) > tolerance || actual.blue() != 0) {
                    return QString("%1 %2 at x=%3: expected %4, got %5")
                        .arg(item == &first ? "first" : "second", smooth ? "linear" : "nearest")
                        .arg(probes[i])
                        .arg(expected.name(), actual.name());
                }
            }
        }
        return QString();
    };
    QTRY_COMPARE(comparePixels(false, false), QString());
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
    QCOMPARE(Imv::textureUploads(), uploaded + 1);

    first.setSmooth(true);
    QTRY_COMPARE(comparePixels(true, false), QString());
    QCOMPARE(Imv::textureUploads(), uploaded + 1);

    first.setWidth(70); // Within decode hysteresis; the same texture must be reused.
    QTRY_COMPARE(comparePixels(true, false), QString());
    QCOMPARE(Imv::textureUploads(), uploaded + 1);

    first.setSmooth(false);
    QTRY_COMPARE(comparePixels(false, false), QString());
    QCOMPARE(Imv::textureUploads(), uploaded + 1);

    second.setSmooth(true);
    QTRY_COMPARE(comparePixels(false, true), QString());
    QCOMPARE(Imv::imagePipeline().submissions(), decoded + 1);
    QCOMPARE(Imv::textureUploads(), uploaded + 1);
}

void ItemTest::alphaTint() {
    QQuickWindow window;
    window.resize(96, 64);
    window.setColor(Qt::black);
    Imv::ImvImage item(window.contentItem());
    item.setSize({96, 64});
    item.setFillMode(Imv::ImvImage::Stretch);
    item.setSmooth(false);
    QImage source(96, 64, QImage::Format_RGBA8888);
    source.fill(Qt::red);
    for (int y = 0; y < source.height(); ++y) {
        for (int x = 32; x < source.width(); ++x)
            source.setPixelColor(x, y, QColor(255, 0, 0, x < 64 ? 128 : 0));
    }
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    item.setBytes(encoded.data());
    window.show();
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    const auto sample = [&] {
        const auto frame = window.grabWindow();
        if (frame.isNull())
            return QString("no frame");
        const auto dpr = frame.devicePixelRatio();
        const auto at = [&](int x) { return frame.pixelColor(qRound(x * dpr), qRound(32 * dpr)); };
        return QString("%1 %2 %3").arg(at(16).name(), at(48).name(), at(80).name());
    };
    const QString untinted("#ff0000 #800000 #000000");
    QTRY_COMPARE(sample(), untinted);
    const auto decodes = Imv::imagePipeline().submissions();
    const auto uploads = Imv::textureUploads();
    item.setProperty("tint", QColor(0, 255, 0, 128));
    QTRY_COMPARE_WITH_TIMEOUT(sample(), QString("#00ff00 #008000 #000000"), 1500);
    QVERIFY(item.setProperty("tint", QColor(Qt::blue)));
    QTRY_COMPARE_WITH_TIMEOUT(sample(), QString("#0000ff #000080 #000000"), 1500);
    QVERIFY(item.setProperty("tint", QColor(Qt::green)));
    QTRY_COMPARE_WITH_TIMEOUT(sample(), QString("#00ff00 #008000 #000000"), 1500);
    QCOMPARE(Imv::textureUploads(), uploads + 2);
    QVERIFY(item.setProperty("tint", QColor(Qt::transparent)));
    QTRY_COMPARE_WITH_TIMEOUT(sample(), untinted, 1500);
    QCOMPARE(Imv::textureUploads(), uploads + 2);
    QCOMPARE(Imv::imagePipeline().submissions(), decodes);
    QCOMPARE(item.status(), Imv::ImvImage::Ready);
    qInfo() << "graphics API" << window.rendererInterface()->graphicsApi();
}

void ItemTest::tintGeometry() {
    QQuickWindow window;
    window.resize(96, 96);
    window.setColor(Qt::black);
    Imv::ImvImage item(window.contentItem());
    item.setSize({96, 90});
    item.setSmooth(false);
    QImage source(96, 64, QImage::Format_RGBA8888);
    source.fill(Qt::red);
    for (int y = 0; y < 64; ++y) {
        for (int x = 32; x < 96; ++x)
            source.setPixelColor(x, y, QColor(255, 0, 0, x < 64 ? 128 : 0));
    }
    QBuffer encoded;
    QVERIFY(encoded.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&encoded, "PNG"));
    item.setBytes(encoded.data());
    item.setTint(Qt::green);
    window.show();
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    const auto sample = [&] {
        const auto frame = window.grabWindow();
        if (frame.isNull())
            return QString("no frame");
        // grabWindow metadata differs across render loops; measure its raster.
        const auto xScale = qreal(frame.width()) / window.width();
        const auto yScale = qreal(frame.height()) / window.height();
        const auto at = [&](int x, int y) {
            return frame.pixelColor(qRound(x * xScale), qRound(y * yScale)).name();
        };
        return QString("%1 %2 %3 %4 %5 %6")
            .arg(at(16, 10), at(16, 14), at(2, 20), at(16, 48), at(48, 48), at(80, 48));
    };
    const QString contained("#000000 #000000 #00ff00 #00ff00 #008000 #000000");
    QTRY_COMPARE(sample(), QString("#000000 #00ff00 #00ff00 #00ff00 #008000 #000000"));
    const auto uploads = Imv::textureUploads();
    const auto decodes = Imv::imagePipeline().submissions();
    item.setHeight(96); // Within decode hysteresis; layout still changes.
    QTRY_COMPARE(sample(), contained);
    QCOMPARE(Imv::textureUploads(), uploads);
    item.setMask(Imv::ImvImage::Circle);
    QTRY_COMPARE(sample(), QString("#000000 #000000 #000000 #00ff00 #008000 #000000"));
    item.setMask(Imv::ImvImage::NoMask);
    QTRY_COMPARE(sample(), contained);
    QCOMPARE(Imv::imagePipeline().submissions(), decodes);
    item.setTint(Qt::transparent);
    QTRY_COMPARE(sample(), QString("#000000 #000000 #ff0000 #ff0000 #800000 #000000"));
    qInfo() << "graphics API" << window.rendererInterface()->graphicsApi() << "effective DPR"
            << window.effectiveDevicePixelRatio();
}

void ItemTest::firstFramePreview() {
    QQuickWindow window;
    window.resize(100, 80);
    Imv::ImvImage item(window.contentItem());
    item.setSize({64, 32});
    item.setAnimate(false);
    item.setPlaying(false);
    const auto url = QUrl::fromLocalFile(IMV_FIXTURES "/animation.gif");
    window.show();
    QTRY_VERIFY(window.isExposed());
    const qreal dpr = window.effectiveDevicePixelRatio();
    const Imv::DecodeSpec spec{Imv::DecodeSpec::Pixels, {qCeil(64 * dpr), qCeil(32 * dpr)}};
    auto &pipeline = Imv::imagePipeline();
    Imv::Asset first;
    auto request = pipeline.request(Imv::openSource(url), spec,
                                    [&](Imv::Asset asset, Imv::Failure) { first = asset; });
    QTRY_VERIFY(first);
    QVERIFY(!first->animation.count && !first->stream);
    const auto submissions = pipeline.submissions();
    item.setSource(url);
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    QCOMPARE(pipeline.submissions(), submissions);
    const auto color = [&] {
        const auto frame = window.grabWindow();
        return frame.isNull() ? QColor()
                              : frame.pixelColor(16 * frame.width() / window.width(),
                                                 16 * frame.height() / window.height());
    };
    QTRY_COMPARE(color(), QColor(Qt::red));
    item.setAnimate(true);
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    QCOMPARE(pipeline.submissions(), submissions + 1);
    QCOMPARE(color(), QColor(Qt::red));
    item.setPlaying(true);
    QTRY_COMPARE(color(), QColor(Qt::green));
}

void ItemTest::textureOutcome() {
    QQuickWindow window;
    window.resize(100, 80);
    window.setColor(Qt::blue);
    Imv::ImvImage item(window.contentItem());
    item.setSize({64, 32});
    const auto color = [&] {
        const auto frame = window.grabWindow();
        return frame.isNull() ? QColor()
                              : frame.pixelColor(8 * frame.width() / window.width(),
                                                 16 * frame.height() / window.height());
    };
    Imv::failNextTextureUpload(&window);
    item.setSource(QUrl::fromLocalFile(IMV_FIXTURES "/palette.png"));
    window.show();
    QTRY_COMPARE(item.errorCode(), "texture-failed");
    QCOMPARE(item.status(), Imv::ImvImage::Failed);
    item.setTint(Qt::red);
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    QTRY_COMPARE(color(), QColor(Qt::red));
    const auto submissions = Imv::imagePipeline().submissions();
    Imv::failNextTextureUpload(&window);
    item.setTint(Qt::green);
    QTRY_COMPARE(item.errorCode(), "texture-failed");
    QCOMPARE(color(), QColor(Qt::red));
    item.setTint(Qt::yellow);
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    QTRY_COMPARE(color(), QColor(Qt::yellow));
    QCOMPARE(Imv::imagePipeline().submissions(), submissions);
}

void ItemTest::idleBatchBacking() {
    QQuickWindow window;
    window.resize(200, 80);
    window.show();
    QTRY_VERIFY(window.isExposed());
    const auto dpr = window.effectiveDevicePixelRatio();
    std::vector<std::unique_ptr<Imv::ImvImage>> items;
    std::vector<std::weak_ptr<const uchar>> mappings;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    for (int i = 0; i < 3; ++i) {
        const auto path = dir.filePath(QString::number(i) + ".gif");
        QVERIFY(QFile::copy(IMV_FIXTURES "/animation.gif", path));
        const auto url = QUrl::fromLocalFile(path);
        auto item = std::make_unique<Imv::ImvImage>(window.contentItem());
        item->setX(i * 64);
        item->setSize({64, 32});
        item->setPlaying(false);
        item->setSource(url);
        QTRY_COMPARE(item->status(), Imv::ImvImage::Ready);
        Imv::Asset asset;
        auto interest = Imv::imagePipeline().request(
            Imv::openSource(url), {Imv::DecodeSpec::Animation, {qCeil(64 * dpr), qCeil(32 * dpr)}},
            [&](Imv::Asset value, Imv::Failure) { asset = std::move(value); });
        QTRY_VERIFY(asset && asset->animation.mapping);
        mappings.emplace_back(asset->animation.mapping);
        items.push_back(std::move(item));
    }
    items.clear();
    for (const auto &mapping : mappings)
        QTRY_VERIFY_WITH_TIMEOUT(mapping.expired(), 1000);
}

void ItemTest::burst() {
    QQuickWindow window;
    window.resize(320, 160);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    std::vector<std::unique_ptr<Imv::ImvImage>> items;
    for (int i = 0; i < 50; ++i) {
        const auto path = dir.filePath(QString::number(i) + ".png");
        QVERIFY(QFile::copy(IMV_FIXTURES "/palette.png", path));
        auto item = std::make_unique<Imv::ImvImage>(window.contentItem());
        item->setPosition({qreal(i % 10 * 32), qreal(i / 10 * 32)});
        item->setSize({32, 32});
        item->setSource(QUrl::fromLocalFile(path));
        items.push_back(std::move(item));
    }
    window.show();
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(items,
                                                 [](const auto &item) {
                                                     return item->status() ==
                                                                Imv::ImvImage::Ready ||
                                                            item->status() == Imv::ImvImage::Failed;
                                                 }),
                             15000);
    for (const auto &item : items)
        QVERIFY2(item->status() == Imv::ImvImage::Ready, qPrintable(item->errorCode()));
}

void ItemTest::displayAdmission() {
    using namespace Imv;
    QQuickWindow window;
    window.resize(16 * 17, 8 * 9);
    window.show();
    QTRY_VERIFY(window.isExposed());
    auto &pipeline = imagePipeline();
    const auto before = pipeline.submissions();
    QList<ImagePipeline::Interest> jobs;
    for (int i = 0; i < ImagePipeline::QueueLimit; ++i) {
        auto job = pipeline.requestExplicit({}, [](Asset, Failure) {});
        QVERIFY(job);
        jobs.append(std::move(job));
    }

    const auto count = ImagePipeline::QueueLimit + 9;
    const auto svg = QUrl::fromLocalFile(IMV_FIXTURES "/palette.svg");
    const auto makeItem = [&](int i, QUrl source) {
        auto item = std::make_unique<ImvImage>(window.contentItem());
        item->setPosition({qreal(i % 17 * 16), qreal(i / 17 * 8)});
        item->setSize({16, 8});
        item->setPlaying(false);
        item->setTint(i % 2 ? Qt::blue : Qt::cyan);
        item->setSource(source);
        return item;
    };
    std::vector<std::unique_ptr<ImvImage>> items;
    QList<ImvImage::Status> updates;
    for (int i = 0; i < count; ++i) {
        auto item = makeItem(i, svg);
        connect(item.get(), &ImvImage::statusChanged, &window,
                [&updates, ptr = item.get()] { updates.append(ptr->status()); });
        items.push_back(std::move(item));
    }
    auto withdrawn = makeItem(count, QUrl::fromLocalFile(IMV_FIXTURES "/palette.png"));
    auto changed = makeItem(count + 1, withdrawn->source());
    QSignalSpy frames(&window, &QQuickWindow::frameSwapped);
    QTRY_VERIFY(!frames.isEmpty()); // all scheduled polishes have run
    QCoreApplication::sendPostedEvents(&pipeline, QEvent::MetaCall);
    for (const auto &item : items)
        QVERIFY2(item->status() == ImvImage::Loading, qPrintable(item->errorCode()));
    QCOMPARE(withdrawn->status(), ImvImage::Loading);
    QCOMPARE(changed->status(), ImvImage::Loading);
    QCOMPARE(pipeline.submissions(), before);

    withdrawn.reset();
    changed->setSource(svg);
    jobs.removeLast();
    QTRY_VERIFY(std::ranges::all_of(
        items, [](const auto &item) { return item->status() == ImvImage::Ready; }));
    QTRY_COMPARE(changed->status(), ImvImage::Ready);
    QCOMPARE(changed->sourceInfo().value("format").toString(), "svg");
    QCOMPARE(updates.size(), count);
    QVERIFY(std::ranges::all_of(updates, [](auto status) { return status == ImvImage::Ready; }));
    QCOMPARE(pipeline.submissions(), before + 1);
    const auto frame = window.grabWindow();
    QVERIFY(!frame.isNull());
    const auto scale = frame.devicePixelRatio();
    for (int i = 0; i < count; ++i)
        QCOMPARE(
            frame.pixelColor(qRound((i % 17 * 16 + 3) * scale), qRound((i / 17 * 8 + 4) * scale)),
            QColor(i % 2 ? Qt::blue : Qt::cyan));
}

namespace {
qsizetype descriptorCount(DIR *directory) {
    ::rewinddir(directory);
    qsizetype count = 0;
    while (const auto *entry = ::readdir(directory))
        count += entry->d_name[0] != '.';
    return count;
}
} // namespace

void ItemTest::idleDescriptors() {
    using namespace Imv;
    constexpr int Joined = 1000, Distinct = 300, Columns = 50;
    QQuickWindow window;
    window.resize(8 * Columns, 4 * ((Joined + Distinct) / Columns));
    window.show();
    QTRY_VERIFY(window.isExposed());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fixture = IMV_FIXTURES "/palette.svg";
    QList<QUrl> sources(Joined, QUrl::fromLocalFile(fixture));
    for (int i = 0; i < Distinct; ++i) {
        const auto path = dir.filePath(QString::number(i) + ".svg");
        QVERIFY(QFile::copy(fixture, path));
        sources.append(QUrl::fromLocalFile(path));
    }
    // Keep the counting handle open so EMFILE does not hide the red count.
    const auto closeDirectory = [](DIR *directory) { ::closedir(directory); };
    const std::unique_ptr<DIR, decltype(closeDirectory)> descriptors(::opendir("/proc/self/fd"),
                                                                     closeDirectory);
    QVERIFY(descriptors);
    const auto baseline = descriptorCount(descriptors.get());
    QVERIFY(baseline > 0);
    // One snapshot per staged request, plus two source workers and transport
    // FDs. Use the admission queue as a conservative ceiling for staging.
    const auto bound = baseline + ImagePipeline::QueueLimit + 16;
    qsizetype peak = baseline;
    int ready = 0, failed = 0;
    std::vector<std::unique_ptr<ImvImage>> items;
    for (int i = 0; i < Joined + Distinct; ++i) {
        auto item = std::make_unique<ImvImage>(window.contentItem());
        item->setPosition({qreal(i % Columns * 8), qreal(i / Columns * 4)});
        item->setSize({8, 4});
        item->setAnimate(false);
        connect(item.get(), &ImvImage::statusChanged, &window, [&, ptr = item.get()] {
            if (ptr->status() == ImvImage::Ready)
                ++ready;
            else if (ptr->status() == ImvImage::Failed)
                ++failed;
            peak = qMax(peak, descriptorCount(descriptors.get()));
        });
        item->setSource(sources.at(i));
        items.push_back(std::move(item));
    }
    const auto captured = descriptorCount(descriptors.get());
    QVERIFY2(captured < bound,
             qPrintable(QStringLiteral("capture: %1 FDs, bound %2").arg(captured).arg(bound)));
    QTRY_COMPARE_WITH_TIMEOUT(ready + failed, Joined + Distinct, 15000);
    QCOMPARE(ready, Joined + Distinct);
    const auto settled = descriptorCount(descriptors.get());
    qInfo() << "FDs: baseline" << baseline << "captured" << captured << "sampled peak" << peak
            << "settled" << settled << "bound" << bound;
    QVERIFY(peak < bound);
    QVERIFY(settled < bound);
}

void ItemTest::replacedBeforeStaging() {
    using namespace Imv;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto path = dir.filePath("source.svg");
    const auto writeSvg = [&](const QByteArray &color) {
        QFile file(path);
        const auto bytes =
            QByteArray(R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)"
                       R"(<rect width="16" height="16" fill=")") +
            color + "\"/></svg>";
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
    };
    QVERIFY(writeSvg("red"));
    QQuickWindow window;
    window.resize(32, 32);
    ImvImage item(window.contentItem());
    item.setAnimate(false);
    QList<ImvImage::Status> states;
    connect(&item, &ImvImage::statusChanged, &window, [&] { states.append(item.status()); });
    const auto before = imagePipeline().submissions();
    item.setSource(QUrl::fromLocalFile(path));
    QVERIFY(QFile::rename(path, dir.filePath("old.svg")));
    QVERIFY(writeSvg("lime"));
    item.setSize({16, 16});
    window.show();
    QTRY_COMPARE(item.status(), ImvImage::Ready);
    QCOMPARE(states, (QList{ImvImage::Loading, ImvImage::Ready}));
    QCOMPARE(imagePipeline().submissions(), before + 1);
    const auto frame = window.grabWindow();
    QVERIFY(!frame.isNull());
    const auto center = qRound(8 * frame.devicePixelRatio());
    QCOMPARE(frame.pixelColor(center, center), QColor(Qt::green));
}

void ItemTest::animation() {
    QQuickWindow window;
    window.resize(320, 200);
    Imv::ImvImage item(window.contentItem());
    item.setSize({64, 32});
    item.setPlaying(false);
    item.setSource(QUrl::fromLocalFile(IMV_FIXTURES "/animation.gif"));
    window.show();
    QTRY_COMPARE(item.status(), Imv::ImvImage::Ready);
    auto color = [&] {
        const QImage frame = window.grabWindow();
        return frame.isNull() ? QColor() : frame.pixelColor(16, 16);
    };
    QCOMPARE(color(), QColor(Qt::red));
    QTest::qWait(350);
    QCOMPARE(color(), QColor(Qt::red));
    item.setPlaying(true);
    item.setVisible(false);
    QTest::qWait(450);
    item.setVisible(true);
    for (int cycle = 0; cycle < 2; ++cycle) {
        QTRY_COMPARE_WITH_TIMEOUT(color(), QColor(Qt::red), 900);
        QTRY_COMPARE_WITH_TIMEOUT(color(), QColor(Qt::green), 500);
        QTRY_COMPARE_WITH_TIMEOUT(color(), QColor(Qt::yellow), 600);
    }
    QTest::qWait(900);
    QCOMPARE(color(), QColor(Qt::yellow));
}

void ItemTest::cachePolicy() {
    QQmlEngine engine;
    engine.addImportPath(IMV_IMPORT_PATH);
    QQmlComponent component(&engine);
    component.setData(R"(
import QtQml
import ImvQml
QtObject { property bool enabled: ImvCache.enabled; property double budget: ImvCache.byteBudget }
)",
                      QUrl());
    QTRY_VERIFY(!component.isLoading());
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> object(component.create());
    QVERIFY(object);
    QCOMPARE(object->property("enabled"), false);
    QCOMPARE(object->property("budget").toLongLong(), 512ll * 1024 * 1024);
}

QTEST_MAIN(ItemTest)
#include "item-test.moc"
