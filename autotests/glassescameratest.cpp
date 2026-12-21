// SPDX-License-Identifier: GPL-2.0-or-later
#include "../part/glassescamera.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QUrlQuery>

using Thoughts::GlassesCamera;

namespace
{
const QByteArray Jpeg = QByteArray::fromHex("ffd8ffe000104a464946") + QByteArray(2000, 'x') + QByteArray::fromHex("ffd9");

// The ASG camera server as the glasses run it: /api/health, /api/gallery, /api/v3/trash,
// /api/take-picture and /api/download, answered from what the test sets.
class FakeGlasses : public QObject
{
public:
    FakeGlasses()
    {
        QVERIFY(m_server.listen(QHostAddress::LocalHost));
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    if (!buffer.contains("\r\n\r\n")) return;
                    answer(socket, QUrl(QString::fromLatin1(buffer.left(buffer.indexOf("\r\n")).split(' ').value(1))));
                    m_buffers.remove(socket);
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
    }
    QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort())); }

    QStringList gallery;  // "IMG_…/base.jpg"
    QStringList trash;  // capture ids
    QHash<QString, QByteArray> files;  // download path -> body
    int takeStatus = 200;
    int galleryStatus = 200;
    // What a shot adds, after this many gallery listings: to the gallery, else to the trash.
    QString shotCapture;
    bool shotToTrash = false;
    int shotAfterListings = 2;
    QStringList requests;

private:
    void answer(QTcpSocket *socket, const QUrl &target)
    {
        requests.append(target.toString());
        int status = 404;
        QByteArray body;
        const QString path = target.path();
        if (path == QLatin1String("/api/health")) {
            status = 200;
            body = R"({"status":"ok"})";
        } else if (path == QLatin1String("/api/gallery")) {
            status = galleryStatus;
            if (m_shot && --m_untilShot == 0) {
                if (shotToTrash) trash.append(shotCapture);
                else gallery.append(shotCapture + QStringLiteral("/base.jpg"));
            }
            QJsonArray photos;
            for (const QString &name : std::as_const(gallery)) photos.append(QJsonObject {{QStringLiteral("name"), name}});
            body = QJsonDocument(QJsonObject {{QStringLiteral("data"), QJsonObject {{QStringLiteral("photos"), photos}}}}).toJson(QJsonDocument::Compact);
        } else if (path == QLatin1String("/api/v3/trash")) {
            status = 200;
            QJsonArray captures;
            for (const QString &capture : std::as_const(trash)) captures.append(QJsonObject {{QStringLiteral("capture_id"), capture}});
            body = QJsonDocument(QJsonObject {{QStringLiteral("data"), QJsonObject {{QStringLiteral("captures"), captures}}}}).toJson(QJsonDocument::Compact);
        } else if (path == QLatin1String("/api/take-picture")) {
            status = takeStatus;
            if (status == 200 && !shotCapture.isEmpty()) {
                m_shot = true;
                m_untilShot = shotAfterListings;
            }
            body = R"({"status":"ok"})";
        } else if (path == QLatin1String("/api/download")) {
            const QString file = QUrlQuery(target).queryItemValue(QStringLiteral("file"), QUrl::FullyDecoded);
            if (files.contains(file)) {
                status = 200;
                body = files.value(file);
            }
        }
        socket->write("HTTP/1.1 " + QByteArray::number(status) + " X\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
        socket->disconnectFromHost();
    }

    QTcpServer m_server;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    bool m_shot = false;
    int m_untilShot = 0;
};

struct Result {
    bool done = false;
    GlassesCamera::Photo photo;
    GlassesCamera::Problem problem = GlassesCamera::Problem::None;
};

Result take(GlassesCamera &camera)
{
    Result result;
    camera.takePhoto([&](const GlassesCamera::Photo &photo, GlassesCamera::Problem problem, const QString &) {
        result.done = true;
        result.photo = photo;
        result.problem = problem;
    });
    QElapsedTimer waited;
    waited.start();
    while (!result.done && waited.elapsed() < 10000) QTest::qWait(10);
    if (!result.done) result.problem = GlassesCamera::Problem::NoPhoto;  // and the test's comparison fails
    return result;
}
}

class GlassesCameraTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setOrganizationName(QStringLiteral("thoughts-glasses-camera-test"));
        QSettings().clear();
    }

    void testAddress()
    {
        QCOMPARE(GlassesCamera::baseUrl(QStringLiteral("192.168.1.40")), QUrl(QStringLiteral("http://192.168.1.40:8089")));
        QCOMPARE(GlassesCamera::baseUrl(QStringLiteral(" http://glasses.local:9000/ ")), QUrl(QStringLiteral("http://glasses.local:9000")));
        QVERIFY(GlassesCamera::baseUrl(QString()).isEmpty());
        QVERIFY(GlassesCamera::baseUrl(QStringLiteral("ftp://glasses")).isEmpty());
        QVERIFY(GlassesCamera::baseUrl(QStringLiteral("glasses/api")).isEmpty());
        QVERIFY(GlassesCamera::address().isEmpty());
        GlassesCamera::setAddress(QStringLiteral(" 10.0.0.7 "));
        QCOMPARE(GlassesCamera::address(), QStringLiteral("10.0.0.7"));
        GlassesCamera::setAddress(QString());
        QVERIFY(GlassesCamera::address().isEmpty());
    }

    void testNothingIsAskedWithoutAnAddress()
    {
        GlassesCamera camera;
        bool done = false;
        camera.checkReachable([&](GlassesCamera::Problem problem) {
            done = true;
            QCOMPARE(problem, GlassesCamera::Problem::NotSetUp);
        });
        QVERIFY(done);
        QCOMPARE(take(camera).problem, GlassesCamera::Problem::NotSetUp);
    }

    void testReachable()
    {
        FakeGlasses glasses;
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        GlassesCamera::Problem answer = GlassesCamera::Problem::NoPhoto;
        bool done = false;
        camera.checkReachable([&](GlassesCamera::Problem problem) {
            done = true;
            answer = problem;
        });
        QTRY_VERIFY(done);
        QCOMPARE(answer, GlassesCamera::Problem::None);
        QCOMPARE(glasses.requests, QStringList {QStringLiteral("/api/health")});
    }

    void testPictureFromTheGallery()
    {
        FakeGlasses glasses;
        glasses.gallery = {QStringLiteral("IMG_20261210_1/base.jpg")};
        glasses.shotCapture = QStringLiteral("IMG_20261210_2");
        glasses.files.insert(QStringLiteral("IMG_20261210_2/base.jpg"), Jpeg);
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        camera.setTimingForTesting(5000, 20);
        const Result result = take(camera);
        QCOMPARE(result.problem, GlassesCamera::Problem::None);
        QCOMPARE(result.photo.capture, QStringLiteral("IMG_20261210_2"));
        QCOMPARE(result.photo.jpeg, Jpeg);
        QVERIFY(glasses.requests.contains(QStringLiteral("/api/take-picture?size=high")));
        QVERIFY(!camera.busy());
    }

    void testPictureAnotherDeviceMovedToTheTrash()
    {
        FakeGlasses glasses;
        glasses.shotCapture = QStringLiteral("IMG_20261210_3");
        glasses.shotToTrash = true;
        glasses.files.insert(QStringLiteral("_gallery_trash/IMG_20261210_3/base.jpg"), Jpeg);
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        camera.setTimingForTesting(5000, 20);
        const Result result = take(camera);
        QCOMPARE(result.problem, GlassesCamera::Problem::None);
        QCOMPARE(result.photo.capture, QStringLiteral("IMG_20261210_3"));
        QCOMPARE(result.photo.jpeg, Jpeg);
    }

    void testBusyCamera()
    {
        FakeGlasses glasses;
        glasses.takeStatus = 503;
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        QCOMPARE(take(camera).problem, GlassesCamera::Problem::CameraBusy);
    }

    void testComputerNotAllowed()
    {
        FakeGlasses glasses;
        glasses.galleryStatus = 403;
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        QCOMPARE(take(camera).problem, GlassesCamera::Problem::NotAllowed);
        QVERIFY(!glasses.requests.contains(QStringLiteral("/api/take-picture?size=high")));
    }

    void testNoAnswer()
    {
        QTcpServer closed;
        QVERIFY(closed.listen(QHostAddress::LocalHost));
        const quint16 port = closed.serverPort();
        closed.close();
        GlassesCamera camera;
        camera.setBaseUrl(QUrl(QStringLiteral("http://127.0.0.1:%1").arg(port)));
        QCOMPARE(take(camera).problem, GlassesCamera::Problem::NotConnected);
    }

    void testNoPhotoInTime()
    {
        FakeGlasses glasses;
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        camera.setTimingForTesting(300, 20);
        QCOMPARE(take(camera).problem, GlassesCamera::Problem::NoPhoto);
    }

    void testOnePictureAtATime()
    {
        FakeGlasses glasses;
        glasses.shotCapture = QStringLiteral("IMG_20261210_4");
        glasses.files.insert(QStringLiteral("IMG_20261210_4/base.jpg"), Jpeg);
        GlassesCamera camera;
        camera.setBaseUrl(glasses.url());
        camera.setTimingForTesting(5000, 20);
        bool first = false;
        camera.takePhoto([&](const GlassesCamera::Photo &, GlassesCamera::Problem problem, const QString &) {
            first = true;
            QCOMPARE(problem, GlassesCamera::Problem::None);
        });
        QVERIFY(camera.busy());
        GlassesCamera::Problem second = GlassesCamera::Problem::None;
        camera.takePhoto([&](const GlassesCamera::Photo &, GlassesCamera::Problem problem, const QString &) { second = problem; });
        QCOMPARE(second, GlassesCamera::Problem::CameraBusy);
        QTRY_VERIFY_WITH_TIMEOUT(first, 10000);
    }
};

QTEST_GUILESS_MAIN(GlassesCameraTest)
#include "glassescameratest.moc"
